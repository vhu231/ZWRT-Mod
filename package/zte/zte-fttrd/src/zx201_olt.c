/* SPDX-License-Identifier: GPL-2.0-only */
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "zte_fttrd.h"

struct zx201_kreq {
	uint8_t bus;
	uint8_t mode;
	uint8_t address[4];
	uint8_t data[4];
	uint8_t reserved[2];
	uint32_t result_le;
};

#define ZX201_IOC_LASER_LEASE	_IOWR('z', 0x37, struct zx201_kreq)

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

void zx201_parse_gpon_sn(const char *sn_str, uint8_t raw[8])
{
	size_t len = sn_str ? strlen(sn_str) : 0;

	memset(raw, 0, 8);
	if (len == 12) {
		for (int i = 0; i < 4; i++)
			raw[i] = (uint8_t)sn_str[i];
		for (int i = 0; i < 4; i++) {
			int hi = hex_nibble(sn_str[4 + i * 2]);
			int lo = hex_nibble(sn_str[5 + i * 2]);

			raw[4 + i] = (hi >= 0 && lo >= 0) ?
				     (uint8_t)((hi << 4) | lo) : 0U;
		}
	} else if (len == 16) {
		for (int i = 0; i < 8; i++) {
			int hi = hex_nibble(sn_str[i * 2]);
			int lo = hex_nibble(sn_str[i * 2 + 1]);

			raw[i] = (hi >= 0 && lo >= 0) ?
				 (uint8_t)((hi << 4) | lo) : 0U;
		}
	}
}

int zx201_reg_read(struct fttr_ctx *ctx, uint32_t reg, uint32_t *val)
{
	struct zx201_kreq req;

	if (ctx->periph_fd < 0)
		return -EBADF;
	memset(&req, 0, sizeof(req));
	put_be32(req.address, (reg & 0x1ffffffU) << 7);
	if (ioctl(ctx->periph_fd, ZX201_IOC_READ, &req) < 0)
		return -errno;
	*val = le32toh(req.result_le);
	return 0;
}

int zx201_reg_write(struct fttr_ctx *ctx, uint32_t reg, uint32_t val)
{
	struct zx201_kreq req;

	if (reg == 0x3504U) /* OEM miniolt_reg_write no-op guard */
		return 0;
	if (ctx->periph_fd < 0)
		return -EBADF;
	memset(&req, 0, sizeof(req));
	put_be32(req.address, ((reg & 0x1ffffffU) << 7) | 0x40U);
	put_be32(req.data, val);
	return ioctl(ctx->periph_fd, ZX201_IOC_WRITE, &req) < 0 ? -errno : 0;
}

static bool zx201_verify_read_path(struct fttr_ctx *ctx, uint32_t first_id);

/*
 * Non-A G7615V2 boards return a stable degraded chip ID (0 / 0xffffffff) even
 * when the SPI path is healthy. A plain "id_now == expected_id" compare cannot
 * detect a real bus wedge there (a wedge also reads all-ones), so for degraded
 * IDs fall back to the live read-path probe instead.
 */
static bool zx201_chip_id_ok(struct fttr_ctx *ctx, uint32_t expected_id,
			     uint32_t id_now)
{
	if (expected_id == 0U || expected_id == 0xffffffffU)
		return zx201_verify_read_path(ctx, expected_id);
	return id_now == expected_id;
}

static int zx201_write_checked(struct fttr_ctx *ctx, uint32_t reg, uint32_t val,
			       uint32_t expected_id, const char *name)
{
	uint32_t before = 0, id_now = 0;
	int rc;

	(void)zx201_reg_read(ctx, reg, &before);
	rc = zx201_reg_write(ctx, reg, val);
	if (rc < 0) {
		fprintf(stderr, "zte-fttrd: write FAILED reg=0x%06x (%s) val=0x%08x rc=%d\n",
			reg, name, val, rc);
		return rc;
	}
	if (zx201_reg_read(ctx, ZX201_REG_CHIP_ID, &id_now) < 0 ||
	    !zx201_chip_id_ok(ctx, expected_id, id_now)) {
		fprintf(stderr,
			"zte-fttrd: SPI WEDGE CAUSED BY reg=0x%06x (%s) before=0x%08x wrote=0x%08x chip_id=0x%08x->0x%08x\n",
			reg, name, before, val, expected_id, id_now);
		return -EIO;
	}
	return 0;
}

static int zx201_rmw_checked(struct fttr_ctx *ctx, uint32_t reg, uint32_t mask,
			     uint32_t val, uint32_t id, const char *name)
{
	uint32_t cur = 0;

	if (zx201_reg_read(ctx, reg, &cur) < 0)
		return -EIO;
	return zx201_write_checked(ctx, reg, (cur & ~mask) | (val & mask), id, name);
}

static int zx201_set_tcont_entry(struct fttr_ctx *ctx, uint16_t alloc_id,
				 uint8_t onu_id, bool enable);
static int zx201_set_gem_dest(struct fttr_ctx *ctx, uint16_t gem_port, uint8_t dest);
static int zx201_urx_read(struct fttr_ctx *ctx, uint32_t mem_id, uint32_t addr,
			  uint32_t *val);

static int zx201_dba_init_maps(struct fttr_ctx *ctx, uint32_t id, bool *ready);
static void zx201_dba_try_recover(struct fttr_ctx *ctx);

#define ZX201_DBA_RECOVER_AFTER	3U
#define ZX201_DBA_RECOVER_GAP_SEC	30LL
static int zx201_dba_start(struct fttr_ctx *ctx, uint32_t id);
static uint8_t zx201_t3_ranged_want(const struct fttr_ctx *ctx);
static void zx201_dba_leftover(struct fttr_ctx *ctx);
static int zx201_dba_static_start(struct fttr_ctx *ctx, uint32_t id);

static int zx201_send_ploamd_checked(struct fttr_ctx *ctx, uint8_t onu_id,
				     uint8_t msg_id, const uint8_t payload[10],
				     uint32_t expected_id)
{
	uint32_t d0 = ((uint32_t)onu_id << 24) | ((uint32_t)msg_id << 16) |
		      ((uint32_t)payload[0] << 8) | payload[1];
	uint32_t d1 = ((uint32_t)payload[2] << 24) | ((uint32_t)payload[3] << 16) |
		      ((uint32_t)payload[4] << 8) | payload[5];
	uint32_t d2 = ((uint32_t)payload[6] << 24) | ((uint32_t)payload[7] << 16) |
		      ((uint32_t)payload[8] << 8) | payload[9];

	if (zx201_write_checked(ctx, ZX201_REG_PLOAMD_DATA0, d0, expected_id, "dplm_data0") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_PLOAMD_DATA1, d1, expected_id, "dplm_data1") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_PLOAMD_DATA2, d2, expected_id, "dplm_data2") < 0)
		return -EIO;
	/* dplm_ctl @ 0x0304a0: [2:1]=dplm_times (3=send 3x), BIT0=dplm_sta (1=trigger) */
	return zx201_write_checked(ctx, ZX201_REG_PLOAMD_CTRL, 0x00000007U, expected_id, "dplm_ctl");
}

static int zx201_send_ploamd(struct fttr_ctx *ctx, uint8_t onu_id,
			     uint8_t msg_id, const uint8_t payload[10])
{
	uint32_t ctl = 0;
	uint32_t d0 = ((uint32_t)onu_id << 24) | ((uint32_t)msg_id << 16) |
		      ((uint32_t)payload[0] << 8) | payload[1];
	uint32_t d1 = ((uint32_t)payload[2] << 24) | ((uint32_t)payload[3] << 16) |
		      ((uint32_t)payload[4] << 8) | payload[5];
	uint32_t d2 = ((uint32_t)payload[6] << 24) | ((uint32_t)payload[7] << 16) |
		      ((uint32_t)payload[8] << 8) | payload[9];

	for (int i = 0; i < 50; i++) {
		if (zx201_reg_read(ctx, ZX201_REG_PLOAMD_CTRL, &ctl) == 0 && !(ctl & 1U))
			break;
		usleep(200);
	}
	if (zx201_reg_write(ctx, ZX201_REG_PLOAMD_DATA0, d0) < 0 ||
	    zx201_reg_write(ctx, ZX201_REG_PLOAMD_DATA1, d1) < 0 ||
	    zx201_reg_write(ctx, ZX201_REG_PLOAMD_DATA2, d2) < 0)
		return -EIO;
	/* dplm_ctl @ 0x0304a0: [2:1]=dplm_times (3=send 3x per G.984.3), BIT0=dplm_sta */
	return zx201_reg_write(ctx, ZX201_REG_PLOAMD_CTRL, 0x00000007U);
}

int zx201_olt_diag(void)
{
	static const struct {
		uint32_t reg;
		const char *name;
	} probes[] = {
		{ ZX201_REG_CHIP_ID, "chip_id" },
		{ ZX201_REG_OPTICAL_STA, "optical_sta" },
		{ ZX201_REG_GPIO_OUT, "gpio_out" },
		{ ZX201_REG_TX_DIS, "tx_dis" },
		{ ZX201_REG_OPT_CTRL_CFG, "opt_ctrl_cfg" },
		{ ZX201_REG_DTX_TX_CFG, "dtx_tx_cfg" },
		{ ZX201_REG_DTX_SUPERCNT, "dtx_supercnt" },
		{ ZX201_REG_DTX_TX_STA, "dtx_tx_sta" },
		{ ZX201_REG_DTX_PSYNC_CFG, "psync_cfg" },
		{ ZX201_REG_DTX_PONDIS_HWSEL, "dtx_pondis_hwsel" },
		{ 0x030486U, "dgtc_bwm_cnt" },
		{ ZX201_REG_PLOAMD_CTRL, "dplm_ctl" },
		{ ZX201_REG_PLOAMD_STA, "cpu_sendplm_cnt" },
		{ ZX201_REG_INNER_LINK, "inner_link" },
		{ ZX201_REG_PON_SERDES_PLL, "pon_serdes_pll" },
		{ ZX201_REG_PON_SERDES_RX, "pon_serdes_rx" },
		{ ZX201_REG_URX_INIT_DONE, "urx_init_done" },
		{ ZX201_REG_GPON_INIT_DONE, "gpon_initial_done" },
		{ ZX201_REG_GIANT_FRAME_EN, "giant_frame_en" },
		{ ZX201_REG_URX_TRDIS, "trdis" },
		{ ZX201_REG_URX_RXCFG, "rxcfg" },
		{ ZX201_REG_URX_DEL_CFG0, "delcfg" },
		{ ZX201_REG_URX_WIN_CFG, "wincfg" },
		{ ZX201_REG_URX_PONRST, "ponrst" },
		{ 0x030240U, "rxsts" },
		{ ZX201_REG_PLOAMU_ERR, "plm_crc_err_cnt" },
		{ ZX201_REG_PLOAMU_OK, "plm_crc_ok_cnt" },
		{ 0x030235U, "no_message_cnt" },
		{ 0x0302a1U, "ugtc_alloc_cnt" },
		{ ZX201_REG_UGTC_PLOAM_CNT, "ugtc_ploam_cnt" },
		{ ZX201_REG_UPPPFDTS, "upppfdts" },
		{ ZX201_REG_DBA_CYCMAPA_G, "dba_cycmapa_g" },
		{ ZX201_REG_DBA_CYCMAPB_G, "dba_cycmapb_g" },
		{ ZX201_REG_DBA_CBAC, "dba_cbac" },
		{ ZX201_REG_DBA_TMCTRL, "dba_tmctrl" },
		{ ZX201_REG_DBA_CBAS, "dba_cbas" },
		{ 0x030a82U, "switch_req_ack_g" },
		{ ZX201_REG_DBA_CPU_CTRL, "dba_cpu_ctrl" },
		{ ZX201_REG_DBA_CHS, "dba_chs" },
		{ ZX201_REG_RSMCON_0, "rsmcon_0" },
		{ ZX201_REG_OMCI_CFG_DAH, "omci_cfg_dah" },
		{ ZX201_REG_OMCI_CFG_DAL_SAH, "omci_cfg_dal_sah" },
		{ ZX201_REG_OMCI_CFG_SAL, "omci_cfg_sal" },
		{ ZX201_REG_OMCI_CFG_TPID, "omci_cfg_tpid" },
		{ ZX201_REG_ETH_CFG_TPID, "eth_cfg_tpid" },
	};
	struct fttr_ctx tmp;

	memset(&tmp, 0, sizeof(tmp));
	tmp.periph_fd = open("/dev/peripheral", O_RDWR | O_CLOEXEC);
	if (tmp.periph_fd < 0) {
		fprintf(stderr, "zx201_diag: open /dev/peripheral failed: %s\n",
			strerror(errno));
		return -errno;
	}
	printf("=== ZX279201 Read-Only Register Dump ===\n");
	for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
		uint32_t v = 0;
		int rc = zx201_reg_read(&tmp, probes[i].reg, &v);

		if (rc == 0)
			printf("  0x%06x %-18s = 0x%08x\n",
			       probes[i].reg, probes[i].name, v);
		else
			printf("  0x%06x %-18s = ERR (%d)\n",
			       probes[i].reg, probes[i].name, rc);
	}
	close(tmp.periph_fd);
	return 0;
}

/*
 * Global URX counters for diagnosing a slave the receiver does not hear
 * (fxfall/ZWRT#323). Fields as in g_ponmac_gpon_urx_*_reg / gpon_urx_tab:
 * all RO and free running (the daemon reads 0x030234 every poll and it keeps
 * counting), so only differences mean something. The 8-bit fields can wrap
 * within one poll: there only "moved or not" is safe to read.
 */
static const uint32_t zx201_urx_ctr_regs[ZX201_URX_CTR_REGS] = {
	0x0302a0U,	/* 0 ugtc_bstseop_cnt */
	0x0302a1U,	/* 1 ugtc_alloc_cnt */
	0x0302a2U,	/* 2 ugtc_ploam_cnt */
	0x030233U,	/* 3 plm_crc_err_cnt (+ plm_full_drop_cnt) */
	0x030234U,	/* 4 plm_crc_ok_cnt */
	0x030235U,	/* 5 no_message_cnt */
	0x030280U,	/* 6 dbg_urc_reg1 */
	0x030282U,	/* 7 urc_sync */
	0x030283U,	/* 8 urc_ed */
	0x030284U,	/* 9 urc_sync_fail */
	0x030285U,	/* 10 urc_ed_fail */
	0x030261U,	/* 11 dbg_delim_reg1 */
	0x0302a7U,	/* 12 ugtc_aiferr_cnt */
	0x030270U,	/* 13 bip_err_cnt */
};

static const struct {
	const char *name;
	uint8_t reg, shift, bits;
} zx201_urx_ctr_fields[ZX201_URX_CTR_FIELDS] = {
	{ "burst_sop", 0, 16, 16 },
	{ "burst_eop", 0, 0, 16 },
	{ "alloc", 1, 0, 16 },
	{ "ploam", 2, 0, 16 },
	{ "plm_full_drop", 3, 16, 16 },
	{ "plm_crc_err", 3, 0, 16 },
	{ "plm_crc_ok", 4, 0, 16 },
	{ "no_message", 5, 0, 16 },
	{ "urc_sync_miss", 6, 16, 16 },
	{ "urc_req_num", 6, 0, 16 },
	{ "urc_sync", 7, 0, 16 },
	{ "urc_ed", 8, 0, 16 },
	{ "urc_sync_fail_sn", 9, 24, 8 },
	{ "urc_sync_fail", 9, 0, 8 },
	{ "urc_ed_fail_sn", 10, 24, 8 },
	{ "urc_ed_fail", 10, 0, 8 },
	{ "delim_sync", 11, 24, 8 },
	{ "delim_err", 11, 16, 8 },
	{ "delim_sop", 11, 8, 8 },
	{ "delim_eop", 11, 0, 8 },
	{ "onuid_nomatch", 12, 24, 8 },
	{ "eop_after", 12, 16, 8 },
	{ "eop_before", 12, 8, 8 },
	{ "sop_before", 12, 0, 8 },
	{ "bip_err", 13, 0, 24 },
};

/* Field indexes used below */
enum {
	URXC_SOP = 0, URXC_ALLOC = 2, URXC_PLOAM = 3, URXC_CRC_ERR = 5,
	URXC_CRC_OK = 6, URXC_NO_MSG = 7, URXC_SYNC = 10, URXC_ED = 11,
	URXC_SYNC_FAIL = 13, URXC_ED_FAIL = 15,
};

uint32_t zx201_urx_ctr_reg(unsigned int i)
{
	return i < ZX201_URX_CTR_REGS ? zx201_urx_ctr_regs[i] : 0U;
}

const char *zx201_urx_ctr_name(unsigned int i)
{
	return i < ZX201_URX_CTR_FIELDS ? zx201_urx_ctr_fields[i].name : "";
}

/* Reads only; -EIO if any register could not be read */
int zx201_urx_counters_read(struct fttr_ctx *ctx, uint32_t raw[ZX201_URX_CTR_REGS])
{
	int rc = 0;

	for (unsigned int i = 0; i < ZX201_URX_CTR_REGS; i++) {
		raw[i] = 0;
		if (zx201_reg_read(ctx, zx201_urx_ctr_regs[i], &raw[i]) < 0)
			rc = -EIO;
	}
	return rc;
}

/* Once per poll: the difference to the previous poll, per field */
static void zx201_urx_counters_update(struct fttr_ctx *ctx)
{
	uint32_t raw[ZX201_URX_CTR_REGS];
	int64_t now = fttr_mono_ms();

	if (zx201_urx_counters_read(ctx, raw) < 0) {
		ctx->urx_ctr_have = false;
		ctx->urx_ctr_valid = false;
		return;
	}
	/* After the laser was off, or a long stall, start over: the 16-bit
	 * fields may have wrapped
	 */
	ctx->urx_ctr_valid = false;
	if (ctx->urx_ctr_have && now - ctx->urx_ctr_read_ms <= 30000) {
		for (unsigned int i = 0; i < ZX201_URX_CTR_FIELDS; i++) {
			const unsigned int r = zx201_urx_ctr_fields[i].reg;
			const unsigned int sh = zx201_urx_ctr_fields[i].shift;
			const uint32_t m = (1U << zx201_urx_ctr_fields[i].bits) - 1U;

			ctx->urx_ctr_delta[i] = ((raw[r] >> sh) - (ctx->urx_ctr_raw[r] >> sh)) & m;
		}
		ctx->urx_ctr_ms = (uint32_t)(now - ctx->urx_ctr_read_ms);
		ctx->urx_ctr_valid = true;
	}
	memcpy(ctx->urx_ctr_raw, raw, sizeof(raw));
	ctx->urx_ctr_read_ms = now;
	ctx->urx_ctr_have = true;
}

/* The counters that tell "no light" from "light but no delimiter" */
static void zx201_urx_counters_summary(const struct fttr_ctx *ctx, char *buf, size_t len)
{
	const uint32_t *d = ctx->urx_ctr_delta;

	if (!ctx->urx_ctr_valid) {
		snprintf(buf, len, "urx counters not read yet");
		return;
	}
	snprintf(buf, len, "urx last %ums: sop=%u alloc=%u ploam=%u crc_ok=%u crc_err=%u no_msg=%u urc_ed=%u urc_sync=%u sync_fail=%u ed_fail=%u",
		 ctx->urx_ctr_ms, d[URXC_SOP], d[URXC_ALLOC], d[URXC_PLOAM],
		 d[URXC_CRC_OK], d[URXC_CRC_ERR], d[URXC_NO_MSG], d[URXC_ED],
		 d[URXC_SYNC], d[URXC_SYNC_FAIL], d[URXC_ED_FAIL]);
}

/*
 * Some ZX279201 companion revisions (non-A G7615V2 batch) return a stable
 * 0xffffffff from the chip-ID register even though the SPI/read path is fine.
 * The kernel 433-mfd-zx279201 patch accepts these after zx201_verify_read_path()
 * proves the bus is alive with repeated read-only probes ("read-path verified").
 *
 * Mirror that logic in user space so we do not reject valid hardware. Use only
 * registers in the kernel /dev/peripheral read whitelist that are safe to read
 * before the OLT is initialised (no GPON-SerDes-gated blocks):
 *   0x00000000 top status, 0x000038 gpio_out, 0x0600d0 pon_serdes_pll.
 * A register is considered a valid probe only when two reads agree and the
 * value is neither 0 nor all-ones.
 */
static bool zx201_verify_read_path(struct fttr_ctx *ctx, uint32_t first_id)
{
	static const uint32_t probe_regs[] = {
		0x00000000U, 0x000038U, 0x0600d0U,
	};
	uint32_t id1 = 0, id2 = 0;

	if (zx201_reg_read(ctx, ZX201_REG_CHIP_ID, &id1) < 0 ||
	    zx201_reg_read(ctx, ZX201_REG_CHIP_ID, &id2) < 0)
		return false;
	if (first_id == id1 && id1 == id2 &&
	    ((first_id >> 16) == 0x201dU || (first_id & 0xffffU) == 0x201dU))
		return true;

	for (size_t i = 0; i < sizeof(probe_regs) / sizeof(probe_regs[0]); i++) {
		uint32_t v1 = 0, v2 = 0;

		if (zx201_reg_read(ctx, probe_regs[i], &v1) < 0 ||
		    zx201_reg_read(ctx, probe_regs[i], &v2) < 0)
			continue;
		if (v1 != 0U && v1 != 0xffffffffU && v1 == v2)
			return true;
	}

	return false;
}

/*
 * With 2x oversampling the stock Drv_G_LinkCfgSet keeps a fixed BCDR reset
 * lead of 0x2e bytes, which matches bcdr_rstcfg 0x142e. The 'legacy' profile
 * has a lead of 0x40 and tries 0x18 in every other discovery window.
 */
#define ZX201_PONRST_2X(lead)	(0xa6009939U | ((uint32_t)(lead) << 16))
#define ZX201_LEAD_STOCK	0x2eU
#define ZX201_LEAD_LEGACY	0x40U
#define ZX201_LEAD_ALT		0x18U

/* The 2x receiver runs with the stock setup */
static bool zx201_urx_stock(const struct fttr_ctx *ctx)
{
	return ctx->urx_2x && ctx->urx_prof == FTTR_URX_STOCK;
}

/* The native receiver of a chip with ID 0xffffffff runs with the stock setup */
static bool zx201_urx_native_stock(const struct fttr_ctx *ctx)
{
	return !ctx->urx_2x && ctx->urx_prof == FTTR_URX_STOCK;
}

const char *zx201_native_profile(const struct fttr_ctx *ctx)
{
	return zx201_urx_native_stock(ctx) ?
	       (ctx->urx_mixed ? "stock (mixed, power cycle needed)" : "stock") :
	       ctx->cfg.urx_profile == FTTR_URX_LEGACY ? "legacy" : "auto";
}

/* ITU-T G.984.3 Upstream_Overhead: [0]=guard(0x20), [1]=type1(0), [2]=type2(0),
 * [3]=type3_pat(0xaa), [4..6]=delimiter(0xab,0x59,0x83), [7]=flags (stock 0x20,
 * E=1 pre-assigned delay), [8..9]=pre_eqd(0).
 */
static void zx201_upstream_overhead(const struct fttr_ctx *ctx, uint8_t pl[10])
{
	static const uint8_t uo[10] = {
		0x20, 0x00, 0x00, 0xaa, 0xab, 0x59, 0x83, 0x00, 0x00, 0x00
	};

	memcpy(pl, uo, sizeof(uo));
	if (zx201_urx_stock(ctx) || zx201_urx_native_stock(ctx))
		pl[7] = 0x20;
}

static void zx201_urx_set_lead(struct fttr_ctx *ctx, uint32_t lead)
{
	if (ctx->urx_2x)
		(void)zx201_reg_write(ctx, ZX201_REG_URX_PONRST,
				      ZX201_PONRST_2X(lead));
}

/*
 * Which receiver this board has: the choice follows the SerDes, not the board
 * name. uci urx_profile picks between the two setups of the 2x one. Symmetric
 * slaves (uci gpon_sym) need the stock setup, which stock runs for both rates;
 * a SerDes that samples at 1.244G cannot receive them.
 */
static int zx201_urx_detect(struct fttr_ctx *ctx, uint32_t id, uint32_t *rate)
{
	if (zx201_reg_read(ctx, ZX201_REG_PON_SERDES_RATE, rate) < 0)
		return -EIO;
	ctx->urx_2x = !(*rate & (1U << 25));

	ctx->urx_prof = !ctx->urx_2x ? FTTR_URX_AUTO :
			ctx->cfg.urx_profile == FTTR_URX_LEGACY ? FTTR_URX_LEGACY :
			FTTR_URX_STOCK;
	if (ctx->cfg.urx_profile == FTTR_URX_STOCK) {
		if (ctx->urx_2x)
			fprintf(stderr, "zte-fttrd: 2x receiver: urx_profile 'stock' is what 'auto' does here, the native stock setup is not used\n");
		else if (id == 0xffffffffU)
			ctx->urx_prof = FTTR_URX_STOCK;
		else
			fprintf(stderr, "zte-fttrd: urx_profile 'stock' ignored: native receiver, but chip_id=0x%08x\n",
				id);
	}
	ctx->sym = ctx->cfg.gpon_sym && ctx->urx_2x;
	if (ctx->sym) {
		fprintf(stderr, "zte-fttrd: experimental gpon_sym on: 2.488G symmetric slaves accepted next to 1.244G ones%s\n",
			ctx->cfg.urx_profile == FTTR_URX_LEGACY ?
			", urx_profile legacy ignored" : "");
		ctx->urx_prof = FTTR_URX_STOCK;
	} else if (ctx->cfg.gpon_sym) {
		fprintf(stderr, "zte-fttrd: gpon_sym ignored: the receiver of this board runs at 1.244G\n");
	}
	return 0;
}

struct zx201_reg_set {
	uint32_t reg, val;
	const char *name;
};

static int zx201_write_set(struct fttr_ctx *ctx, uint32_t id,
			   const struct zx201_reg_set *set, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (zx201_write_checked(ctx, set[i].reg, set[i].val, id, set[i].name) < 0)
			return -EIO;
	}
	return 0;
}

#ifndef ZX201_URX_SAVE
#define ZX201_URX_SAVE		"/var/run/zte-fttrd.urx-native.orig"
#endif

/* Written by the other native setups, never by the stock one */
#define ZX201_NATIVE_WINCFG	0x3f173019U
#define ZX201_NATIVE_PONRST	0x142ca637U

/* What the native stock setup changes and no other native setup writes in full
 * at its start (of pon_power only BIT30, the rest is the RSSI trigger).
 * Kept from before it, so that another profile after it starts from the values
 * it would have found without it. tmpfs: after a reboot the copy is gone. The
 * AV5 device tree has no reset line for the chip, so only a power cycle surely
 * resets it.
 */
static const uint32_t zx201_native_saved_regs[] = {
	ZX201_REG_GREG_XGPON_SEL, ZX201_REG_URX_ALARMCFG, ZX201_REG_URX_PLM_CRC_FIL_EN,
	ZX201_REG_URX_NBCDR, ZX201_REG_URX_HUNT_TIME, ZX201_REG_DBA_PLO_BYTE_G,
	ZX201_REG_RSSI_TRIG,
};
#define ZX201_NATIVE_NREGS \
	(sizeof(zx201_native_saved_regs) / sizeof(zx201_native_saved_regs[0]))
/* Behind them: 1 when another profile had run before the stock one */
#define ZX201_NATIVE_NSAVED	(ZX201_NATIVE_NREGS + 1U)

static bool zx201_native_load(uint32_t v[ZX201_NATIVE_NSAVED])
{
	FILE *f = fopen(ZX201_URX_SAVE, "r");
	unsigned int n = 0, x;

	if (!f)
		return false;
	while (n < ZX201_NATIVE_NSAVED && fscanf(f, "%x", &x) == 1)
		v[n++] = x;
	fclose(f);
	return n == ZX201_NATIVE_NSAVED;
}

/* urx_mixed: registers the stock setup leaves alone hold another profile's
 * values. A G7615V2 with chip ID 0xffffffff read wincfg back without its top
 * byte (0x2f29ffff written, 0x0029ffff read, ZWRT#323), so that byte does not
 * count. Either register is enough: their reset values are others.
 */
static bool zx201_native_save(struct fttr_ctx *ctx)
{
	static const char tmp[] = ZX201_URX_SAVE ".tmp";
	uint32_t v[ZX201_NATIVE_NSAVED], win = 0, rst = 0;
	FILE *f;
	bool ok = true;

	if (zx201_native_load(v)) {
		ctx->urx_mixed = v[ZX201_NATIVE_NREGS] != 0U;
		return true;
	}
	if (zx201_reg_read(ctx, ZX201_REG_URX_WIN_CFG, &win) < 0 ||
	    zx201_reg_read(ctx, ZX201_REG_URX_PONRST, &rst) < 0)
		return false;
	ctx->urx_mixed = !((win ^ ZX201_NATIVE_WINCFG) & 0x00ffffffU) ||
			 rst == ZX201_NATIVE_PONRST;
	v[ZX201_NATIVE_NREGS] = ctx->urx_mixed;
	for (unsigned int i = 0; i < ZX201_NATIVE_NREGS; i++) {
		if (zx201_reg_read(ctx, zx201_native_saved_regs[i], &v[i]) < 0)
			return false;
	}
	f = fopen(tmp, "w");
	if (!f)
		return false;
	for (unsigned int i = 0; i < ZX201_NATIVE_NSAVED; i++)
		ok = fprintf(f, "%08x\n", v[i]) > 0 && ok;
	ok = fclose(f) == 0 && ok;
	if (!ok || rename(tmp, ZX201_URX_SAVE) != 0) {
		unlink(tmp);
		return false;
	}
	return true;
}

/* Another profile after the native stock one: nothing without its copy */
static int zx201_native_restore(struct fttr_ctx *ctx, uint32_t id)
{
	uint32_t v[ZX201_NATIVE_NSAVED];

	if (access(ZX201_URX_SAVE, F_OK) != 0)
		return 0;
	if (!zx201_native_load(v)) {
		fprintf(stderr, "zte-fttrd: %s unreadable: power cycle, or registers of the native stock setup stay\n",
			ZX201_URX_SAVE);
		return 0;
	}
	for (unsigned int i = 0; i < ZX201_NATIVE_NREGS; i++) {
		const uint32_t reg = zx201_native_saved_regs[i];

		if (zx201_rmw_checked(ctx, reg, reg == ZX201_REG_RSSI_TRIG ? 1U << 30 : UINT32_MAX,
				      v[i], id, "native_restore") < 0)
			return -EIO;
	}
	unlink(ZX201_URX_SAVE);
	fprintf(stderr, "zte-fttrd: registers of the native stock setup put back\n");
	return 0;
}

/*
 * urx_profile 'stock' on a native receiver: what Drv_G_LinkCfgSet of the stock
 * mini-OLT driver (AV5 V3.0.6P3N3) writes to the receiver for miniolt-pontype
 * '0' and chip type 0xffff, in its order, after trdis and delcfg (hw_init). It
 * leaves out opt_rstcfg, bcdr_rstcfg, bcdr_setcfg, pon_201 and aes_sm4 on this
 * chip: those keep what they have, the reset values after a power cycle.
 * plo_byte_g comes from Drv_Tdmdba_SetDefaultCfg. rxcfg turns the bit order
 * off and xgpon_sel BIT8 (bit_order_en) turns it on again, last: both or none.
 */
static int zx201_urx_apply_native_stock(struct fttr_ctx *ctx, uint32_t id, uint32_t rate)
{
	static const struct zx201_reg_set stock[] = {
		{ ZX201_REG_URX_ALARMCFG, 0x00000344U, "alarmcfg" },
		{ ZX201_REG_URX_PLM_CRC_FIL_EN, 1U, "plm_crc_fil_en" },
		{ ZX201_REG_URX_RXCFG, 0x0000010cU, "rxcfg" },
		{ ZX201_REG_URX_NBCDR, 0x00010400U, "nbcdr" },
		{ ZX201_REG_URX_WIN_CFG, 0x00041f1bU, "wincfg" },
		{ ZX201_REG_URX_PONRST, 0xa62c9937U, "ponrst" },
	};

	if (!zx201_native_save(ctx))
		fprintf(stderr, "zte-fttrd: cannot keep the receiver registers in %s: power cycle before using another urx_profile\n",
			ZX201_URX_SAVE);
	if (ctx->urx_mixed)
		fprintf(stderr, "zte-fttrd: WARNING: another urx_profile ran since the last power cycle, its opt_rstcfg, bcdr_rstcfg, pon_201 and xgpon_sel bits are still set: switch the power off and on for the stock state\n");
	if (zx201_write_set(ctx, id, stock, sizeof(stock) / sizeof(stock[0])) < 0 ||
	    zx201_rmw_checked(ctx, ZX201_REG_RSSI_TRIG, 1U << 30, 1U << 30,
			      id, "pon_power") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_URX_HUNT_TIME, 0x00007f80U, id,
				"hunt_time") < 0 ||
	    zx201_rmw_checked(ctx, ZX201_REG_GREG_XGPON_SEL, 1U << 8, 1U << 8,
			      id, "xgpon_sel") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_DBA_PLO_BYTE_G, 0x31013100U, id,
				"plo_byte_g") < 0)
		return -EIO;
	fprintf(stderr, "zte-fttrd: upstream RX 1.244G native (serdes=0x%08x, stock setup)\n", rate);
	return 0;
}

/* The receiver registers of a native receiver as the chip gives them back */
static void zx201_native_report(struct fttr_ctx *ctx)
{
	static const struct {
		uint32_t reg;
		const char *name;
		bool set;	/* written in full by the stock setup, as below */
		uint32_t stock;
	} r[] = {
		{ ZX201_REG_OPT_CTRL_CFG, "opt_ctrl_cfg", true, 0x08U },
		{ ZX201_REG_URX_TRDIS, "trdis", true, FTTR_TEQD_FRAMES },
		{ ZX201_REG_URX_DEL_CFG0, "delcfg", true, 0x2fab5983U },
		{ ZX201_REG_URX_ALARMCFG, "alarmcfg", true, 0x344U },
		{ ZX201_REG_URX_PLM_CRC_FIL_EN, "plm_crc_fil_en", true, 1U },
		{ ZX201_REG_URX_RXCFG, "rxcfg", true, 0x10cU },
		{ ZX201_REG_URX_NBCDR, "nbcdr", true, 0x00010400U },
		{ ZX201_REG_URX_WIN_CFG, "wincfg", true, 0x00041f1bU },
		{ ZX201_REG_URX_PONRST, "ponrst", true, 0xa62c9937U },
		{ ZX201_REG_RSSI_TRIG, "pon_power", false, 0 },
		{ ZX201_REG_URX_HUNT_TIME, "hunt_time", true, 0x7f80U },
		{ ZX201_REG_GREG_XGPON_SEL, "xgpon_sel", false, 0 },
		{ ZX201_REG_DBA_PLO_BYTE_G, "plo_byte_g", true, 0x31013100U },
		{ ZX201_REG_URX_OPT_RSTCFG, "opt_rstcfg", false, 0 },
		{ ZX201_REG_URX_BCDR_RSTCFG, "bcdr_rstcfg", false, 0 },
		{ ZX201_REG_URX_PON_201, "pon_201", false, 0 },
	};
	char line[640];
	size_t off = 0;
	unsigned int diff = 0;

	for (size_t i = 0; i < sizeof(r) / sizeof(r[0]) && off < sizeof(line); i++) {
		uint32_t v = 0;
		const bool ok = zx201_reg_read(ctx, r[i].reg, &v) == 0;
		int n;

		/* '!' behind a value that is not the one written */
		const bool bad = zx201_urx_native_stock(ctx) && r[i].set &&
				 (!ok || v != r[i].stock);

		diff += bad;
		n = ok ? snprintf(line + off, sizeof(line) - off, " %s=0x%x%s",
				  r[i].name, v, bad ? "!" : "") :
			 snprintf(line + off, sizeof(line) - off, " %s=unread", r[i].name);
		if (n > 0)
			off += (size_t)n;
	}
	fprintf(stderr, "zte-fttrd: native receiver, urx_profile %s, read back:%s t3=%u/%u%s\n",
		zx201_native_profile(ctx), line, zx201_t3_preranged(ctx), zx201_t3_ranged(ctx),
		diff ? " (values with ! are not as written)" : "");
}

/* A SerDes that runs the 1.244G profile (G7615V2) */
static int zx201_urx_apply_native(struct fttr_ctx *ctx, uint32_t id, uint32_t rate)
{
	/* Values and order found by notCoder001 on a G7615V2 (#323) */
	static const struct zx201_reg_set native[] = {
		{ ZX201_REG_URX_WIN_CFG, ZX201_NATIVE_WINCFG, "wincfg" },
		{ ZX201_REG_URX_OPT_RSTCFG, 0x000d0034U, "opt_rstcfg" },
		{ ZX201_REG_URX_BCDR_RSTCFG, 0x0000142fU, "bcdr_rstcfg" },
		{ ZX201_REG_URX_PONRST, ZX201_NATIVE_PONRST, "ponrst" },
	};

	if (zx201_urx_native_stock(ctx))
		return zx201_urx_apply_native_stock(ctx, id, rate);
	if (zx201_rmw_checked(ctx, ZX201_REG_GREG_XGPON_SEL, 3U << 10, 3U << 10,
			      id, "xgpon_sel") < 0 ||
	    zx201_write_set(ctx, id, native, sizeof(native) / sizeof(native[0])) < 0 ||
	    zx201_rmw_checked(ctx, ZX201_REG_URX_PON_201, 1U << 18, 1U << 18,
			      id, "pon_201") < 0)
		return -EIO;
	fprintf(stderr, "zte-fttrd: upstream RX 1.244G native (serdes=0x%08x)\n", rate);
	return 0;
}

/*
 * A slave ONU transmits at 1.244G, but the ZX279201A PON SerDes profile
 * (mode_gpon_syn_cfg_201) samples the upstream at 2.488G. The GPON MAC then has
 * to decimate by two, otherwise every burst arrives with doubled bits, no
 * PLOAMu passes its CRC and the slave stays in O3.
 *
 * 'stock' has the values and the order of the factory driver in that SerDes
 * mode (fpp_dev_init + Drv_G_LinkCfgSet + Drv_Tdmdba_SetDefaultCfg): it
 * reverses the bits with bit_order_en (0x03004a BIT8) and keeps PLOAMu with a
 * CRC error out of the FIFO. 'legacy' reverses them in rxcfg (hw_init) and
 * also writes back what an earlier 'stock' run changed here, except alarmcfg,
 * pon_power BIT30 and aes_sm4_sel, which only a reset of the chip undoes.
 */
static int zx201_urx_apply_rate(struct fttr_ctx *ctx, uint32_t id, uint32_t rate)
{
	static const struct zx201_reg_set stock1[] = {
		{ ZX201_REG_GREG_XGPON_SEL, 0x00000f54U, "xgpon_sel" },
		{ ZX201_REG_URX_DEL_CFG1, 0x2fab5983U, "delcfg1" },
		{ ZX201_REG_URX_ALARMCFG, 0x00000344U, "alarmcfg" },
		{ ZX201_REG_URX_PLM_CRC_FIL_EN, 1U, "plm_crc_fil_en" },
		{ ZX201_REG_URX_RXCFG, 0x0000010cU, "rxcfg" },
		{ ZX201_REG_URX_NBCDR, 0x00010400U, "nbcdr" },
		{ ZX201_REG_URX_WIN_CFG, 0x301d211dU, "wincfg" },
		{ ZX201_REG_URX_PONRST, ZX201_PONRST_2X(ZX201_LEAD_STOCK), "ponrst" },
	};
	static const struct zx201_reg_set stock2[] = {
		{ ZX201_REG_URX_OPT_RSTCFG, 0x000d0039U, "opt_rstcfg" },
		{ ZX201_REG_URX_BCDR_RSTCFG, 0x0000142eU, "bcdr_rstcfg" },
		{ ZX201_REG_URX_BCDR_SETCFG, 0x00001430U, "bcdr_setcfg" },
		/* Latched again after the BCDR settings, as stock */
		{ ZX201_REG_URX_PONRST, ZX201_PONRST_2X(ZX201_LEAD_STOCK), "ponrst" },
		{ ZX201_REG_URX_PON_201, 0x07fd07ffU, "pon_201" },
		{ ZX201_REG_URX_AES_SM4, 0U, "aes_sm4" },
		{ ZX201_REG_DBA_PLO_BYTE_G, 0x31013100U, "plo_byte_g" },
		{ ZX201_REG_DBA_PLO_BYTE_G2, 0x51014200U, "plo_byte_g2" },
	};
	static const struct zx201_reg_set legacy[] = {
		{ ZX201_REG_GREG_XGPON_SEL, 0x02000e54U, "xgpon_sel" },
		{ ZX201_REG_URX_PLM_CRC_FIL_EN, 0U, "plm_crc_fil_en" },
		{ ZX201_REG_URX_DEL_CFG1, 0x0fab5983U, "delcfg1" },
		{ ZX201_REG_URX_NBCDR, 0x00010404U, "nbcdr" },
		{ ZX201_REG_URX_WIN_CFG, 0x301d211dU, "wincfg" },
		{ ZX201_REG_URX_PONRST, ZX201_PONRST_2X(ZX201_LEAD_LEGACY), "ponrst" },
		{ ZX201_REG_URX_OPT_RSTCFG, 0x000d0039U, "opt_rstcfg" },
		{ ZX201_REG_URX_BCDR_RSTCFG, 0x0000142eU, "bcdr_rstcfg" },
		{ ZX201_REG_URX_BCDR_SETCFG, 0x00001430U, "bcdr_setcfg" },
		{ ZX201_REG_URX_PON_201, 0x07fd07ffU, "pon_201" },
		{ ZX201_REG_DBA_PLO_BYTE_G2, 0x56014700U, "plo_byte_g2" },
		{ ZX201_REG_DBA_PLO_BYTE_G, 0x31013100U, "plo_byte_g" },
	};
	const bool stock = zx201_urx_stock(ctx);

	if (!ctx->urx_2x)
		return zx201_urx_apply_native(ctx, id, rate);
	if (stock) {
		if (zx201_write_set(ctx, id, stock1, sizeof(stock1) / sizeof(stock1[0])) < 0 ||
		    zx201_rmw_checked(ctx, ZX201_REG_RSSI_TRIG, 1U << 30, 1U << 30,
				      id, "pon_power") < 0 ||
		    zx201_write_set(ctx, id, stock2, sizeof(stock2) / sizeof(stock2[0])) < 0)
			return -EIO;
	} else if (zx201_write_set(ctx, id, legacy, sizeof(legacy) / sizeof(legacy[0])) < 0) {
		return -EIO;
	}
	fprintf(stderr, "zte-fttrd: upstream RX 1.244G, 2x oversampled (serdes=0x%08x, %s setup)\n",
		rate, stock ? "stock" : "legacy");
	return 0;
}

int zx201_olt_hw_init(struct fttr_ctx *ctx)
{
	uint32_t id = 0, link = 0, urx_init = 0, pon_pll = 0;
	uint32_t id_after = 0, link_after = 0, rate = 0, opt_ctrl;

	ctx->hw_ready = false;
	if (ctx->periph_fd >= 0) {
		close(ctx->periph_fd);
		ctx->periph_fd = -1;
	}
	ctx->periph_fd = open("/dev/peripheral", O_RDWR | O_CLOEXEC);
	if (ctx->periph_fd < 0) {
		fprintf(stderr, "zte-fttrd: open /dev/peripheral failed: %s\n",
			strerror(errno));
		return -errno;
	}

	if (zx201_reg_read(ctx, ZX201_REG_CHIP_ID, &id) < 0) {
		fprintf(stderr, "zte-fttrd: chip_id read failed\n");
		close(ctx->periph_fd);
		ctx->periph_fd = -1;
		return -EIO;
	}
	/* Non-A ZX279201 returns a stable 0xffffffff ID. Mirror the kernel's
	 * read-path verification instead of rejecting valid hardware outright. */
	if (id == 0U || id == 0xffffffffU) {
		if (!zx201_verify_read_path(ctx, id)) {
			fprintf(stderr, "zte-fttrd: invalid chip_id=0x%08x (read path not verified)\n", id);
			close(ctx->periph_fd);
			ctx->periph_fd = -1;
			return -EIO;
		}
		fprintf(stderr, "zte-fttrd: chip_id=0x%08x non-standard but read-path verified, proceeding (G7615V2 non-A batch)\n", id);
	}
	if (zx201_reg_read(ctx, ZX201_REG_INNER_LINK, &link) < 0 || !(link & 1U)) {
		fprintf(stderr, "zte-fttrd: inner_link=0x%08x not ready (chip_id=0x%08x)\n",
			link, id);
		close(ctx->periph_fd);
		ctx->periph_fd = -1;
		return -ENOLINK;
	}
	(void)zx201_reg_read(ctx, ZX201_REG_PON_SERDES_PLL, &pon_pll);
	(void)zx201_reg_read(ctx, ZX201_REG_URX_INIT_DONE, &urx_init);
	fprintf(stderr, "zte-fttrd: zx201 chip_id=0x%08x inner_link=0x%x pon_pll=0x%x urx_init=0x%x\n",
		id, link, pon_pll, urx_init);

	/* Always start with downstream 1490nm laser safely disabled (RMW BIT0 only) */
	if (zx201_olt_set_laser(ctx, false) < 0)
		goto fail_wedge;
	if (zx201_reg_read(ctx, ZX201_REG_CHIP_ID, &id_after) < 0 ||
	    !zx201_chip_id_ok(ctx, id, id_after)) {
		fprintf(stderr, "zte-fttrd: SPI WEDGE CAUSED BY set_laser(0x004400) chip_id=0x%08x->0x%08x\n",
			id, id_after);
		goto fail_wedge;
	}

	if (zx201_urx_detect(ctx, id, &rate) < 0)
		goto fail_wedge;

	/* opt_ctrl_cfg: stock non-TDM GPON has 0x08 (tdm_opt_sel=1, polarity bits
	 * 0). 0x0b inverts the burst reset and RSSI polarity of the BOSA; it stays
	 * for 'legacy'. Test build: the native receiver gets the stock value too,
	 * urx_profile 'legacy' gives it 0x0b back to compare.
	 */
	opt_ctrl = zx201_urx_stock(ctx) ||
		   (!ctx->urx_2x && ctx->cfg.urx_profile != FTTR_URX_LEGACY) ? 0x08U : 0x0bU;
	if (!ctx->urx_2x) {
		fprintf(stderr, "zte-fttrd: native receiver, opt_ctrl_cfg=0x%02x\n", opt_ctrl);
		if (!zx201_urx_native_stock(ctx) && zx201_native_restore(ctx, id) < 0)
			goto fail_wedge;
	}
	if (zx201_write_checked(ctx, ZX201_REG_GIANT_FRAME_EN, 1U, id, "giant_frame_en") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_OPT_CTRL_CFG, opt_ctrl, id,
				"opt_ctrl_cfg") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_DTX_PSYNC_CFG, 0xb6ab31e0U, id, "psync_cfg") < 0)
		goto fail_wedge;

	/* Configure verified mod=1 (0x050002..0x050006) 4-TPID Bridge:
	 *  - 0x0701 -> OMCI over mini-olt (frame layout in omci_olt.c)
	 *  - 0x0702 -> FTTR subscriber Ethernet frames over UNI 56 (fttr0)
	 */
	uint32_t dah = ((uint32_t)ctx->host_mac[0] << 8) | ctx->host_mac[1];
	uint32_t dal_sah = ((uint32_t)ctx->host_mac[2] << 24) |
			   ((uint32_t)ctx->host_mac[3] << 16) |
			   ((uint32_t)ctx->host_mac[4] << 8) |
			   ctx->host_mac[5];
	if (zx201_write_checked(ctx, ZX201_REG_OMCI_CFG_DAH, dah, id, "omci_cfg_dah") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_OMCI_CFG_DAL_SAH, dal_sah, id, "omci_cfg_dal_sah") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_OMCI_CFG_SAL, 0x5a544501U, id, "omci_cfg_sal") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_OMCI_CFG_TPID, 0x070188b5U, id, "omci_cfg_tpid") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_ETH_CFG_TPID, 0x07020000U, id, "eth_cfg_tpid") < 0)
		goto fail_wedge;

	/* GPON upstream delimiter (0x030223 delcfg: [31:29]=1 bit error allowed, as
	 * stock G7615V2 does; some receive phases always get one bit wrong),
	 * GURX bit order (rxcfg BIT7=1; the stock setup reverses the bits elsewhere
	 * and has its own rxcfg), rate-dependent window/BCDR reset, and
	 * greg_rogue_cfg0=0 so sd_test_en (BIT31) does not hijack OPT_SD during
	 * GPON registration.
	 */
	if (zx201_write_checked(ctx, ZX201_REG_URX_TRDIS, FTTR_TEQD_FRAMES, id, "trdis") < 0 ||
	    (!zx201_urx_stock(ctx) && !zx201_urx_native_stock(ctx) &&
	     zx201_write_checked(ctx, ZX201_REG_URX_RXCFG, 0x000010eeU, id, "rxcfg") < 0) ||
	    zx201_write_checked(ctx, ZX201_REG_URX_DEL_CFG0, 0x2fab5983U, id, "delcfg") < 0 ||
	    zx201_urx_apply_rate(ctx, id, rate) < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_ROGUE_CFG0, 0x00000000U, id, "rogue_cfg0") < 0)
		goto fail_wedge;

	/* Enable broadcast discovery Alloc-ID 0x00fe in GURX T-CONT table */
	(void)zx201_set_tcont_entry(ctx, 0x00feU, 0xfeU, true);
	/* Stock leaves the one of symmetric discovery off, as it is after reset */
	if (ctx->sym)
		(void)zx201_set_tcont_entry(ctx, FTTR_SYM_SN_ALLOC, 0xffU, false);
	/* Drift control reads the URX tables. Check the indirect read path
	 * with known answers that differ from what data0 last held: write an
	 * unused entry (Alloc-ID 0x00fd) to 0, then read 0x00fe back (0x1fe)
	 * and 0x00fd (0). A read that did not run leaves data0 unchanged.
	 */
	{
		uint32_t v1 = 0, v2 = 0xffffffffU;

		ctx->urx_ind_ok =
			zx201_set_tcont_entry(ctx, 0x00fdU, 0U, false) == 0 &&
			zx201_urx_read(ctx, ZX201_URX_MEM_TCONT, 0x00feU, &v1) == 0 &&
			(v1 & 0x1ffU) == 0x1feU &&
			zx201_urx_read(ctx, ZX201_URX_MEM_TCONT, 0x00fdU, &v2) == 0 &&
			(v2 & 0x1ffU) == 0U;
		if (!ctx->urx_ind_ok)
			fprintf(stderr, "zte-fttrd: URX indirect read failed (0x%08x 0x%08x), drift control off\n",
				v1, v2);
	}

	/* With LOID authentication nothing may be left open by an earlier run
	 * of this daemon: close every data T-CONT and GEM until a slave passes.
	 */
	if (ctx->cfg.loid_mode != FTTR_LOID_LEGACY) {
		for (uint16_t i = 0; i < FTTR_MAX_ONUS; i++) {
			(void)zx201_set_tcont_entry(ctx, (uint16_t)(0x0100U + i), (uint8_t)i, false);
			(void)zx201_set_gem_dest(ctx, (uint16_t)(0x0100U + i), 0U);
		}
		(void)zx201_set_gem_dest(ctx, 0x0ffdU, 0U);
		(void)zx201_set_gem_dest(ctx, 0x0ffeU, 0U);
	}

	/* Enable PUB/URSM reassembly & OMCI CRC (rsmcon_0 @ 0x040009: BIT4=omci_crc_en0, BIT0=rsm_en0) */
	if (zx201_write_checked(ctx, ZX201_REG_RSMCON_0, 0x00000011U, id, "rsmcon_0") < 0)
		goto fail_wedge;

	/* Factory Drv_EnableMopc(): off by default. Until it is set the chip counts
	 * every upstream OMCI and Ethernet packet but sends none to the SoC.
	 */
	if (zx201_write_checked(ctx, ZX201_REG_MOPC_EN, 1U, id, "mopc_en") < 0)
		goto fail_wedge;

	/* Upstream bandwidth: the stock hardware SR-DBA, or the CPU-written
	 * map. zx201_dba_start() returns 1 when it falls back.
	 */
	ctx->chip_id = id;
	ctx->dba_active = false;
	ctx->dba_fail_streak = 0;
	ctx->dba_recover_mono = 0;
	ctx->dba_hw = false;
	ctx->dba_reason = ctx->cfg.dba_mode == FTTR_DBA_STATIC ?
			  FTTR_DBA_R_CONFIG : FTTR_DBA_R_NATIVE;
	if (ctx->cfg.dba_mode == FTTR_DBA_HW ||
	    (ctx->cfg.dba_mode == FTTR_DBA_AUTO && ctx->urx_2x)) {
		int drc = zx201_dba_start(ctx, id);

		if (drc < 0)
			goto fail_wedge;
	}
	if (!ctx->dba_hw && zx201_dba_static_start(ctx, id) < 0)
		goto fail_wedge;

	/* Broadcast Upstream_Overhead (0x01) + Extended_Burst_Length (0x14).
	 * Extended_Burst_Length MUST follow Upstream_Overhead: the type 3 preamble
	 * gives the UX3326 TIA and the ZX279201 BCDR time to settle.
	 */
	uint8_t overhead[10];
	const uint8_t ext_burst[10] = { zx201_t3_preranged(ctx), zx201_t3_ranged(ctx) };

	zx201_upstream_overhead(ctx, overhead);
	if (zx201_send_ploamd_checked(ctx, 0xffU, 0x01U, overhead, id) < 0 ||
	    zx201_send_ploamd_checked(ctx, 0xffU, 0x14U, ext_burst, id) < 0)
		goto fail_wedge;

	/* Post-init SPI readback health guard */
	if (zx201_reg_read(ctx, ZX201_REG_CHIP_ID, &id_after) < 0 ||
	    zx201_reg_read(ctx, ZX201_REG_INNER_LINK, &link_after) < 0 ||
	    !zx201_chip_id_ok(ctx, id, id_after) || !(link_after & 1U)) {
		fprintf(stderr, "zte-fttrd: SPI health check FAILED after init (id=0x%08x->0x%08x link=0x%x->0x%x)\n",
			id, id_after, link, link_after);
		goto fail_wedge;
	}

	if (!ctx->urx_2x)
		zx201_native_report(ctx);
	if (ctx->cfg.native_relock)
		fprintf(stderr, "zte-fttrd: native_relock %s\n",
			zx201_native_relock_active(ctx) ? "on" :
			ctx->urx_2x ? "ignored: not a 1.244G native receiver" :
			!ctx->urx_ind_ok ? "off: the burst counters cannot be read" :
			"off: needs dba_mode 'static', whose burst length is known");
	ctx->hw_ready = true;
	fprintf(stderr, "zte-fttrd: zx201 OLT init OK (chip_id=0x%08x link=0x%x)\n",
		id_after, link_after);
	return 0;

fail_wedge:
	close(ctx->periph_fd);
	ctx->periph_fd = -1;
	return -EIO;
}

static int zx201_lease_ioctl(struct fttr_ctx *ctx, uint32_t ms)
{
	struct zx201_kreq req;

	if (ctx->periph_fd < 0)
		return -EBADF;
	memset(&req, 0, sizeof(req));
	put_be32(req.data, ms);
	return ioctl(ctx->periph_fd, ZX201_IOC_LASER_LEASE, &req) < 0 ? -errno : 0;
}

static bool zx201_lease_unsupported(struct fttr_ctx *ctx, int rc)
{
	if (rc != -ENOTTY)
		return false;
	ctx->lease_state = FTTR_LEASE_UNSUPPORTED;
	fprintf(stderr, "zte-fttrd: kernel has no laser lease (zx279201 driver without failsafe); "
		"the laser is only switched off when this process exits\n");
	return true;
}

static void zx201_lease_result(struct fttr_ctx *ctx, int rc)
{
	ctx->lease_fed_ms = fttr_mono_ms();
	if (rc == 0) {
		if (ctx->lease_state == FTTR_LEASE_ERROR)
			fprintf(stderr, "zte-fttrd: laser lease armed again\n");
		ctx->lease_state = FTTR_LEASE_ARMED;
		ctx->lease_err = 0;
		return;
	}
	if (zx201_lease_unsupported(ctx, rc))
		return;
	if (rc == -ETIMEDOUT) {
		if (!ctx->lease_lost) {
			ctx->lease_lost = true;
			ctx->lease_forced++;
			fprintf(stderr, "zte-fttrd: the kernel switched the 1490nm laser off (lease not renewed in time)\n");
		}
		return;
	}
	if (ctx->lease_state != FTTR_LEASE_ERROR || ctx->lease_err != rc)
		fprintf(stderr, "zte-fttrd: laser lease refused: %s\n", strerror(-rc));
	ctx->lease_state = FTTR_LEASE_ERROR;
	ctx->lease_err = rc;
}

static void zx201_lease_arm(struct fttr_ctx *ctx)
{
	if (ctx->lease_state == FTTR_LEASE_UNSUPPORTED || ctx->periph_fd < 0)
		return;
	zx201_lease_result(ctx, zx201_lease_ioctl(ctx, FTTR_LASER_LEASE_MS));
}

static void zx201_lease_disarm(struct fttr_ctx *ctx)
{
	int rc;

	if (ctx->lease_state == FTTR_LEASE_UNSUPPORTED || ctx->periph_fd < 0)
		return;
	rc = zx201_lease_ioctl(ctx, 0U);
	if (zx201_lease_unsupported(ctx, rc))
		return;
	ctx->lease_state = FTTR_LEASE_IDLE;
	ctx->lease_err = 0;
	ctx->lease_lost = false;
}

void zx201_laser_lease_feed(struct fttr_ctx *ctx)
{
	int64_t now;

	if (!ctx->laser_on || ctx->lease_lost || ctx->periph_fd < 0 ||
	    ctx->lease_state == FTTR_LEASE_UNSUPPORTED)
		return;
	now = fttr_mono_ms();
	if (ctx->lease_fed_ms && now - ctx->lease_fed_ms < FTTR_LASER_LEASE_GAP_MS)
		return;
	zx201_lease_result(ctx, zx201_lease_ioctl(ctx, FTTR_LASER_LEASE_MS));
}

const char *zx201_laser_lease_name(const struct fttr_ctx *ctx)
{
	if (ctx->lease_lost)
		return "forced_off";
	switch (ctx->lease_state) {
	case FTTR_LEASE_ARMED: return "armed";
	case FTTR_LEASE_ERROR: return "error";
	case FTTR_LEASE_UNSUPPORTED: return "unsupported";
	default: return "idle";
	}
}

int zx201_olt_set_laser(struct fttr_ctx *ctx, bool on)
{
	uint32_t cur = 0, next, dtx = 0, dtx_next;
	int rc;

	if (on) {
		/* Ensure UX3326 GPIO6 (RST_N / enable) is released HIGH */
		(void)zx201_reg_write(ctx, ZX201_REG_GPIO_OUT, ZX201_UX3326_RST_N_BIT);
	}

	/* Read-modify-write BIT(0) only, preserving bits 31..1 of 0x004400 */
	rc = zx201_reg_read(ctx, ZX201_REG_TX_DIS, &cur);
	if (rc < 0) {
		if (on)
			return rc;
		/* Switching off must not depend on a read: kernel TX_DIS write
		 * masks to BIT(0) only, so writing 1 is safe.
		 */
		cur = 0;
	}
	next = on ? (cur & ~1U) : (cur | 1U);
	if (next != cur) {
		int wrc = zx201_reg_write(ctx, ZX201_REG_TX_DIS, next);

		if (wrc < 0) {
			if (on)
				return wrc;
			rc = wrc;
		}
	}

	/* OEM Fpp_Fpga_Register_Add / Drv_G_LinkCfgSet (0x030400):
	 * BIT5=tx_bit_order_cfg(1), BIT4=aesen(1), BIT3=fecen(0),
	 * BIT2=scren(1), BIT1=txen(1), BIT0=pondis_soft(0=enable, 1=disable) -> 0x36
	 */
	if (zx201_reg_read(ctx, ZX201_REG_DTX_TX_CFG, &dtx) == 0) {
		dtx_next = on ? ((dtx | 0x36U) & ~0x09U) : ((dtx & ~0x02U) | 0x01U);
		if (dtx_next != dtx)
			(void)zx201_reg_write(ctx, ZX201_REG_DTX_TX_CFG, dtx_next);
	} else if (!on) {
		(void)zx201_reg_write(ctx, ZX201_REG_DTX_TX_CFG, 0x01U);
	}

	ctx->laser_on = on;
	/* hw DBA watchdog: the slaves lose the downstream, not their grants */
	if (!on)
		ctx->dba_dark = true;
	if (on) {
		zx201_lease_arm(ctx);
	} else if (rc < 0) {
		fprintf(stderr, "zte-fttrd: laser off: register access failed (%d); "
			"leaving kernel lease to expire\n", rc);
		zx201_led_update(ctx);
		return rc;
	} else {
		zx201_lease_disarm(ctx);
	}
	zx201_led_update(ctx);
	return 0;
}

static void format_gpon_sn(const uint8_t raw[8], char out[17])
{
	bool ascii_vendor = true;

	for (int i = 0; i < 4; i++) {
		if (raw[i] < 'A' || raw[i] > 'Z')
			ascii_vendor = false;
	}
	if (ascii_vendor)
		snprintf(out, 17, "%c%c%c%c%02X%02X%02X%02X",
			 raw[0], raw[1], raw[2], raw[3],
			 raw[4], raw[5], raw[6], raw[7]);
	else
		snprintf(out, 17, "%02X%02X%02X%02X%02X%02X%02X%02X",
			 raw[0], raw[1], raw[2], raw[3],
			 raw[4], raw[5], raw[6], raw[7]);
}

static struct fttr_onu *alloc_or_find_onu(struct fttr_ctx *ctx, const char *sn,
					  const uint8_t raw_sn[8])
{
	int free_slot = -1;

	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		if (ctx->onus[i].present && strcmp(ctx->onus[i].sn, sn) == 0) {
			memcpy(ctx->onus[i].raw_sn, raw_sn, 8);
			return &ctx->onus[i];
		}
		if (!ctx->onus[i].present && free_slot < 0)
			free_slot = i;
	}
	/* All ONU-IDs used: recycle an unconfigured ONU that has gone offline */
	for (int i = 0; i < FTTR_MAX_ONUS && free_slot < 0; i++) {
		if (!ctx->onus[i].whitelisted && !ctx->onus[i].blocked &&
		    !ctx->onus[i].online && ctx->onus[i].state == ONU_STATE_OFFLINE)
			free_slot = i;
	}
	if (free_slot < 0)
		return NULL;

	struct fttr_onu *o = &ctx->onus[free_slot];
	memset(o, 0, sizeof(*o));
	o->present = true;
	o->onu_id = (uint8_t)free_slot;
	o->omci_gem = (uint16_t)free_slot;
	o->data_gem = (uint16_t)(0x0100U + free_slot);
	o->alloc_id = (uint16_t)(0x0100U + free_slot);
	memcpy(o->raw_sn, raw_sn, 8);
	snprintf(o->sn, sizeof(o->sn), "%s", sn);
	snprintf(o->alias, sizeof(o->alias), "FTTR-ONU-%d", free_slot + 1);
	snprintf(o->model, sizeof(o->model), "ZTE-FTTR-ONU");
	return o;
}

/* Verified FPP indirect table helpers (live-verified on ZX279201):
 * 1. Write data words FIRST (data1 then data0)
 * 2. Write cmd = ((mem_id & 0x0f) << 20) | (addr & 0xfffff) with read_write=0 (WRITE)
 * 3. Poll sta BIT0 (indirect_access_done)
 * Note: g_fpp_reg_info raw encodes (word_count << 24) | (mem_id << 20);
 * hardware mem_id is the low nibble [23:20]: mapA=0x0, mapB=0x1, sn_mem=0x3, urx_tcont=0x3, rsm_des=0x1.
 */
static int zx201_ind_write1(struct fttr_ctx *ctx, uint32_t cmd_reg,
			    uint32_t sta_reg, uint32_t data0_reg,
			    uint32_t mem_id, uint32_t addr, uint32_t val)
{
	uint32_t cmd = ((mem_id & 0x0fU) << 20) | (addr & 0xfffffU);
	uint32_t sta = 0;

	if (zx201_reg_write(ctx, cmd_reg, cmd) < 0 ||
	    zx201_reg_write(ctx, data0_reg, val) < 0)
		return -EIO;
	for (int i = 0; i < 200; i++) {
		if (zx201_reg_read(ctx, sta_reg, &sta) == 0 && (sta & 1U))
			return 0;
		usleep(20);
	}
	return -ETIMEDOUT;
}

static int zx201_ind_write2(struct fttr_ctx *ctx, uint32_t cmd_reg,
			    uint32_t sta_reg, uint32_t data0_reg,
			    uint32_t data1_reg, uint32_t mem_id,
			    uint32_t addr, uint32_t hi, uint32_t lo)
{
	uint32_t cmd = ((mem_id & 0x0fU) << 20) | (addr & 0xfffffU);
	uint32_t sta = 0;

	if (zx201_reg_write(ctx, cmd_reg, cmd) < 0 ||
	    zx201_reg_write(ctx, data1_reg, hi) < 0 ||
	    zx201_reg_write(ctx, data0_reg, lo) < 0)
		return -EIO;
	for (int i = 0; i < 200; i++) {
		if (zx201_reg_read(ctx, sta_reg, &sta) == 0 && (sta & 1U))
			return 0;
		usleep(20);
	}
	return -ETIMEDOUT;
}

/* Indirect read, stock fpp_pon_ind_read (@0x1c7848): cmd with the read bit,
 * poll sta BIT0, then data0. Single-word entries only.
 */
static int zx201_ind_read1(struct fttr_ctx *ctx, uint32_t cmd_reg,
			   uint32_t sta_reg, uint32_t data0_reg,
			   uint32_t mem_id, uint32_t addr, uint32_t *val)
{
	uint32_t cmd = ZX201_URX_IND_RD | ((mem_id & 0x0fU) << 20) |
		       (addr & 0xfffffU);
	uint32_t sta = 0;

	if (zx201_reg_write(ctx, cmd_reg, cmd) < 0)
		return -EIO;
	for (int i = 0; i < 200; i++) {
		if (zx201_reg_read(ctx, sta_reg, &sta) == 0 && (sta & 1U))
			return zx201_reg_read(ctx, data0_reg, val) < 0 ? -EIO : 0;
		usleep(20);
	}
	return -ETIMEDOUT;
}

static int zx201_urx_read(struct fttr_ctx *ctx, uint32_t mem_id, uint32_t addr,
			  uint32_t *val)
{
	return zx201_ind_read1(ctx, ZX201_REG_URX_IND_CMD, ZX201_REG_URX_IND_STA,
			       ZX201_REG_URX_IND_DATA0, mem_id, addr, val);
}

/* GURX urx_tcont_entry (mem_id=0x03 via 0x030205): BIT8=tconten, [7:0]=onuid */
static int zx201_set_tcont_entry(struct fttr_ctx *ctx, uint16_t alloc_id,
				 uint8_t onu_id, bool enable)
{
	uint32_t val = (enable ? (1U << 8) : 0U) | (uint32_t)onu_id;

	return zx201_ind_write1(ctx, ZX201_REG_URX_IND_CMD,
				ZX201_REG_URX_IND_STA, ZX201_REG_URX_IND_DATA0,
				0x03U, alloc_id, val);
}

/* PUB/URSM rsm_des_0 (mem_id=0x01 via 0x040005): 2=OMCI(0x0701), 1=ETH(0x0702), 0=drop */
static int zx201_set_gem_dest(struct fttr_ctx *ctx, uint16_t gem_port, uint8_t dest)
{
	return zx201_ind_write1(ctx, ZX201_REG_URSM_IND_CMD,
				ZX201_REG_URSM_IND_STA, ZX201_REG_URSM_IND_DATA0,
				0x01U, gem_port & 0x07ffU, dest & 0x7U);
}

/* 64-bit TDMDBA GPON BWmap entry (g_ponmac_gpon_tdmdba_indir_mapa_gpon_reg) */
#define ZX201_BWM_FIRST_OF_BURST	(1U << 31)
#define ZX201_BWM_LAST_OF_BURST		(1U << 30)
#define ZX201_BWM_EMPTY_ACCESS		(1U << 29)
#define ZX201_BWM_SN_ACCESS		(1U << 28)
#define ZX201_BWM_RANG_ACCESS		(1U << 27)
#define ZX201_BWM_RANG_WIN		(1U << 26)
#define ZX201_BWM_END_OF_MAP		(1U << 25)
#define ZX201_BWM_END_OF_FRM		(1U << 24)
#define ZX201_BWM_PLOAM_EN		(1U << 10)
#define ZX201_BWM_RATEMODE		(1U << 2)	/* the burst is sent at 2.488G */

struct zx201_bwm_entry {
	uint32_t hi;
	uint32_t lo;
};

static uint32_t zx201_rm(uint8_t rate)
{
	return rate == FTTR_RATE_SYM ? ZX201_BWM_RATEMODE : 0U;
}

static struct zx201_bwm_entry zx201_make_bwm(uint16_t alloc_id, uint16_t start,
					     uint16_t stop, uint32_t flags)
{
	struct zx201_bwm_entry e;

	e.hi = flags | (((uint32_t)alloc_id & 0xfffU) << 12);
	e.lo = ((uint32_t)start << 16) | (uint32_t)stop;
	return e;
}

/* Poll until (reg & mask) == want; false on timeout */
static bool zx201_dba_wait(struct fttr_ctx *ctx, uint32_t reg, uint32_t mask,
			   uint32_t want)
{
	uint32_t v = 0;

	for (int i = 0; i < 200; i++) {
		if (zx201_reg_read(ctx, reg, &v) == 0 && (v & mask) == want)
			return true;
		usleep(100);
	}
	return false;
}

/*
 * Two banks hold the bandwidth map. A bank with cyccon = 0 is played until the
 * CPU switches away from it; cyccon = N plays it N times and then falls back to
 * the other bank. The steady map must therefore use 0: with a non-zero count in
 * both banks the chip alternates between them for ever, so an old quiet window
 * keeps being replayed next to the steady map.
 */
static int zx201_dba_commit_bwmap(struct fttr_ctx *ctx,
				  const struct zx201_bwm_entry *entries,
				  int count, uint16_t cycles)
{
	uint32_t cbas = 0;
	const char *stage = "cpu_claim";
	int rc = -EBUSY;

	if (count <= 0)
		return -EINVAL;
	/* hw DBA: the engine writes the banks itself */
	if (ctx->dba_hw)
		return -EBUSY;

	/* Take CPU ownership of GPON TDMDBA BWmap (tdmdba_bwm_req: 0x030aca BIT1=req_bwm) */
	(void)zx201_reg_write(ctx, ZX201_REG_DBA_CPU_CTRL, 0x00000002U);
	if (!zx201_dba_wait(ctx, ZX201_REG_DBA_CHS, 1U, 1U))
		goto release;

	/* Factory Sub_WriteBwMap: the previous switch must be done (swovr = 0) ... */
	stage = "swovr_clear";
	if (!zx201_dba_wait(ctx, ZX201_REG_DBA_CBAC, 1U << 8, 0U))
		goto release;

	/* Read active map (0=mapA active -> write mapB 0x01; 1=mapB active -> write mapA 0x00) */
	stage = "cbas_read";
	if (zx201_reg_read(ctx, ZX201_REG_DBA_CBAS, &cbas) < 0) {
		rc = -EIO;
		goto release;
	}
	bool act_b = (cbas & (1U << 16)) != 0;
	uint32_t target_mem = act_b ? 0x00U : 0x01U;
	uint32_t act_cyc = act_b ? ZX201_REG_DBA_CYCMAPB_G : ZX201_REG_DBA_CYCMAPA_G;
	uint32_t cyc_reg = act_b ? ZX201_REG_DBA_CYCMAPA_G : ZX201_REG_DBA_CYCMAPB_G;

	/* ... and the active map must not be in the middle of a counted run */
	stage = "active_cycle";
	if (!zx201_dba_wait(ctx, act_cyc, 0x0fff0000U, 0U))
		goto release;

	stage = "write_bwmap";
	for (int i = 0; i < count; i++) {
		rc = zx201_ind_write2(ctx, ZX201_REG_DBA_BWMCMD,
				      ZX201_REG_DBA_BWMST,
				      ZX201_REG_DBA_BWMDAT0,
				      ZX201_REG_DBA_BWMDAT1,
				      target_mem, (uint32_t)i,
				      entries[i].hi, entries[i].lo);
		if (rc < 0)
			goto release;
	}

	(void)zx201_reg_write(ctx, cyc_reg, (uint32_t)cycles);
	/* dba_cbac (0x030a44): BIT8=swovr (atomic map switch), BIT0=cbae (enable) */
	(void)zx201_reg_write(ctx, ZX201_REG_DBA_CBAC, 0x00010101U);
	ctx->dba_active = true;
	ctx->dba_fail_streak = 0;
	rc = 0;

release:
	/* Release BWmap bus back to hardware DTX (tdmdba_bwm_opt_done: 0x030aca=0) */
	(void)zx201_reg_write(ctx, ZX201_REG_DBA_CPU_CTRL, 0x00000000U);
	if (rc < 0) {
		ctx->dba_active = false;
		if (ctx->dba_fail_streak < 255U)
			ctx->dba_fail_streak++;
		fprintf(stderr, "zte-fttrd: BWmap commit failed (%d) stage=%s streak=%u\n",
			rc, stage, ctx->dba_fail_streak);
		zx201_dba_try_recover(ctx);
	}
	return rc;
}

/* Factory BwMapInitToHW: idle map in both banks, both played without a count.
 * *ready (may be NULL): cbardy_g came up; stock returns Err 3 without it.
 */
static int zx201_dba_init_maps(struct fttr_ctx *ctx, uint32_t id, bool *ready)
{
	bool rdy;

	const struct zx201_bwm_entry idle =
		zx201_make_bwm(0x0fffU, 0, 0,
			       ZX201_BWM_EMPTY_ACCESS | ZX201_BWM_END_OF_FRM |
			       ZX201_BWM_END_OF_MAP);

	if (zx201_write_checked(ctx, ZX201_REG_DBA_CPU_CTRL, 0x00000001U, id, "dba_force_on") < 0)
		return -EIO;
	if (zx201_write_checked(ctx, ZX201_REG_DBA_CBAC, 0x00000000U, id, "dba_cbac_off") < 0)
		goto err;
	for (uint32_t bank = 0; bank < 2; bank++) {
		if (zx201_ind_write2(ctx, ZX201_REG_DBA_BWMCMD, ZX201_REG_DBA_BWMST,
				     ZX201_REG_DBA_BWMDAT0, ZX201_REG_DBA_BWMDAT1,
				     bank, 0, idle.hi, idle.lo) < 0)
			goto err;
	}
	if (zx201_write_checked(ctx, ZX201_REG_DBA_CYCMAPA_G, 0U, id, "dba_cycmapa_g") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_DBA_CYCMAPB_G, 0U, id, "dba_cycmapb_g") < 0)
		goto err;
	rdy = zx201_dba_wait(ctx, ZX201_REG_DBA_CBAC, 1U << 16, 1U << 16);
	if (ready)
		*ready = rdy;
	if (!rdy)
		fprintf(stderr, "zte-fttrd: BWmap engine not ready, enabling anyway\n");
	if (zx201_write_checked(ctx, ZX201_REG_DBA_CBAC, 0x00010001U, id, "dba_cbac_on") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_DBA_CPU_CTRL, 0U, id, "dba_force_off") < 0)
		goto err;
	return 0;

err:
	(void)zx201_reg_write(ctx, ZX201_REG_DBA_CPU_CTRL, 0U);
	return -EIO;
}

static void zx201_dba_try_recover(struct fttr_ctx *ctx)
{
	int64_t now = fttr_mono_sec();

	if (!ctx->hw_ready || ctx->dba_hw ||
	    ctx->dba_fail_streak < ZX201_DBA_RECOVER_AFTER)
		return;
	if (ctx->dba_recover_mono && now - ctx->dba_recover_mono < ZX201_DBA_RECOVER_GAP_SEC)
		return;
	ctx->dba_recover_mono = now;
	ctx->dba_active = false;
	fprintf(stderr, "zte-fttrd: BWmap stalled for %u commits, reinitializing static DBA maps\n",
		ctx->dba_fail_streak);
	if (zx201_dba_init_maps(ctx, ctx->chip_id, NULL) < 0) {
		fprintf(stderr, "zte-fttrd: BWmap recovery: DBA map reinit failed\n");
		return;
	}
	if (zx201_write_checked(ctx, ZX201_REG_DBA_PLOAM_CTRL, 0x00000011U,
				ctx->chip_id, "dba_ploam_ctrl") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_DBA_TMCTRL, 0x00020000U,
				ctx->chip_id, "dba_tmctrl_off") < 0) {
		fprintf(stderr, "zte-fttrd: BWmap recovery: static DBA mode restore failed\n");
		return;
	}
	fprintf(stderr, "zte-fttrd: BWmap recovery: static DBA maps restored\n");
}

/* The burst length of a slave: a window over two of them says nothing */
static void zx201_set_grant(struct fttr_onu *o, uint16_t bytes)
{
	if (o->grant_bytes != bytes) {
		o->win_open = false;
		o->win_bad = 0;
	}
	o->grant_bytes = bytes;
}

static void zx201_dba_static_map(struct fttr_ctx *ctx)
{
	struct zx201_bwm_entry map[FTTR_MAX_ONUS * 2 + 2];
	int online_slots[FTTR_MAX_ONUS];
	int n_on = 0, n_svc = 0;

	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		if (!ctx->onus[i].present || !ctx->onus[i].online || ctx->onus[i].blocked)
			continue;
		online_slots[n_on++] = i;
		n_svc += fttr_onu_service_open(ctx, &ctx->onus[i]);
	}

	if (n_on == 0) {
		/* Idle empty map so no spurious upstream grants occur */
		map[0] = zx201_make_bwm(0x0fffU, 0, 0,
					ZX201_BWM_EMPTY_ACCESS |
					ZX201_BWM_END_OF_FRM |
					ZX201_BWM_END_OF_MAP);
		(void)zx201_dba_commit_bwmap(ctx, map, 1, 0);
		return;
	}

	/* Split the 19440-byte upstream frame evenly across all online ONUs. Each
	 * ONU sends one burst holding two adjacent allocations: OMCI + PLOAM
	 * (alloc_id = onu_id) and data (alloc_id = 0x100 + onu_id). As separate
	 * bursts the second one would need its own preamble gap.
	 * One that has not passed LOID authentication takes room for its OMCC
	 * burst only and leaves the rest to the others.
	 * The split is in time: a 2.488G slave sends twice the bytes in it.
	 */
	const uint16_t omci_len = 256;
	const uint16_t omcc_only = omci_len + FTTR_BURST_GAP;
	const uint16_t share = n_svc ?
		(uint16_t)((19300U - 64U - (uint32_t)(n_on - n_svc) * omcc_only) /
			   (uint32_t)n_svc) : omcc_only;
	uint16_t s1 = 64U;
	int idx = 0;

	for (int k = 0; k < n_on; k++) {
		struct fttr_onu *o = &ctx->onus[online_slots[k]];
		uint16_t s2 = (uint16_t)(s1 + omci_len);
		uint16_t e2 = (uint16_t)(s1 + share - FTTR_BURST_GAP - 1U);
		const uint32_t rm = zx201_rm(o->rate);
		uint32_t f2 = ZX201_BWM_LAST_OF_BURST | rm;

		if (k == n_on - 1)
			f2 |= ZX201_BWM_END_OF_FRM | ZX201_BWM_END_OF_MAP;
		/* Not authenticated (yet): the OMCC grant alone, one burst */
		if (!fttr_onu_service_open(ctx, o)) {
			map[idx++] = zx201_make_bwm(o->onu_id, s1, (uint16_t)(s2 - 1U),
						    ZX201_BWM_FIRST_OF_BURST |
						    ZX201_BWM_PLOAM_EN | f2 | rm);
			zx201_set_grant(o, omci_len);
			s1 = (uint16_t)(s1 + omcc_only);
			continue;
		}
		map[idx++] = zx201_make_bwm(o->onu_id, s1, (uint16_t)(s2 - 1U),
					    ZX201_BWM_FIRST_OF_BURST |
					    ZX201_BWM_PLOAM_EN | rm);
		map[idx++] = zx201_make_bwm(o->alloc_id, s2, e2, f2);
		zx201_set_grant(o, (uint16_t)(e2 - s1 + 1U));
		s1 = (uint16_t)(s1 + share);
	}
	(void)zx201_dba_commit_bwmap(ctx, map, idx, 0);
}

/*
 * Hardware SR-DBA (dba_mode 'hw'), as the stock mini-OLT runs it: the DBA
 * engine builds every bandwidth map itself from the T-CONT table (zx201_dba.c)
 * and the DBRu reports. The CPU writes the table only when a slave comes,
 * goes or changes (stock DbaControlTaskFunc writes only a changed shadow);
 * there is no periodic grant calculation. Discovery and ranging windows go
 * through SN memory (stock RangingWriteMapToHWBySnMem @0x20ffb0 always takes
 * that path), so the engine is never stopped for them.
 *
 * Stock never leaves hw DBA once it runs. Going back to 'static' at run time
 * (zx201_dba_fallback) is ours: it stops the clock (stock
 * Sub_DbaManagerDisable @0x21ef08 does only that), puts back the registers
 * the hw start changed and writes the static map.
 */
#ifndef ZX201_DBA_SAVE
#define ZX201_DBA_SAVE		"/var/run/zte-fttrd.dba-hw.orig"
#endif
#ifndef ZX201_DBA_GUARD
#define ZX201_DBA_GUARD		"/etc/zte_fttr.hw_dba.arming"
#endif

/* What the hw start changes, kept from before it (tmpfs: a reboot resets the
 * chip too) so that 'static' after it is 'static' from a clean chip.
 */
static const uint32_t zx201_dba_saved_regs[] = {
	ZX201_REG_DBA_ACCESS1, ZX201_REG_DBA_ACCESS2, ZX201_REG_DBA_OCFG,
	ZX201_REG_DBA_ASC_CFG, ZX201_REG_DBA_SU_CFG1, ZX201_REG_DBA_SU_CFG2,
	ZX201_REG_DBA_SU_CFG3, ZX201_REG_DBA_BR_CFG0, ZX201_REG_DBA_BR_CFG1,
	ZX201_REG_DBA_NEW_HEADER, ZX201_REG_DBA_SYM_GPON_CFG,
	ZX201_REG_DBA_PLOAM_CTRL, ZX201_REG_DBA_TCONT_EN,
};
#define ZX201_DBA_NSAVED	(sizeof(zx201_dba_saved_regs) / sizeof(zx201_dba_saved_regs[0]))

/* Read by the poll in hw mode for ubus status (direct registers only) */
static const struct {
	uint32_t reg;
	const char *name;
} zx201_dba_regs[13] = {
	{ ZX201_REG_DBA_TMCTRL, "tmctrl" },
	{ ZX201_REG_DBA_CBAC, "cbac" },
	{ ZX201_REG_DBA_SU_CFG1, "su_cfg1" },
	{ ZX201_REG_DBA_NEW_HEADER, "new_header" },
	{ ZX201_REG_DBA_OCFG, "ocfg" },
	{ ZX201_REG_DBA_EOM_EOF_CNT, "eom_eof_cnt" },
	{ ZX201_REG_DBA_SWITCH_REQ_ACK, "switch_req_ack" },
	{ ZX201_REG_DBA_CTRL_STA1, "ctrl_sta1" },
	{ ZX201_REG_DBA_CTRL_STA2, "ctrl_sta2" },
	{ ZX201_REG_DBA_ASC_STA3, "asc_sta3" },
	{ ZX201_REG_DBA_SU_ALARM, "su_alarm" },
	{ ZX201_REG_DBA_SU_DBG2, "su_dbg2" },
	{ ZX201_REG_DBA_BR_STA1, "br_sta1" },
};
#define ZX201_DBA_REG_EOM	5U

const char *zx201_dba_reg_name(unsigned int i)
{
	return i < 13U ? zx201_dba_regs[i].name : "";
}

uint32_t zx201_dba_reg_addr(unsigned int i)
{
	return i < 13U ? zx201_dba_regs[i].reg : 0U;
}

const char *zx201_dba_reason_name(uint8_t reason)
{
	switch (reason) {
	case FTTR_DBA_R_CONFIG: return "config";
	case FTTR_DBA_R_NATIVE: return "native_rx";
	case FTTR_DBA_R_GUARD: return "start_guard";
	case FTTR_DBA_R_CBARDY: return "bwmap_not_ready";
	case FTTR_DBA_R_INIT: return "start_failed";
	case FTTR_DBA_R_NO_GRANTS: return "no_grants";
	case FTTR_DBA_R_NO_GRANTS_PROV: return "no_grants_provisional";
	case FTTR_DBA_R_SN_WINDOW: return "sn_window_stuck";
	case FTTR_DBA_R_TABLE: return "table_write_timeout";
	case FTTR_DBA_R_STALLED: return "engine_stalled";
	case FTTR_DBA_R_MANUAL: return "manual";
	default: return "";
	}
}

static uint16_t zx201_dba_slot_alloc(unsigned int slot)
{
	return slot < FTTR_MAX_ONUS ? (uint16_t)slot :
	       (uint16_t)(0x100U + slot - FTTR_MAX_ONUS);
}

/* Read-modify-write of the bits in mask */
static int zx201_rmw(struct fttr_ctx *ctx, uint32_t reg, uint32_t mask, uint32_t val)
{
	uint32_t cur = 0;

	if (zx201_reg_read(ctx, reg, &cur) < 0)
		return -EIO;
	return zx201_reg_write(ctx, reg, (cur & ~mask) | (val & mask));
}

static bool zx201_dba_ind_done(struct fttr_ctx *ctx)
{
	uint32_t sta = 0;

	for (int i = 0; i < 200; i++) {
		if (zx201_reg_read(ctx, ZX201_REG_DBA_BWMST, &sta) == 0 && (sta & 1U))
			return true;
		usleep(20);
	}
	return false;
}

/* tcont_cfg_ram entry. Stock fpp_ponmac_ind_write @0x18f468: cmd first, then
 * the highest word down to dat0, whose write starts the access.
 */
static int zx201_dba_tbl_write(struct fttr_ctx *ctx, uint16_t alloc,
			       const uint32_t w[FTTR_DBA_WORDS])
{
	if (zx201_reg_write(ctx, ZX201_REG_DBA_BWMCMD,
			    (ZX201_DBA_MEM_TCONT_CFG << 20) | alloc) < 0)
		return -EIO;
	for (unsigned int i = FTTR_DBA_WORDS; i-- > 0;) {
		if (zx201_reg_write(ctx, ZX201_REG_DBA_BWMDAT(i), w[i]) < 0)
			return -EIO;
	}
	return zx201_dba_ind_done(ctx) ? 0 : -ETIMEDOUT;
}

/* Debug only: the engine's act/req of an entry (read outside tbl_req) */
static int zx201_dba_tbl_read(struct fttr_ctx *ctx, uint16_t alloc,
			      uint32_t w[FTTR_DBA_WORDS])
{
	if (zx201_reg_write(ctx, ZX201_REG_DBA_BWMCMD, ZX201_DBA_IND_RD |
			    (ZX201_DBA_MEM_TCONT_CFG << 20) | alloc) < 0 ||
	    !zx201_dba_ind_done(ctx))
		return -EIO;
	for (unsigned int i = 0; i < FTTR_DBA_WORDS; i++) {
		if (zx201_reg_read(ctx, ZX201_REG_DBA_BWMDAT(i), &w[i]) < 0)
			return -EIO;
	}
	return 0;
}

/* tcont_dynamic_table: BIT3 alloc_en, [1:0] burstprofile */
static int zx201_dba_dyn_write(struct fttr_ctx *ctx, uint16_t alloc, uint32_t val)
{
	return zx201_ind_write1(ctx, ZX201_REG_DBA_BWMCMD, ZX201_REG_DBA_BWMST,
				ZX201_REG_DBA_BWMDAT0, ZX201_DBA_MEM_TCONT_DYN,
				alloc, val);
}

static bool zx201_dba_load_saved(uint32_t v[ZX201_DBA_NSAVED])
{
	FILE *f = fopen(ZX201_DBA_SAVE, "r");
	unsigned int n = 0, x;

	if (!f)
		return false;
	while (n < ZX201_DBA_NSAVED && fscanf(f, "%x", &x) == 1)
		v[n++] = x;
	fclose(f);
	return n == ZX201_DBA_NSAVED;
}

/* Before the first hw write; kept until a static start or fallback used it */
static bool zx201_dba_save(struct fttr_ctx *ctx)
{
	static const char tmp[] = ZX201_DBA_SAVE ".tmp";
	uint32_t v[ZX201_DBA_NSAVED];
	FILE *f;
	bool ok = true;

	if (zx201_dba_load_saved(v))
		return true;
	for (unsigned int i = 0; i < ZX201_DBA_NSAVED; i++) {
		if (zx201_reg_read(ctx, zx201_dba_saved_regs[i], &v[i]) < 0)
			return false;
	}
	f = fopen(tmp, "w");
	if (!f)
		return false;
	for (unsigned int i = 0; i < ZX201_DBA_NSAVED; i++)
		ok = fprintf(f, "%08x\n", v[i]) > 0 && ok;
	ok = fclose(f) == 0 && ok;
	if (!ok || rename(tmp, ZX201_DBA_SAVE) != 0) {
		unlink(tmp);
		return false;
	}
	return true;
}

/*
 * Start guard: written before the hw start, removed once it has finished
 * (or fell back cleanly). Found at the next start, the earlier one never got
 * there (SPI wedge, crash, reboot); after FTTR_DBA_GUARD_MAX of them the
 * daemon keeps 'static' until the FTTR settings are saved again.
 */
static unsigned int zx201_dba_guard_read(void)
{
	FILE *f = fopen(ZX201_DBA_GUARD, "r");
	unsigned int n = 0;

	if (!f)
		return 0;
	if (fscanf(f, "starts=%u", &n) != 1)
		n = FTTR_DBA_GUARD_MAX;	/* unreadable: count it as full */
	fclose(f);
	return n;
}

static bool zx201_dba_guard_write(unsigned int n)
{
	static const char tmp[] = ZX201_DBA_GUARD ".tmp";
	FILE *f = fopen(tmp, "w");
	bool ok;

	if (!f)
		return false;
	ok = fprintf(f, "starts=%u\n", n) > 0;
	ok = fflush(f) == 0 && ok;
	ok = fsync(fileno(f)) == 0 && ok;
	ok = fclose(f) == 0 && ok;
	if (!ok || rename(tmp, ZX201_DBA_GUARD) != 0) {
		unlink(tmp);
		return false;
	}
	return true;
}

void zx201_dba_guard_reset(void)
{
	unlink(ZX201_DBA_GUARD);
}

static void zx201_dba_forget(struct fttr_ctx *ctx)
{
	memset(ctx->dba_en, 0, sizeof(ctx->dba_en));
	memset(ctx->dba_written, 0, sizeof(ctx->dba_written));
	memset(ctx->dba_shadow, 0, sizeof(ctx->dba_shadow));
	memset(&ctx->dba_table, 0, sizeof(ctx->dba_table));
	ctx->dba_table.gap_head = FTTR_DBA_NONE;
	ctx->dba_table.new_head = FTTR_DBA_NONE;
	ctx->dba_gap_head = FTTR_DBA_NONE;
	ctx->dba_new_head = FTTR_DBA_NONE;
	ctx->dba_gap_num = 0;
	ctx->dba_hw_valid = false;
	ctx->dba_regs_valid = false;
	ctx->dba_eom_have = false;
	ctx->dba_eom_seen = false;
	ctx->dba_eom_still = 0;
	ctx->dba_tbl_fail_streak = 0;
	ctx->dba_sn_fail_streak = 0;
	ctx->dba_fresh_strikes = 0;
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &ctx->onus[i];

		o->dba_omcc_mono = 0;
		o->dba_alive = false;
		o->dba_wd_logged = false;
		o->dba_wd_hold = false;
		o->dba_wd_struck = false;
		o->dba_alive_mono = 0;
		o->dba_ctr_valid = false;
		o->dba_tbl_valid = false;
	}
}

/* The registers of the hw start that differ from the copy written back;
 * returns how many
 */
static unsigned int zx201_dba_restore_saved(struct fttr_ctx *ctx,
					    const uint32_t v[ZX201_DBA_NSAVED])
{
	unsigned int n = 0;

	for (unsigned int i = 0; i < ZX201_DBA_NSAVED; i++) {
		uint32_t cur = 0;

		if (zx201_reg_read(ctx, zx201_dba_saved_regs[i], &cur) == 0 &&
		    cur == v[i])
			continue;
		(void)zx201_reg_write(ctx, zx201_dba_saved_regs[i], v[i]);
		n++;
	}
	return n;
}

/*
 * The engine off: no T-CONT is granted from the table any more, then the
 * clock stops (0x00020000, as the static start writes it) and the registers
 * of the hw start go back to what they were. all: every Alloc-ID this daemon
 * uses, for a state left by an earlier run.
 */
static void zx201_dba_teardown(struct fttr_ctx *ctx, bool all)
{
	uint32_t v[ZX201_DBA_NSAVED];

	for (unsigned int s = 0; s < FTTR_DBA_SLOTS; s++) {
		if (all || ctx->dba_en[s])
			(void)zx201_dba_dyn_write(ctx, zx201_dba_slot_alloc(s), 0U);
	}
	(void)zx201_reg_write(ctx, ZX201_REG_DBA_TMCTRL, 0x00020000U);
	if (zx201_dba_load_saved(v)) {
		(void)zx201_dba_restore_saved(ctx, v);
		unlink(ZX201_DBA_SAVE);
	} else {
		/* No copy (should not happen): at least the T-CONT function off */
		(void)zx201_rmw(ctx, ZX201_REG_DBA_TCONT_EN, 1U, 0U);
	}
	zx201_dba_forget(ctx);
}

/*
 * Static start. Touches nothing without the register copy of a hw start.
 * With it and the T-CONT function still on, a hw run of this daemon left the
 * engine on (procd respawn after a crash does not reset the mini-OLT): all
 * off. With the function off, either the mini-OLT was power cycled since
 * (every register as the copy has it, nothing to do) or a hw start stopped
 * before it switched the function on, with some registers already changed:
 * those go back to the copy.
 */
static void zx201_dba_leftover(struct fttr_ctx *ctx)
{
	uint32_t ten = 0;

	if (access(ZX201_DBA_SAVE, F_OK) != 0)
		return;
	if (zx201_reg_read(ctx, ZX201_REG_DBA_TCONT_EN, &ten) == 0 && !(ten & 1U)) {
		uint32_t v[ZX201_DBA_NSAVED];
		unsigned int n = 0;

		if (zx201_dba_load_saved(v))
			n = zx201_dba_restore_saved(ctx, v);
		if (n)
			fprintf(stderr, "zte-fttrd: hardware DBA start left unfinished, %u DBA registers put back for the static map\n",
				n);
		unlink(ZX201_DBA_SAVE);
		return;
	}
	fprintf(stderr, "zte-fttrd: hardware DBA left on by an earlier run, switching it off for the static map\n");
	zx201_dba_teardown(ctx, true);
}

/*
 * static: this daemon writes the bandwidth map itself, so the hardware DBA
 * clock stays off (what stock Sub_DbaManagerDisable does; stock itself
 * never runs without it). While it runs, the chip keeps replacing the
 * steady map with its own. The daemon start and a re-arm that did not get
 * hw DBA going (zx201_dba_rearm) end here.
 */
static int zx201_dba_static_start(struct fttr_ctx *ctx, uint32_t id)
{
	zx201_dba_leftover(ctx);
	if (zx201_dba_init_maps(ctx, id, NULL) < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_DBA_PLOAM_CTRL, 0x00000011U, id, "dba_ploam_ctrl") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_DBA_TMCTRL, 0x00020000U, id, "dba_tmctrl_off") < 0)
		return -EIO;
	return 0;
}

/*
 * Stock Sub_DbaManagerEnable @0x21ed00, after Sub_InitDbaManagerByLink:
 * DbaSetDefaultCfg, Drv_Tcont_FuncSet(1), BwMapInitToHW, DbaClockEnable,
 * Drv_CbaModeSet(1). Registers that stock writes field by field over what it
 * read are written the same way here. plo_byte1_g/g2 stay as
 * zx201_urx_apply_rate() set them: stock writes them in DbaSetDefaultCfg only
 * on some chip types, and here they belong to the receiver profile.
 * Returns 0 with hw DBA running, 1 when it fell back to static (the caller
 * then runs the static start), < 0 on an SPI wedge.
 */
static int zx201_dba_start(struct fttr_ctx *ctx, uint32_t id)
{
	const unsigned int starts = zx201_dba_guard_read();
	const int64_t t0 = fttr_mono_ms();
	unsigned int dyn_fail = 0;
	uint32_t tm = 0;
	bool ready = false;
	int rc;

	zx201_dba_forget(ctx);
	if (starts >= FTTR_DBA_GUARD_MAX) {
		fprintf(stderr, "zte-fttrd: hardware DBA: the last %u starts did not finish (%s), static map; saving the FTTR settings lets the next start try again\n",
			starts, ZX201_DBA_GUARD);
		ctx->dba_reason = FTTR_DBA_R_GUARD;
		return 1;
	}
	if (!zx201_dba_guard_write(starts + 1U))
		fprintf(stderr, "zte-fttrd: hardware DBA: cannot write %s, starting without the start guard\n",
			ZX201_DBA_GUARD);
	/* A fallback has to be able to put everything back */
	if (!zx201_dba_save(ctx)) {
		fprintf(stderr, "zte-fttrd: hardware DBA: cannot keep the DBA registers in %s, static map\n",
			ZX201_DBA_SAVE);
		ctx->dba_reason = FTTR_DBA_R_INIT;
		zx201_dba_guard_reset();
		return 1;
	}

	/* Sub_InitDbaManagerByLink: SetSnInsertMode(0) changes only sn_insert;
	 * AvailableUsBwSet then sets tcont_sleft0 / tcont_sleft1 to the values
	 * Dba_UsBwInit_Gpon computes (FTTR_DBA_SLEFT0/1), each by itself.
	 * DbaSetDefaultCfg sets sleft_allocen, bmax_breaken stays as read.
	 */
	rc = zx201_rmw_checked(ctx, ZX201_REG_DBA_SU_CFG3, (1U << 20) | 0xfffffU,
			       FTTR_DBA_SLEFT1, id, "dba_su_cfg3");
	if (!rc)
		rc = zx201_rmw_checked(ctx, ZX201_REG_DBA_SU_CFG2, (1U << 20) | 0xfffffU,
				       (1U << 20) | FTTR_DBA_SLEFT0, id, "dba_su_cfg2");
	/* Drv_Tdmdba_SetDefaultCfg @0x26a4f8 with BwManagerConfigInit_Gpon */
	if (!rc)
		rc = zx201_rmw_checked(ctx, ZX201_REG_DBA_ACCESS1, (0x7ffU << 11) | (0x3ffU << 1),
				       (FTTR_DBA_BURST_GAP << 11) | (FTTR_DBA_MAX_ACCESS << 1),
				       id, "dba_access1");
	if (!rc)
		rc = zx201_rmw_checked(ctx, ZX201_REG_DBA_ACCESS2, 0xff0000ffU,
				       (FTTR_DBA_FEC_LEN << 24) | FTTR_DBA_MIN_ACCESS,
				       id, "dba_access2");
	if (!rc)
		rc = zx201_rmw_checked(ctx, ZX201_REG_DBA_ASC_CFG, (0x3ffffU << 6) | 0x3fU,
				       (FTTR_FRAME_BYTES << 6) | FTTR_DBA_FRAMES_PER_MAP,
				       id, "dba_asc_cfg");
	/* be/na_rnd; gap_head empty until the first T-CONT */
	if (!rc)
		rc = zx201_rmw_checked(ctx, ZX201_REG_DBA_SU_CFG1, (0x1fffU << 8) | 0xffU,
				       (FTTR_DBA_NONE << 8) | (FTTR_DBA_RND << 4) | FTTR_DBA_RND,
				       id, "dba_su_cfg1");
	/* br_cfg0 fact 1 (cfg+0x29) and br_cfg1 cfg_br1_coef1 3 (cfg+0x28),
	 * the fields stock writes; both are also the reset values
	 */
	if (!rc)
		rc = zx201_rmw_checked(ctx, ZX201_REG_DBA_BR_CFG0, 0xfU, 1U, id, "dba_br_cfg0");
	if (!rc)
		rc = zx201_rmw_checked(ctx, ZX201_REG_DBA_BR_CFG1, 0x7U << 6, 3U << 6,
				       id, "dba_br_cfg1");
	/* sym_gpon_cfg: stock passes 0, symmetric slaves or not (@0x26b0ac). The
	 * rate goes with each T-CONT (rate_mode) and each window (ratemode).
	 */
	if (!rc)
		rc = zx201_rmw_checked(ctx, ZX201_REG_DBA_SYM_GPON_CFG, 0x3U, 0U, id, "dba_sym_gpon_cfg");
	/* ploam_ctrl {queue_status 0, ploam_en 0, time 3} (@0x26b1e4) */
	if (!rc)
		rc = zx201_write_checked(ctx, ZX201_REG_DBA_PLOAM_CTRL, 0x00000003U, id, "dba_ploam_ctrl");
	/* cpu_ctrl requests cleared (@0x26b2a8), empty chains */
	if (!rc)
		rc = zx201_rmw_checked(ctx, ZX201_REG_DBA_CPU_CTRL, 0x17U, 0U, id, "dba_cpu_ctrl");
	if (!rc)
		rc = zx201_rmw_checked(ctx, ZX201_REG_DBA_OCFG, 0x1fffU, 0U, id, "dba_ocfg");
	if (!rc)
		rc = zx201_rmw_checked(ctx, ZX201_REG_DBA_NEW_HEADER, 0x1fffU, FTTR_DBA_NONE,
				       id, "dba_new_header");
	if (rc < 0)
		return rc;

	/* Sub_InitDbaTcontDynamicRam: every T-CONT off, before the T-CONT
	 * function is switched on
	 */
	for (uint32_t a = 0; a < ZX201_DBA_TCONT_TABLE_SIZE; a++)
		dyn_fail += zx201_dba_dyn_write(ctx, (uint16_t)a, 0U) < 0;
	/* Drv_Tcont_FuncSet(1): tcont_func_en, the rest as read */
	if (zx201_rmw_checked(ctx, ZX201_REG_DBA_TCONT_EN, 1U, 1U, id, "dba_tcont_en") < 0)
		return -EIO;
	/* BwMapInitToHW */
	if (zx201_dba_init_maps(ctx, id, &ready) < 0)
		return -EIO;
	if (!ready || dyn_fail) {
		fprintf(stderr, "zte-fttrd: hardware DBA not started (%s), static map\n",
			!ready ? "BWmap engine never ready, stock gives up there too" :
			"T-CONT table not writable");
		zx201_dba_teardown(ctx, true);
		ctx->dba_reason = !ready ? FTTR_DBA_R_CBARDY : FTTR_DBA_R_INIT;
		zx201_dba_guard_reset();
		return 1;
	}
	/* DbaClockEnable (Drv_G_DbaClockStart @0x269d28): tmren 0, then 1.
	 * Stock set_tdmdba_tmctrl @0x270a20 writes the whole register with
	 * timer_cnt 0 and tmrsel as read, so 0x00000001 here too, not the
	 * timer_cnt 1 a static start or fallback leaves (0x00020000).
	 */
	if (zx201_reg_read(ctx, ZX201_REG_DBA_TMCTRL, &tm) < 0)
		return -EIO;
	tm &= 2U;
	if (zx201_write_checked(ctx, ZX201_REG_DBA_TMCTRL, tm, id, "dba_tmren_0") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_DBA_TMCTRL, tm | 1U, id, "dba_tmren_1") < 0 ||
	    /* Drv_CbaModeSet(1) */
	    zx201_rmw_checked(ctx, ZX201_REG_DBA_CBAC, 1U, 1U, id, "dba_cbae") < 0)
		return -EIO;

	ctx->dba_hw = true;
	ctx->dba_hw_valid = true;
	ctx->dba_active = true;	/* discovery runs on the normal pace */
	ctx->dba_reason = FTTR_DBA_R_NONE;
	zx201_dba_guard_reset();
	fprintf(stderr, "zte-fttrd: hardware DBA on (stock SR-DBA: sleft %u/%u, burst gap 0x%x, OMCC %u bytes/map, data fix %u ass %u B/s, max %u/%u Mb/s; guaranteed_mbps %u max_mbps %u; %lld ms)\n",
		FTTR_DBA_SLEFT0, FTTR_DBA_SLEFT1, FTTR_DBA_BURST_GAP, FTTR_DBA_OMCC_UNITS,
		FTTR_DBA_FIX_BPS, FTTR_DBA_ASS_BPS, FTTR_DBA_MAX_MBPS, FTTR_DBA_MAX_MBPS_SYM,
		ctx->cfg.guaranteed_mbps, ctx->cfg.max_mbps, (long long)(fttr_mono_ms() - t0));
	if (zx201_t3_ranged_want(ctx) > FTTR_T3_RANGED_MAX_HW)
		fprintf(stderr, "zte-fttrd: type 3 preamble after ranging %u limited to %u: hw DBA leaves 0x%x bytes between bursts\n",
			zx201_t3_ranged_want(ctx), FTTR_T3_RANGED_MAX_HW, FTTR_DBA_BURST_GAP);
	if (!ctx->urx_ind_ok)
		fprintf(stderr, "zte-fttrd: hardware DBA watchdog judges by PLOAMu and OMCI only (no burst counts without the URX indirect read)\n");
	return 0;
}

/* Back to the static map, at run time. Slaves in O5 stay online, but the
 * watchdog judges newly ranged slaves only by registrations that never got
 * through (FTTR_DBA_FRESH_STRIKES), so those were dropped before it came to
 * this. FTTR_DBA_R_NO_GRANTS_PROV (established slaves silent together) is
 * provisional: the caller sets dba_provisional, zx201_dba_provisional()
 * confirms it or re-arms hw DBA. Every other reason is final until the
 * daemon starts again.
 */
static void zx201_dba_fallback(struct fttr_ctx *ctx, uint8_t reason)
{
	if (!ctx->dba_hw)
		return;
	fprintf(stderr, "zte-fttrd: hardware DBA off (%s), back to the static map\n",
		zx201_dba_reason_name(reason));
	zx201_dba_teardown(ctx, false);
	ctx->dba_hw = false;
	ctx->dba_reason = reason;
	ctx->dba_provisional = false;
	ctx->dba_test_block = false;
	if (ctx->dba_fallbacks < UINT32_MAX)
		ctx->dba_fallbacks++;
	/* The static start, then the map of the slaves online */
	(void)zx201_dba_init_maps(ctx, ctx->chip_id, NULL);
	(void)zx201_write_checked(ctx, ZX201_REG_DBA_PLOAM_CTRL, 0x00000011U, ctx->chip_id, "dba_ploam_ctrl");
	(void)zx201_write_checked(ctx, ZX201_REG_DBA_TMCTRL, 0x00020000U, ctx->chip_id, "dba_tmctrl_off");
	/* Bursts per frame differ between the two: start the BIP watch over */
	ctx->bip_watch_valid = false;
	zx201_dba_static_map(ctx);
}

/*
 * Bring the T-CONT table in line with the slaves in O5. Only entries that
 * differ from what was written go out, inside one tbl_req window (stock
 * TcontTableWriteToHwDrvNonTdm @0x2197b0: OptStart, OptWait, per entry
 * ChangeSetToHw, FecChangeSetToHw, TcontStateCtrl, then the chain heads and
 * the number of entries, OptFinish). A T-CONT that goes is switched off at
 * once, outside the window; its entry is only unlinked.
 */
static int zx201_dba_sync(struct fttr_ctx *ctx)
{
	struct fttr_dba_in in[FTTR_MAX_ONUS];
	struct fttr_dba_table t;
	bool want[FTTR_DBA_SLOTS] = { false };
	const int64_t now = fttr_mono_sec();
	unsigned int n_in = 0;
	bool change = false;
	int rc = 0;

	if (!ctx->dba_hw)
		return 0;
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		const struct fttr_onu *o = &ctx->onus[i];

		if (!o->present || !o->online || o->blocked) {
			/* The next registration starts the watchdog afresh */
			ctx->onus[i].dba_omcc_mono = 0;
			ctx->onus[i].dba_alive = false;
			ctx->onus[i].dba_wd_logged = false;
			ctx->onus[i].dba_wd_hold = false;
			ctx->onus[i].dba_wd_struck = false;
			ctx->onus[i].dba_alive_mono = 0;
			continue;
		}
		in[n_in].onu_id = o->onu_id;
		in[n_in].rate = o->rate;
		in[n_in].data = fttr_onu_service_open(ctx, o);
		n_in++;
	}
	fttr_dba_build(in, n_in, ctx->cfg.guaranteed_mbps, ctx->cfg.max_mbps, &t);
	for (unsigned int k = 0; k < t.n; k++)
		want[t.e[k].slot] = true;

	for (unsigned int s = 0; s < FTTR_DBA_SLOTS; s++) {
		if (ctx->dba_en[s] && (!want[s] || ctx->dba_test_block)) {
			(void)zx201_dba_dyn_write(ctx, zx201_dba_slot_alloc(s), 0U);
			ctx->dba_en[s] = false;
		}
	}
	for (unsigned int k = 0; k < t.n; k++) {
		const struct fttr_dba_entry *e = &t.e[k];

		if (!ctx->dba_written[e->slot] ||
		    memcmp(ctx->dba_shadow[e->slot], e->w, sizeof(e->w)) ||
		    (!ctx->dba_en[e->slot] && !ctx->dba_test_block))
			change = true;
	}
	if (t.gap_head != ctx->dba_gap_head || t.new_head != ctx->dba_new_head ||
	    t.n != ctx->dba_gap_num)
		change = true;
	if (!change)
		return 0;

	if (zx201_rmw(ctx, ZX201_REG_DBA_CPU_CTRL, ZX201_DBA_CPU_TBL_REQ, ZX201_DBA_CPU_TBL_REQ) < 0 ||
	    !zx201_dba_wait(ctx, ZX201_REG_DBA_CHS, ZX201_DBA_CHS_TBL_ACK, ZX201_DBA_CHS_TBL_ACK)) {
		(void)zx201_rmw(ctx, ZX201_REG_DBA_CPU_CTRL, ZX201_DBA_CPU_TBL_REQ, 0U);
		if (ctx->dba_tbl_timeouts < UINT32_MAX)
			ctx->dba_tbl_timeouts++;
		if (++ctx->dba_tbl_fail_streak >= FTTR_DBA_TBL_FAIL_MAX) {
			zx201_dba_fallback(ctx, FTTR_DBA_R_TABLE);
			return -ETIMEDOUT;
		}
		fprintf(stderr, "zte-fttrd: hardware DBA: no tbl_ack, T-CONT table not written (%u/%u)\n",
			ctx->dba_tbl_fail_streak, FTTR_DBA_TBL_FAIL_MAX);
		return -ETIMEDOUT;
	}
	/* From the end of the chain: every link points at an entry written */
	for (unsigned int k = t.n; k-- > 0 && !rc;) {
		const struct fttr_dba_entry *e = &t.e[k];
		const unsigned int s = e->slot;

		if (!ctx->dba_written[s] || memcmp(ctx->dba_shadow[s], e->w, sizeof(e->w))) {
			rc = zx201_dba_tbl_write(ctx, e->alloc, e->w);
			if (rc)
				break;
			memcpy(ctx->dba_shadow[s], e->w, sizeof(e->w));
			ctx->dba_written[s] = true;
		}
		/* The OMCC of this registration is in the table from now on */
		if (s < FTTR_MAX_ONUS && !ctx->onus[s].dba_omcc_mono)
			ctx->onus[s].dba_omcc_mono = now;
		if (ctx->dba_en[s] || ctx->dba_test_block)
			continue;
		/* FecChangeSetToHw (burst profile 0), TcontStateCtrl (enable) */
		rc = zx201_dba_dyn_write(ctx, e->alloc, 0U);
		if (!rc)
			rc = zx201_dba_dyn_write(ctx, e->alloc, ZX201_DBA_ALLOC_EN);
		if (!rc)
			ctx->dba_en[s] = true;
	}
	/* TcontCfgFreshParamSet: new chain head, gap chain head, entries */
	if (!rc)
		rc = zx201_rmw(ctx, ZX201_REG_DBA_NEW_HEADER, 0x1fffU, t.new_head);
	if (!rc)
		rc = zx201_rmw(ctx, ZX201_REG_DBA_SU_CFG1, 0x1fffU << 8, (uint32_t)t.gap_head << 8);
	if (!rc)
		rc = zx201_rmw(ctx, ZX201_REG_DBA_OCFG, 0x1fffU, t.n);
	(void)zx201_rmw(ctx, ZX201_REG_DBA_CPU_CTRL, ZX201_DBA_CPU_TBL_REQ, 0U);
	if (rc) {
		/* Whatever is in the chip now, the next sync writes it all */
		memset(ctx->dba_written, 0, sizeof(ctx->dba_written));
		ctx->dba_gap_num = 0xffffU;
		if (ctx->dba_tbl_timeouts < UINT32_MAX)
			ctx->dba_tbl_timeouts++;
		if (++ctx->dba_tbl_fail_streak >= FTTR_DBA_TBL_FAIL_MAX)
			zx201_dba_fallback(ctx, FTTR_DBA_R_TABLE);
		return rc;
	}
	ctx->dba_gap_head = t.gap_head;
	ctx->dba_new_head = t.new_head;
	ctx->dba_gap_num = (uint16_t)t.n;
	ctx->dba_table = t;
	ctx->dba_tbl_fail_streak = 0;
	if (ctx->dba_tbl_writes < UINT32_MAX)
		ctx->dba_tbl_writes++;
	if (t.ass_scaled)
		fprintf(stderr, "zte-fttrd: hardware DBA: guaranteed_mbps %u x %u slaves is more than the upstream holds, assured scaled down\n",
			ctx->cfg.guaranteed_mbps, n_in);
	return 0;
}

/*
 * A discovery or ranging window through SN memory (stock
 * Sub_RangingWriteMapToHWBySnMem @0x20f798): wait until the engine took the
 * one before (Drv_SnMemCfgOptWait), write the entries, then dba_cpu_ctrl
 * with the last entry index and one play (Drv_DbaCpuCtrlSet @0x22c898). The
 * engine inserts it into its next map and clears sn_start.
 */
static void zx201_dba_sn_window(struct fttr_ctx *ctx, const struct zx201_bwm_entry *e,
				unsigned int n)
{
	uint32_t cc = 0;

	if (!zx201_dba_wait(ctx, ZX201_REG_DBA_CPU_CTRL, ZX201_DBA_CPU_SN_START, 0U))
		fprintf(stderr, "zte-fttrd: hardware DBA: previous SN window still pending\n");
	for (unsigned int i = 0; i < n; i++) {
		if (zx201_ind_write2(ctx, ZX201_REG_DBA_BWMCMD, ZX201_REG_DBA_BWMST,
				     ZX201_REG_DBA_BWMDAT0, ZX201_REG_DBA_BWMDAT1,
				     ZX201_DBA_MEM_SN, i, e[i].hi, e[i].lo) < 0)
			goto stuck;
	}
	if (zx201_reg_read(ctx, ZX201_REG_DBA_CPU_CTRL, &cc) < 0)
		goto stuck;
	cc &= ~((0xfffU << 11) | (0x3fU << 5));
	cc |= (1U << 11) | ((n - 1U) << 5) | ZX201_DBA_CPU_SN_START;
	if (zx201_reg_write(ctx, ZX201_REG_DBA_CPU_CTRL, cc) < 0)
		goto stuck;
	if (ctx->dba_sn_windows < UINT32_MAX)
		ctx->dba_sn_windows++;
	if (zx201_dba_wait(ctx, ZX201_REG_DBA_CPU_CTRL, ZX201_DBA_CPU_SN_START, 0U)) {
		ctx->dba_sn_fail_streak = 0;
		return;
	}
stuck:
	if (ctx->dba_sn_timeouts < UINT32_MAX)
		ctx->dba_sn_timeouts++;
	if (++ctx->dba_sn_fail_streak >= FTTR_DBA_SN_FAIL_MAX)
		zx201_dba_fallback(ctx, FTTR_DBA_R_SN_WINDOW);
}

/*
 * Watchdog, once per poll after the burst counts. Falls back only on
 * evidence that no slave gets grants, never because one went quiet: a slave
 * that showed life after its OMCC T-CONT was written and then fell silent may
 * have been unplugged (it stays in O5 until FTTR_ONU_STALE_SEC).
 * Evidence is either
 *  - newly ranged slaves that have shown no life at all since their OMCC
 *    T-CONT was written, while no other slave is heard: one strike per
 *    registration (dba.fresh_strikes), FTTR_DBA_FRESH_STRIKES of them with
 *    no slave heard in between fall back, for good (no_grants). Several
 *    slaves never heard at once add up at once (a master start with three
 *    of them ranging falls back on the first judgement, two need one more).
 *    One such registration alone may be a receive problem of that slave
 *    (phase, EqD): it is dropped and ranges again. Established slaves that
 *    are silent too do not make it more: they may just have been unplugged
 *    (a lone slave that never gets through for good still falls back on the
 *    third, as the hw DBA cannot be told apart from it then); or
 *  - two or more established slaves that all fell silent together. They may
 *    as well have lost power together or the master's fibre may have been
 *    pulled, so this fallback is provisional (no_grants_provisional, see
 *    zx201_dba_provisional): fast, as an engine that stopped granting must
 *    not cost a long outage, but undone if no slave is heard under static.
 *    Not if a slave that is not judged was heard well after them (more
 *    than FTTR_DBA_WD_SPREAD_SEC): a slave whose silence proves nothing
 *    (bursts not counted and not asked over OMCI every poll: 2.488G or no
 *    URX counts, LOID pending or rejected) still shows grants when it is
 *    heard, so the others were unplugged. Heard within that of them, it
 *    may have fallen silent with them (OMCI is stamped as it comes, bursts
 *    at the poll): judged once it has been silent FTTR_DBA_WD_SEC too.
 * Life is a counted burst (the poll's burst_det_delta, which needs the URX
 * indirect read) or a PLOAMu or OMCI frame (last_seen_mono, which needs
 * neither). Each slave is judged over FTTR_DBA_WD_SEC only when its bursts
 * are counted (this O5; a newly ranged one if 1.244G), else over
 * FTTR_DBA_WD_NOBURST_SEC, and then only if it is asked over OMCI every poll.
 * Slaves that were online while the laser was off are judged only once
 * heard after it.
 */
static void zx201_dba_watchdog(struct fttr_ctx *ctx, int64_t now)
{
	struct fttr_onu *fresh = NULL;
	struct fttr_onu *due[FTTR_MAX_ONUS];
	unsigned int n_est = 0, n_alive = 0, n_due = 0;
	int64_t lo = INT64_MAX, hi = 0, unj = 0;

	if (!ctx->dba_hw || ctx->relight_pending || !ctx->laser_on)
		return;
	/* The laser was off (relight, relock, laser_off, reload) since the
	 * last look: the slaves online then lost the downstream and may have
	 * to register again. Judge them only once heard after it.
	 */
	if (ctx->dba_dark) {
		ctx->dba_dark = false;
		ctx->dba_lit_mono = now;
		for (int i = 0; i < FTTR_MAX_ONUS; i++) {
			if (ctx->onus[i].online && ctx->onus[i].dba_omcc_mono)
				ctx->onus[i].dba_wd_hold = true;
		}
	}
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &ctx->onus[i];
		/* Bursts counted for it in this O5: its counter works */
		const bool counted = ctx->urx_ind_ok && o->burst_valid && o->burst_det_o5;
		int64_t wd, t = 0;

		if (!o->present || !o->online || o->blocked || !o->dba_omcc_mono)
			continue;
		if (o->burst_valid && o->burst_det_delta)
			t = now;
		if (o->last_seen_mono > o->dba_omcc_mono && o->last_seen_mono > t)
			t = o->last_seen_mono;
		if (o->dba_wd_hold) {
			if (t <= ctx->dba_lit_mono)
				continue;
			o->dba_wd_hold = false;
		}
		if (t) {
			o->dba_alive = true;
			if (t > o->dba_alive_mono) {
				/* Heard anew: grants get through */
				ctx->dba_fresh_strikes = 0;
				o->dba_alive_mono = t;
			}
		}
		if (!o->dba_alive) {
			wd = ctx->urx_ind_ok && o->rate == FTTR_RATE_GPON ?
			     FTTR_DBA_WD_SEC : FTTR_DBA_WD_NOBURST_SEC;
			if (now - o->dba_omcc_mono >= wd) {
				fresh = o;
				/* A 2.488G slave that never gets through is more
				 * likely a receive problem at that rate: no strike,
				 * or it would cost the 1.244G slaves the hw DBA
				 */
				if (o->rate == FTTR_RATE_SYM) {
					if (!o->dba_wd_logged) {
						o->dba_wd_logged = true;
						fprintf(stderr, "zte-fttrd: onu=%u SN=%s (2.488G) nothing from it since its T-CONT was written: not counted against the hardware DBA\n",
							o->onu_id, o->sn);
					}
				} else if (!o->dba_wd_struck) {
					due[n_due++] = o;
				}
			}
			continue;
		}
		if (!counted && !fttr_onu_service_open(ctx, o)) {
			/* Not judged: silent proves nothing, heard is heard */
			if (o->dba_alive_mono > unj)
				unj = o->dba_alive_mono;
			continue;
		}
		wd = counted ? FTTR_DBA_WD_SEC : FTTR_DBA_WD_NOBURST_SEC;
		n_est++;
		if (now - o->dba_alive_mono < wd)
			n_alive++;
		if (o->dba_alive_mono < lo)
			lo = o->dba_alive_mono;
		if (o->dba_alive_mono > hi)
			hi = o->dba_alive_mono;
	}
	if (n_alive) {
		if (fresh && !fresh->dba_wd_logged) {
			fresh->dba_wd_logged = true;
			fprintf(stderr, "zte-fttrd: onu=%u SN=%s nothing from it since its T-CONT was written, but other slaves get through: not the DBA\n",
				fresh->onu_id, fresh->sn);
		}
		return;
	}
	if (n_due) {
		/* No other slave heard (any established ones are silent too):
		 * one strike per registration, so several slaves never heard
		 * at once (a master start with all of them ranging) add up at
		 * once
		 */
		for (unsigned int k = 0; k < n_due; k++) {
			due[k]->dba_wd_struck = true;
			if (ctx->dba_fresh_strikes < UINT8_MAX)
				ctx->dba_fresh_strikes++;
		}
		fresh = due[n_due - 1];
		if (ctx->dba_fresh_strikes >= FTTR_DBA_FRESH_STRIKES) {
			fprintf(stderr, "zte-fttrd: hardware DBA watchdog: onu=%u SN=%s sent nothing in %llds after its T-CONT was written (%u slave(s) in this check, %u established, silent), registration %u in a row that never got through\n",
				fresh->onu_id, fresh->sn, (long long)(now - fresh->dba_omcc_mono),
				n_due, n_est, ctx->dba_fresh_strikes);
			zx201_dba_fallback(ctx, FTTR_DBA_R_NO_GRANTS);
			return;
		}
		fprintf(stderr, "zte-fttrd: hardware DBA watchdog: onu=%u SN=%s sent nothing in %llds after its T-CONT was written and no other slave is heard (%s; %u/%u registrations in a row): left to register again\n",
			fresh->onu_id, fresh->sn, (long long)(now - fresh->dba_omcc_mono),
			n_est ? "the established ones are silent too, maybe unplugged" :
			"no established slave to compare with",
			ctx->dba_fresh_strikes, FTTR_DBA_FRESH_STRIKES);
	}
	if (n_est >= 2U && hi - lo <= FTTR_DBA_WD_SPREAD_SEC) {
		if (unj > hi + FTTR_DBA_WD_SPREAD_SEC) {
			/* Grants went on after they fell silent */
			if (ctx->dba_wd_unj_hi != hi) {
				ctx->dba_wd_unj_hi = hi;
				fprintf(stderr, "zte-fttrd: hardware DBA watchdog: all %u judged slaves fell silent together, but a slave not judged was heard %llds after them: unplugged, not the DBA\n",
					n_est, (long long)(unj - hi));
			}
			return;
		}
		/* Heard just after them: silent with them, or heard again soon */
		if (unj > hi && now - unj < FTTR_DBA_WD_SEC)
			return;
		if (ctx->dba_rearms >= FTTR_DBA_REARM_MAX) {
			fprintf(stderr, "zte-fttrd: hardware DBA watchdog: all %u slaves fell silent together, %u re-arms used: static until restart\n",
				n_est, ctx->dba_rearms);
			zx201_dba_fallback(ctx, FTTR_DBA_R_NO_GRANTS);
			return;
		}
		fprintf(stderr, "zte-fttrd: hardware DBA watchdog: all %u slaves fell silent together (or lost power, or the fibre): static for now, hw again unless a slave is heard within %llds\n",
			n_est, (long long)FTTR_DBA_CONFIRM_SEC);
		zx201_dba_fallback(ctx, FTTR_DBA_R_NO_GRANTS_PROV);
		ctx->dba_provisional = true;
		ctx->dba_rearm_wait_logged = false;
		ctx->dba_prov_mono = now;
	}
}

/*
 * hw DBA again after a provisional fallback that no slave confirmed,
 * through the same start as the daemon's (zx201_dba_start): the start
 * guard counts it like any start and is cleared again once it finished,
 * the register copy is taken anew (teardown removed the last one). Only
 * when no slave is online or registering: the caller checks it, at the end
 * of a poll, so no discovery or ranging window is open either. If the start
 * does not get hw DBA going, the static start follows and static stays (for
 * good: the start says why). Returning 1 (engine not ready, table, guard)
 * that is what the daemon start does too; returning < 0 (a checked write
 * did not stick) the daemon start gives up with the laser off, the re-arm
 * goes on static instead (start_failed), the start guard left counted
 * until a reload or the next start.
 */
static void zx201_dba_rearm(struct fttr_ctx *ctx, int64_t now)
{
	int drc;

	ctx->dba_provisional = false;
	if (ctx->dba_rearms < UINT32_MAX)
		ctx->dba_rearms++;
	fprintf(stderr, "zte-fttrd: hardware DBA: no slave heard in %llds since the no_grants_provisional fallback, they were gone, not the grants: hardware DBA again (re-arm %u/%u)\n",
		(long long)(now - ctx->dba_prov_mono), ctx->dba_rearms, FTTR_DBA_REARM_MAX);
	drc = zx201_dba_start(ctx, ctx->chip_id);
	if (!drc) {
		/* Bursts per frame differ between the two: start the BIP watch over */
		ctx->bip_watch_valid = false;
		return;
	}
	if (drc < 0) {
		/* Stopped half way: the start guard stays counted, the
		 * register copy puts back what it changed
		 */
		fprintf(stderr, "zte-fttrd: hardware DBA re-arm failed (%d), static map\n", drc);
		ctx->dba_reason = FTTR_DBA_R_INIT;
	}
	ctx->dba_hw = false;
	(void)zx201_dba_static_start(ctx, ctx->chip_id);
	ctx->bip_watch_valid = false;
	zx201_dba_static_map(ctx);
}

/*
 * After a no_grants_provisional fallback, once per poll (static mode, with
 * the laser on). A slave heard under the static map since then, after it
 * reached O5 (a ranging answer alone does not count: ranging windows need no
 * grants), confirms it: no_grants, static until the daemon starts again.
 * Power back within the window looks the same, so that confirms it too.
 * Otherwise, FTTR_DBA_CONFIRM_SEC after it, the slaves were gone: re-arm
 * as soon as no slave is online or registering. The laser off in between
 * starts the window over, the slaves could not answer then.
 */
static void zx201_dba_provisional(struct fttr_ctx *ctx, int64_t now)
{
	const char *busy = NULL;

	if (!ctx->dba_provisional || ctx->dba_hw)
		return;
	if (ctx->dba_dark) {
		ctx->dba_dark = false;
		ctx->dba_prov_mono = now;
	}
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		const struct fttr_onu *o = &ctx->onus[i];
		int64_t t = 0;

		if (!o->present || o->blocked)
			continue;
		if (o->online) {
			if (o->burst_valid && o->burst_det_delta)
				t = now;
			if (o->last_seen_mono > t)
				t = o->last_seen_mono;
			if (t > ctx->dba_prov_mono && t > o->online_since_mono) {
				ctx->dba_provisional = false;
				ctx->dba_reason = FTTR_DBA_R_NO_GRANTS;
				fprintf(stderr, "zte-fttrd: hardware DBA: onu=%u SN=%s heard under the static map %llds after the no_grants_provisional fallback: confirmed, static until restart\n",
					o->onu_id, o->sn, (long long)(now - ctx->dba_prov_mono));
				return;
			}
			busy = "online";
		} else if (o->state == ONU_STATE_O4_RANGING && !busy) {
			/* The only state of a slave registering but not online
			 * (an FTTR reload with enabled 0 leaves O5 / OMCI
			 * synced behind without online)
			 */
			busy = "ranging";
		}
	}
	if (now - ctx->dba_prov_mono < FTTR_DBA_CONFIRM_SEC)
		return;
	if (ctx->relight_pending || !ctx->laser_on)
		busy = "laser restart";
	if (busy) {
		if (!ctx->dba_rearm_wait_logged) {
			ctx->dba_rearm_wait_logged = true;
			fprintf(stderr, "zte-fttrd: hardware DBA: re-arm due, waiting (a slave %s)\n",
				busy);
		}
		return;
	}
	zx201_dba_rearm(ctx, now);
}

/*
 * Seconds left of the confirmation window after a no_grants_provisional
 * fallback (0 when none is open, or it ran out and the re-arm waits). With
 * the laser off the window does not run: the first poll with it on again
 * starts it over (zx201_dba_provisional), so the whole window is left.
 */
int64_t zx201_dba_confirm_left(const struct fttr_ctx *ctx, int64_t now)
{
	int64_t left;

	if (!ctx->dba_provisional)
		return 0;
	if (ctx->dba_dark || !ctx->laser_on || !ctx->cfg.enabled)
		return FTTR_DBA_CONFIRM_SEC;
	left = FTTR_DBA_CONFIRM_SEC - (now - ctx->dba_prov_mono);
	return left > 0 ? left : 0;
}

/* Poll, hw mode: table retry, global registers, per-T-CONT counters, the
 * map counter and the watchdog. In static mode only the provisional
 * fallback, which may start hw mode again.
 */
static void zx201_dba_poll(struct fttr_ctx *ctx, int64_t now)
{
	bool ok = true;

	zx201_dba_provisional(ctx, now);
	if (!ctx->dba_hw)
		return;
	(void)zx201_dba_sync(ctx);
	if (!ctx->dba_hw)
		return;
	for (unsigned int i = 0; i < 13U; i++)
		ok = zx201_reg_read(ctx, zx201_dba_regs[i].reg, &ctx->dba_regs[i]) == 0 && ok;
	ctx->dba_regs_valid = ok;
	/* The engine sends a map every 500 us. Only once the counter has been
	 * seen moving does a counter standing still count as a stall.
	 */
	if (ok && ctx->laser_on) {
		const uint32_t v = ctx->dba_regs[ZX201_DBA_REG_EOM];

		if (ctx->dba_eom_have && v != ctx->dba_eom_last) {
			ctx->dba_eom_seen = true;
			ctx->dba_eom_still = 0;
		} else if (ctx->dba_eom_have && ctx->dba_eom_seen &&
			   ++ctx->dba_eom_still >= FTTR_DBA_EOM_STILL_MAX) {
			zx201_dba_fallback(ctx, FTTR_DBA_R_STALLED);
			return;
		}
		ctx->dba_eom_last = v;
		ctx->dba_eom_have = true;
	}
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &ctx->onus[i];
		const uint32_t base = (uint32_t)o->onu_id * ZX201_URX_ONU_INFO_WORDS;
		const uint16_t al[2] = { o->onu_id, o->alloc_id };

		if (!o->present || !o->online || o->blocked)
			continue;
		/* Raw values; whether they clear on read is for the bench to say */
		o->dba_ctr_valid = ctx->urx_ind_ok &&
			zx201_urx_read(ctx, ZX201_URX_MEM_ONU_INFO, base + ZX201_URX_INFO_DBRU_VLD, &o->dba_vld_dbru) == 0 &&
			zx201_urx_read(ctx, ZX201_URX_MEM_ONU_INFO, base + ZX201_URX_INFO_DBRU_ERR, &o->dba_err_dbru) == 0;
		for (int k = 0; k < 2 && o->dba_ctr_valid; k++) {
			o->dba_ctr_valid =
				zx201_urx_read(ctx, ZX201_URX_MEM_TCONT_STAT, al[k] * 2U, &o->dba_pl[k]) == 0 &&
				zx201_urx_read(ctx, ZX201_URX_MEM_TCONT_STAT, al[k] * 2U + 1U, &o->dba_idle[k]) == 0 &&
				zx201_urx_read(ctx, ZX201_URX_MEM_DBRU, al[k], &o->dba_dbru[k]) == 0;
		}
		o->dba_tbl_valid = false;
		if (ctx->cfg.debug) {
			uint32_t w[FTTR_DBA_WORDS];

			o->dba_tbl_valid = true;
			for (int k = 0; k < 2 && o->dba_tbl_valid; k++) {
				o->dba_tbl_valid = zx201_dba_tbl_read(ctx, al[k], w) == 0;
				o->dba_act[k] = fttr_dba_field_get(w, 115, 96);
				o->dba_req[k] = fttr_dba_field_get(w, 147, 128);
			}
		}
	}
	zx201_dba_watchdog(ctx, now);
}

/* ubus reload: guaranteed_mbps / max_mbps may have changed */
void zx201_dba_cfg_changed(struct fttr_ctx *ctx)
{
	if (ctx->hw_ready && ctx->dba_hw)
		(void)zx201_dba_sync(ctx);
}

/* ubus action dba_static: back to the static map now, until a restart.
 * After a provisional fallback: static for good, no re-arm.
 */
int zx201_dba_manual_static(struct fttr_ctx *ctx)
{
	if (ctx->hw_ready && !ctx->dba_hw && ctx->dba_provisional) {
		ctx->dba_provisional = false;
		ctx->dba_reason = FTTR_DBA_R_MANUAL;
		fprintf(stderr, "zte-fttrd: hardware DBA: provisional fallback kept by hand, static until restart\n");
		return 0;
	}
	if (!ctx->hw_ready || !ctx->dba_hw)
		return -EALREADY;
	zx201_dba_fallback(ctx, FTTR_DBA_R_MANUAL);
	return 0;
}

/* ubus action dba_test_block (bench T7): every T-CONT switched off and kept
 * off, as if the engine gave no grants, until the watchdog falls back
 */
int zx201_dba_test_block(struct fttr_ctx *ctx)
{
	if (!ctx->hw_ready || !ctx->dba_hw)
		return -EALREADY;
	fprintf(stderr, "zte-fttrd: hardware DBA: test, every T-CONT switched off until the watchdog falls back\n");
	ctx->dba_test_block = true;
	(void)zx201_dba_sync(ctx);
	return 0;
}

static void zx201_dba_rebuild_steady_map(struct fttr_ctx *ctx)
{
	if (ctx->dba_hw)
		(void)zx201_dba_sync(ctx);
	else
		zx201_dba_static_map(ctx);
}

/* alt: listen with the second reset lead; ONUs in O5 may lose a few frames.
 * rate: FTTR_RATE_SYM plays the stock window for symmetric slaves, ratemode in
 * all four entries and a grant of 7 units.
 */
static void zx201_dba_open_quiet_window(struct fttr_ctx *ctx, uint16_t alloc_id,
					bool is_sn, bool alt, uint8_t rate)
{
	/* Factory Sub_GponRangingWndBuild (xpondrvARM32.bin @ 0x20cb5c + 0x26f3c8) 4-entry QW:
	 * Entry 0 (Frame 0):   0x850ff000 (FIRST|RANG_WIN|END_OF_FRM, 30..19439)
	 * Entry 1 (Frame 1a):  0x040ff000 (RANG_WIN, 0..14200)
	 * Entry 2 (Frame 1b):  SN_Request / Ranging_Request (14201..14213)
	 * Entry 3 (Frame 1c):  0x470ff000 (LAST|RANG_WIN|END_OF_FRM|END_OF_MAP, 14214..19400)
	 */
	struct zx201_bwm_entry qwin[4];
	const uint32_t rm = zx201_rm(rate);
	const uint16_t stop = rate == FTTR_RATE_SYM ? FTTR_SYM_GRANT_STOP : 14213U;
	uint32_t f_grant = ZX201_BWM_FIRST_OF_BURST | ZX201_BWM_LAST_OF_BURST |
			   ZX201_BWM_PLOAM_EN | rm |
			   (is_sn ? ZX201_BWM_SN_ACCESS : ZX201_BWM_RANG_ACCESS);

	/* Only the legacy 2x setup has a second lead */
	if (rm || ctx->urx_prof != FTTR_URX_LEGACY)
		alt = false;

	/* The other reset lead changes how online ONUs are received too */
	if (alt)
		ctx->drift_disturbed = true;
	ctx->qwin_rate = rate;

	qwin[0] = zx201_make_bwm(0x00ffU, 30, 19439,
				 ZX201_BWM_FIRST_OF_BURST | ZX201_BWM_RANG_WIN |
				 ZX201_BWM_END_OF_FRM | rm);
	qwin[1] = zx201_make_bwm(0x00ffU, 0, 14200, ZX201_BWM_RANG_WIN | rm);
	qwin[2] = zx201_make_bwm(alloc_id, 14201, stop, f_grant);
	qwin[3] = zx201_make_bwm(0x00ffU, (uint16_t)(stop + 1U), 19400,
				 ZX201_BWM_LAST_OF_BURST | ZX201_BWM_RANG_WIN |
				 ZX201_BWM_END_OF_FRM | ZX201_BWM_END_OF_MAP | rm);
	/* hw DBA: the same window through SN memory, played once in the
	 * engine's next map (stock sendnum 1; it runs in every discovery round)
	 */
	if (ctx->dba_hw) {
		if (alt)
			zx201_urx_set_lead(ctx, ZX201_LEAD_ALT);
		zx201_dba_sn_window(ctx, qwin, 4U);
		/* The answer comes about 1.1 ms after the engine took it */
		usleep(FTTR_DBA_SN_LEAD_US);
		if (alt)
			zx201_urx_set_lead(ctx, ZX201_LEAD_LEGACY);
		usleep(3500);
		return;
	}
	/* The chip falls back to the steady map by itself after these cycles */
	if (alt)
		zx201_urx_set_lead(ctx, ZX201_LEAD_ALT);
	(void)zx201_dba_commit_bwmap(ctx, qwin, 4, FTTR_QWIN_CYCLES);
	usleep(FTTR_QWIN_CYCLES * 250U + 500U);
	if (alt)
		zx201_urx_set_lead(ctx, ZX201_LEAD_LEGACY);
	/* Allow ONU random delay (0..48us) + round-trip + PLOAMu FIFO latch */
	usleep(3500);
}

static void zx201_send_ploamd_repeat(struct fttr_ctx *ctx, uint8_t onu_id,
				     uint8_t msg_id, const uint8_t payload[10],
				     int repeat)
{
	/* Hardware dplm_ctl=0x7 already transmits 3 copies per write */
	(void)repeat;
	(void)zx201_send_ploamd(ctx, onu_id, msg_id, payload);
	usleep(500);
}

/* Assign_Alloc-ID (msg_id=0x0a): Data T-CONT = 0x100 + onu_id */
static void zx201_send_assign_alloc(struct fttr_ctx *ctx, const struct fttr_onu *o)
{
	uint8_t aa_pl[10] = { 0 };

	aa_pl[0] = (uint8_t)((o->alloc_id >> 4) & 0xffU);
	aa_pl[1] = (uint8_t)((o->alloc_id & 0x0fU) << 4);
	aa_pl[2] = 0x01; /* GPON GEM payload */
	zx201_send_ploamd_repeat(ctx, o->onu_id, 0x0aU, aa_pl, 3);
}

/* URSM destinations of the data GEMs. Closed means dropped: the tables outlive
 * a restart of this daemon, so they are written either way.
 * The shared GEMs carry downstream only (the slaves get them as ANI-to-UNI) and
 * this table is about upstream. Legacy mode sets them as it always did; with
 * LOID authentication they stay closed, or a slave that has not passed could
 * send on them once any other one has.
 */
static void zx201_set_service_gems(struct fttr_ctx *ctx, const struct fttr_onu *o,
				   bool svc)
{
	const uint8_t shared = svc && ctx->cfg.loid_mode == FTTR_LOID_LEGACY ? 1U : 0U;

	(void)zx201_set_gem_dest(ctx, o->data_gem, svc ? 1U : 0U); /* 1 = ETH DATA 0x0702 */
	(void)zx201_set_gem_dest(ctx, 0x0ffdU, shared);     /* Multicast GEM */
	(void)zx201_set_gem_dest(ctx, 0x0ffeU, shared);     /* Broadcast GEM */
}

static bool zx201_sym_online(const struct fttr_ctx *ctx)
{
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		if (ctx->onus[i].present && ctx->onus[i].online &&
		    ctx->onus[i].rate == FTTR_RATE_SYM)
			return true;
	}
	return false;
}

static int zx201_online_count(const struct fttr_ctx *ctx)
{
	int n = 0;

	for (int i = 0; i < FTTR_MAX_ONUS; i++)
		n += ctx->onus[i].present && ctx->onus[i].online &&
		     !ctx->onus[i].blocked;
	return n;
}

static void zx201_send_ranging_time(struct fttr_ctx *ctx, const struct fttr_onu *o)
{
	uint8_t pl[10] = { 0 };	/* path = 0, EqD[31:0] BE */

	put_be32(&pl[1], o->eqd_bits + o->eqd_adj);
	zx201_send_ploamd_repeat(ctx, o->onu_id, 0x04U, pl, 3);
}

/*
 * Type 3 preamble lengths in use. The uci overrides apply to a 1.244G native
 * receiver only: with 2x oversampling zx201_tune_onu() sweeps the preamble,
 * and its table must stay as it is.
 */
uint8_t zx201_t3_preranged(const struct fttr_ctx *ctx)
{
	if (ctx->urx_2x)
		return zx201_urx_stock(ctx) ? FTTR_T3_PRERANGED : FTTR_T3_PRERANGED_LEGACY;
	return ctx->cfg.t3_preranged ? ctx->cfg.t3_preranged : FTTR_T3_NATIVE;
}

_Static_assert(FTTR_T3_NATIVE == FTTR_T3_PRERANGED,
	       "the native stock setup has the stock preamble before ranging");
_Static_assert(FTTR_T3_NATIVE <= FTTR_T3_RANGED_MAX,
	       "native preamble does not fit the gap of the static map");

/* Before the limit of the hw DBA gap */
static uint8_t zx201_t3_ranged_want(const struct fttr_ctx *ctx)
{
	if (ctx->urx_2x)
		return zx201_urx_stock(ctx) ? FTTR_T3_RANGED : FTTR_T3_RANGED_LEGACY;
	return ctx->cfg.t3_ranged ? ctx->cfg.t3_ranged :
	       zx201_urx_native_stock(ctx) ? FTTR_T3_RANGED : FTTR_T3_NATIVE;
}

uint8_t zx201_t3_ranged(const struct fttr_ctx *ctx)
{
	const uint8_t t3 = zx201_t3_ranged_want(ctx);

	/* hw DBA leaves FTTR_DBA_BURST_GAP (0x80) bytes between bursts */
	return ctx->dba_hw && t3 > FTTR_T3_RANGED_MAX_HW ? (uint8_t)FTTR_T3_RANGED_MAX_HW : t3;
}

static void zx201_send_burst_length(struct fttr_ctx *ctx, uint8_t onu_id,
				    uint8_t rate, uint8_t t3)
{
	const uint8_t pl[10] = {
		rate == FTTR_RATE_SYM ? FTTR_SYM_T3_PRERANGED : zx201_t3_preranged(ctx), t3
	};

	zx201_send_ploamd_repeat(ctx, onu_id, 0x14U, pl, 3);
}

/* Upstream_Overhead and Extended_Burst_Length for symmetric slaves, as stock */
static void zx201_send_sym_overhead(struct fttr_ctx *ctx)
{
	uint8_t uo[10];

	zx201_upstream_overhead(ctx, uo);
	zx201_send_ploamd_repeat(ctx, FTTR_SYM_DISC_ID, 0x01U, uo, 3);
	zx201_send_burst_length(ctx, FTTR_SYM_DISC_ID, FTTR_RATE_SYM, FTTR_SYM_T3_RANGED);
}

/*
 * Upstream errors of all ONUs over a sample: BIP errors plus lost bursts. Every
 * ONU fills its share of each frame, idle or not, so this covers the whole burst.
 */
static uint32_t zx201_upstream_errors(struct fttr_ctx *ctx, uint32_t ms)
{
	uint32_t frm[2] = { 0 }, sop[2] = { 0 }, bip[2] = { 0 };
	uint32_t n = (uint32_t)zx201_online_count(ctx);
	uint32_t want, got, lost;

	/* The frame counter is read inside the span of the others, so a delay
	 * between two reads cannot look like a lost burst. Renew the kernel
	 * laser lease around the sample sleep so long tuning never starves it.
	 */
	zx201_laser_lease_feed(ctx);
	(void)zx201_reg_read(ctx, ZX201_REG_URX_BIP_ERR, &bip[0]);
	(void)zx201_reg_read(ctx, ZX201_REG_UGTC_BURST_CNT, &sop[0]);
	(void)zx201_reg_read(ctx, ZX201_REG_DTX_SUPERCNT, &frm[0]);
	usleep(ms * 1000U);
	(void)zx201_reg_read(ctx, ZX201_REG_DTX_SUPERCNT, &frm[1]);
	(void)zx201_reg_read(ctx, ZX201_REG_UGTC_BURST_CNT, &sop[1]);
	(void)zx201_reg_read(ctx, ZX201_REG_URX_BIP_ERR, &bip[1]);
	zx201_laser_lease_feed(ctx);

	want = (frm[1] - frm[0]) * n;
	got = ((sop[1] >> 16) - (sop[0] >> 16)) & 0xffffU;
	/* hw DBA grants by demand; only the OMCC grant of every map is sure */
	if (ctx->dba_hw)
		want /= FTTR_DBA_FRAMES_PER_MAP;
	lost = (want > got + 2U * n) ? want - got : 0U;
	return lost * FTTR_LOST_BURST_WEIGHT + ((bip[1] - bip[0]) & 0xffffffU);
}

/*
 * The defaults do not suit every ONU clock phase. Where they give errors, find a
 * preamble length and burst position that does not.
 */
static bool zx201_tune_onu(struct fttr_ctx *ctx, struct fttr_onu *o)
{
	static const struct {
		uint8_t t3, adj;
	} set[] = {
		{ FTTR_T3_RANGED, 0U }, { FTTR_T3_RANGED, FTTR_EQD_ADJ_2X },
		{ 0x20U, 1U }, { 0x40U, 1U }, { 0x38U, 1U }, { 0x40U, 0U },
		{ 0x60U, 2U }, { 0x50U, 1U }, { 0x18U, 1U }, { 0x70U, 2U },
	};
	uint32_t before, best;
	uint8_t t3, adj;

	if (!ctx->urx_2x)
		return true;
	if (ctx->lease_lost)
		return false;
	before = zx201_upstream_errors(ctx, FTTR_TUNE_VERIFY_MS);
	if (ctx->lease_lost)
		return false;
	if (before <= FTTR_TUNE_MAX_ERRORS)
		return true;
	/* set[] moves the 2x sample phase; a 2.488G burst is not decimated. The
	 * error count covers every ONU, so with such a slave online it says
	 * nothing about a 1.244G one either. Not swept, and no relock.
	 */
	if (zx201_sym_online(ctx)) {
		fprintf(stderr, "zte-fttrd: onu=%u SN=%s %u upstream errors with a 2.488G slave online, not tuned\n",
			o->onu_id, o->sn, before);
		return true;
	}

	ctx->drift_disturbed = true;
	best = before;
	t3 = o->t3_ranged;
	adj = o->eqd_adj;
	/* The first two are for the stock setup */
	for (size_t i = zx201_urx_stock(ctx) ? 0 : 2;
	     i < sizeof(set) / sizeof(set[0]) && best; i++) {
		uint32_t err;

		if (ctx->lease_lost)
			return false;
		if (o->t3_ranged == set[i].t3 && o->eqd_adj == set[i].adj)
			continue;
		o->t3_ranged = set[i].t3;
		o->eqd_adj = set[i].adj;
		zx201_send_burst_length(ctx, o->onu_id, o->rate, o->t3_ranged);
		zx201_send_ranging_time(ctx, o);
		usleep(5000);
		err = zx201_upstream_errors(ctx, FTTR_TUNE_SAMPLE_MS);
		if (!err && !ctx->lease_lost)
			err = zx201_upstream_errors(ctx, FTTR_TUNE_VERIFY_MS);
		if (ctx->lease_lost)
			return false;
		if (err < best) {
			best = err;
			t3 = o->t3_ranged;
			adj = o->eqd_adj;
		}
	}
	o->t3_ranged = t3;
	o->eqd_adj = adj;
	zx201_send_burst_length(ctx, o->onu_id, o->rate, t3);
	zx201_send_ranging_time(ctx, o);
	fprintf(stderr, "zte-fttrd: onu=%u SN=%s receiver tuned, errors %u -> %u (preamble %u, EqD +%u)\n",
		o->onu_id, o->sn, before, best, t3, adj);
	return best <= FTTR_TUNE_MAX_ERRORS;
}

static void zx201_onu_offline(struct fttr_ctx *ctx, struct fttr_onu *o);

/*
 * A fresh start of the laser: forget the relock and retune history of the old
 * link, so its backoff cannot hold up the first recovery. Called where the
 * laser comes on from dark other than through a relock (ubus, reload, lease
 * recovery, UX3326S reload). The first O5 after it opens the bring-up window.
 */
void zx201_olt_relock_reset(struct fttr_ctx *ctx)
{
	ctx->relocks = 0;
	ctx->relock_mono = 0;
	ctx->relock_wait = 0;
	ctx->bringup_mono = 0;
	ctx->tune_mono = 0;
	ctx->tune_wait = 0;
	ctx->native_relocks = 0;
}

static bool zx201_relock_bringup(const struct fttr_ctx *ctx, int64_t mono_now)
{
	return ctx->bringup_mono > 0 &&
	       mono_now - ctx->bringup_mono < FTTR_RELOCK_BRINGUP_SEC;
}

/*
 * Another slave carries traffic (service open, ONU_STATE_OMCI_SYNCED): the
 * laser has to stay on. Lets multi-slave bring-up relock when multiple
 * slaves enter dirty O5 failing OMCI, while never cutting off a healthy slave.
 */
static bool zx201_other_onu_in_service(const struct fttr_ctx *ctx, const struct fttr_onu *o)
{
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		const struct fttr_onu *n = &ctx->onus[i];

		if (n != o && fttr_onu_service_open(ctx, n) && n->state == ONU_STATE_OMCI_SYNCED)
			return true;
	}
	return false;
}

/* Drop every slave and switch the laser off; the relight timer lights it again */
static void zx201_laser_restart(struct fttr_ctx *ctx)
{
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &ctx->onus[i];

		if (o->present && (o->online || o->state == ONU_STATE_O4_RANGING))
			zx201_onu_offline(ctx, o);
	}
	(void)zx201_olt_set_laser(ctx, false);
	ctx->relight_pending = true;
	fttr_schedule_relight(ctx, (int)FTTR_RELOCK_MS);
}

/*
 * No setting is clean. Losing the downstream makes the ONU lock again, most
 * likely with a better phase. Allowed whenever no OTHER ONU is already healthy
 * (ONU_STATE_OMCI_SYNCED), and never with a 2.488G slave online: this is about
 * the 2x sample phase of 1.244G bursts.
 * Uses non-blocking uloop timer (fttr_schedule_relight) instead of usleep().
 */
static bool zx201_relock(struct fttr_ctx *ctx, struct fttr_onu *o,
			 int64_t mono_now, bool check_backoff)
{
	int64_t wait;
	bool bringup = zx201_relock_bringup(ctx, mono_now);
	uint8_t max_relocks = bringup ? FTTR_MAX_RELOCKS_BRINGUP : FTTR_MAX_RELOCKS;
	int online = zx201_online_count(ctx);

	/* For the 2x sample phase of 1.244G bursts only */
	if (online <= 0 || zx201_other_onu_in_service(ctx, o) ||
	    (o->state == ONU_STATE_OMCI_SYNCED && online > 1) ||
	    zx201_sym_online(ctx) || ctx->relocks >= max_relocks || ctx->relight_pending)
		return false;
	/* In service, and alone only while another slave ranges again */
	if (o->state == ONU_STATE_OMCI_SYNCED && ctx->rereg_mono > 0 &&
	    mono_now - ctx->rereg_mono < FTTR_REREG_HOLD_SEC)
		return false;
	if (check_backoff && !bringup && ctx->relock_mono > 0 &&
	    mono_now - ctx->relock_mono < ctx->relock_wait)
		return false;
	ctx->relocks++;
	ctx->relock_mono = mono_now;
	wait = ctx->relock_wait > 0 ? ctx->relock_wait * 2 : FTTR_RELOCK_MIN_SEC;
	if (wait < FTTR_RELOCK_MIN_SEC)
		wait = FTTR_RELOCK_MIN_SEC;
	if (wait > FTTR_RELOCK_MAX_SEC)
		wait = FTTR_RELOCK_MAX_SEC;
	ctx->relock_wait = wait;
	/* A bring-up relock carries the window on from now: the slave comes
	 * back as a rejoin, which does not open it again, and the next relock
	 * of the same bring-up chain must not wait out the backoff either.
	 * FTTR_MAX_RELOCKS_BRINGUP still bounds the chain.
	 */
	if (bringup)
		ctx->bringup_mono = mono_now;
	ctx->drift_disturbed = true;
	fprintf(stderr, "zte-fttrd: onu=%u SN=%s no clean receiver setting, restarting laser (%u/%u, next backoff %llds%s)\n",
		o->onu_id, o->sn, ctx->relocks, max_relocks, (long long)wait,
		bringup ? ", waived during bring-up" : "");
	/* Drop all non-synced online and ranging ONUs cleanly before laser off
	 * so a second dirty ONU cannot immediately double-charge ctx->relocks.
	 */
	zx201_laser_restart(ctx);
	return true;
}

/*
 * URX onu_info word 0x0c, [31:16]=burst_detect [15:0]=burst_lost. Type 4 in
 * g_ponmac_gpon_gurx_indir_urx_onu_info_burst_reg, the class of the drift
 * counters, which clear on read. Every reader goes through here and leaves
 * what it read for the poll, so none takes counts from another. Only with a
 * proven indirect read path: a read that did not run returns stale data0.
 */
static int zx201_onu_burst_read(struct fttr_ctx *ctx, struct fttr_onu *o, uint32_t *raw)
{
	uint32_t base = (uint32_t)o->onu_id * ZX201_URX_ONU_INFO_WORDS;
	uint32_t v = 0;

	if (!ctx->urx_ind_ok ||
	    zx201_urx_read(ctx, ZX201_URX_MEM_ONU_INFO, base + ZX201_URX_INFO_BURST, &v) < 0)
		return -EIO;
	o->burst_det_pend += v >> 16;
	o->burst_lost_pend += v & 0xffffU;
	o->stats_burst_det += v >> 16;
	o->stats_burst_lost += v & 0xffffU;
	o->win_det += v >> 16;
	o->win_lost += v & 0xffffU;
	if (raw)
		*raw = v;
	return 0;
}

/* As above for the BIP errors */
static int zx201_onu_bip_read(struct fttr_ctx *ctx, struct fttr_onu *o, uint32_t *raw)
{
	uint32_t base = (uint32_t)o->onu_id * ZX201_URX_ONU_INFO_WORDS;
	uint32_t v = 0;

	if (zx201_urx_read(ctx, ZX201_URX_MEM_ONU_INFO, base + ZX201_URX_INFO_BIP, &v) < 0)
		return -EIO;
	o->stats_bip += v;
	o->win_bip += v;
	if (raw)
		*raw = v;
	return 0;
}

int zx201_olt_onu_stats(struct fttr_ctx *ctx, unsigned int id,
			struct zx201_onu_stats *stats)
{
	struct zx201_onu_stats s = {};
	uint32_t hdr = 0, base;
	struct fttr_onu *o;
	const struct {
		uint32_t word;
		uint32_t *val;
	} rx[] = {
		{ ZX201_URX_INFO_PLOAM_VLD, &s.up_ploam_valid },
		{ ZX201_URX_INFO_PLOAM_ERR, &s.up_ploam_errors },
		{ ZX201_URX_INFO_PLOAM_FULL, &s.up_ploam_fifo_full },
		{ ZX201_URX_INFO_FEC_ERR_BLK, &s.up_fec_error_blocks },
		{ ZX201_URX_INFO_FEC_ERR_BIT, &s.up_fec_error_bits },
		{ ZX201_URX_INFO_FEC_COR_BLK, &s.up_fec_corrected_blocks },
		{ ZX201_URX_INFO_FEC_BLK, &s.up_fec_code_blocks },
		{ ZX201_URX_INFO_GEM_HDR, &hdr },
		{ ZX201_URX_INFO_GEM_BYTES, &s.up_gem_bytes },
	};

	if (id >= FTTR_MAX_ONUS)
		return -EINVAL;
	if (!ctx->cfg.enabled || !ctx->hw_ready || !ctx->laser_on)
		return -ENETDOWN;
	if (!ctx->urx_ind_ok)
		return -EOPNOTSUPP;
	o = &ctx->onus[id];
	if (!o->present || !o->online)
		return -ENOENT;

	base = (uint32_t)o->onu_id * ZX201_URX_ONU_INFO_WORDS;
	for (size_t i = 0; i < sizeof(rx) / sizeof(rx[0]); i++) {
		if (zx201_urx_read(ctx, ZX201_URX_MEM_ONU_INFO, base + rx[i].word, rx[i].val) < 0)
			return -EIO;
	}
	s.up_gem_ocg = hdr & 0xffffU;
	s.up_gem_ogsl = hdr >> 16;

	base = (uint32_t)o->onu_id * 2U;
	if (zx201_ind_read1(ctx, ZX201_REG_DTX_IND_CMD, ZX201_REG_DTX_IND_STA,
			    ZX201_REG_DTX_IND_DATA0, ZX201_DTX_MEM_ONU, base,
			    &s.down_gem_frames) < 0 ||
	    zx201_ind_read1(ctx, ZX201_REG_DTX_IND_CMD, ZX201_REG_DTX_IND_STA,
			    ZX201_REG_DTX_IND_DATA0, ZX201_DTX_MEM_ONU, base + 1U,
			    &s.down_payload_bytes) < 0)
		return -EIO;

	/* The poll reads these too: return what it has seen since the last call */
	if (zx201_onu_burst_read(ctx, o, NULL) < 0 || zx201_onu_bip_read(ctx, o, NULL) < 0)
		return -EIO;
	s.up_burst_detected = o->stats_burst_det;
	s.up_burst_lost = o->stats_burst_lost;
	s.up_bip_errors = o->stats_bip;
	o->stats_burst_det = 0;
	o->stats_burst_lost = 0;
	o->stats_bip = 0;

	*stats = s;
	return 0;
}

/* Registered: count from here on, drop what ranging left */
static void zx201_onu_burst_reset(struct fttr_ctx *ctx, struct fttr_onu *o)
{
	if (ctx->urx_ind_ok) {
		(void)zx201_onu_burst_read(ctx, o, NULL);
		(void)zx201_onu_bip_read(ctx, o, NULL);
	}
	o->burst_valid = false;
	o->burst_warned = false;
	o->burst_kept = false;
	o->burst_det_pend = 0;
	o->burst_lost_pend = 0;
	o->burst_det_delta = 0;
	o->burst_lost_delta = 0;
	o->burst_det_o5 = 0;
	o->stats_burst_det = 0;
	o->stats_burst_lost = 0;
	o->stats_bip = 0;
	o->win_open = false;
	o->win_bad = 0;
}

/* Monitor mode: everything raw, for the live tests */
static void zx201_drift_dump(struct fttr_ctx *ctx, struct fttr_onu *o,
			     uint32_t pos, uint32_t neg)
{
	uint32_t base = (uint32_t)o->onu_id * ZX201_URX_ONU_INFO_WORDS;
	uint32_t dow = 0, burst = 0, bip = 0, alm = 0;

	(void)zx201_urx_read(ctx, ZX201_URX_MEM_ONU_INFO, base + ZX201_URX_INFO_DRIFT_DOW, &dow);
	(void)zx201_onu_burst_read(ctx, o, &burst);
	(void)zx201_onu_bip_read(ctx, o, &bip);
	(void)zx201_urx_read(ctx, ZX201_URX_MEM_ONU_ALARM, o->onu_id, &alm);
	fprintf(stderr, "zte-fttrd: drift onu=%u t=%lld pos=0x%08x neg=0x%08x dow=0x%08x burst=0x%08x bip=%u alm=0x%02x eqd=%u\n",
		o->onu_id, (long long)fttr_mono_ms(), pos, neg, dow, burst, bip,
		alm & 0xffU, o->eqd_bits + o->eqd_adj);
}

/*
 * Stock Sub_Update_Upstream_ONU_Del_Drift_Counter (@0x4462e0) and
 * Sub_ModifyEqd (@0x445e7c): the average drift per drifted burst against
 * L = limit / 2, one step of L bits, and only while the receiver flags DOWi.
 * The counters clear on read, so every read closes a window.
 */
static void zx201_drift_onu(struct fttr_ctx *ctx, struct fttr_onu *o,
			    int64_t now_ms, bool disturbed)
{
	const uint8_t mode = fttr_drift_mode(ctx);
	const uint32_t lim = ctx->cfg.drift_limit >> 1;
	const uint32_t base = (uint32_t)o->onu_id * ZX201_URX_ONU_INFO_WORDS;
	uint32_t pos = 0, neg = 0, alm = 0, tot, avg_p, avg_n, old;
	uint32_t sig = o->eqd_bits + o->eqd_adj;
	bool fresh;
	int step;

	if (zx201_urx_read(ctx, ZX201_URX_MEM_ONU_INFO, base + ZX201_URX_INFO_DRIFT_POS, &pos) < 0 ||
	    zx201_urx_read(ctx, ZX201_URX_MEM_ONU_INFO, base + ZX201_URX_INFO_DRIFT_NEG, &neg) < 0) {
		o->drift_read_ms = 0;	/* stock: "Error while reading driftpos/driftneg" */
		return;
	}
	if (mode == FTTR_DRIFT_MONITOR)
		zx201_drift_dump(ctx, o, pos, neg);

	/* Ours: a window that spans a ranging, a retune, a quiet window with the
	 * other reset lead, or a long stall measured more than one setting.
	 */
	fresh = disturbed || !o->drift_read_ms || o->drift_sig != sig ||
		now_ms - o->drift_read_ms > FTTR_DRIFT_STALE_MS;
	o->drift_read_ms = now_ms;
	o->drift_sig = sig;
	if (fresh)
		return;

	tot = (pos >> 16) + (neg >> 16);
	avg_p = tot ? (pos & 0xffffU) / tot : 0U;
	avg_n = tot ? (neg & 0xffffU) / tot : 0U;
	o->drift_avg_pos = (uint16_t)avg_p;
	o->drift_avg_neg = (uint16_t)avg_n;
	/* 2.488G: only measured. Whether these counters and the DOWi threshold
	 * mean the same bits at that rate is not known, the EqD stays as ranged.
	 */
	if (mode != FTTR_DRIFT_ON || o->rate != FTTR_RATE_GPON || (!avg_p && !avg_n))
		return;

	if (avg_p >= lim && avg_n <= lim) {
		step = -(int)lim;	/* POSITIVE_DRIFT: EqD - L */
	} else if (avg_p <= lim && avg_n >= lim) {
		step = (int)lim;	/* NEGTIVE_DRIFT: EqD + L */
	} else {
		if ((avg_p > lim || avg_n > lim) && !(o->drift_both++ & 0x3fU))
			fprintf(stderr, "zte-fttrd: onu=%u SN=%s drift out of limits both ways (pos %u neg %u, limit %u)\n",
				o->onu_id, o->sn, avg_p, avg_n, lim);
		return;
	}

	/* Sub_ModifyEqd: without DOWi the result is dropped */
	if (zx201_urx_read(ctx, ZX201_URX_MEM_ONU_ALARM, o->onu_id, &alm) < 0)
		return;
	o->drift_dowi = (alm & ZX201_URX_ALARM_DOWI) != 0;
	if (!o->drift_dowi) {
		o->drift_no_dowi++;
		return;
	}
	if (o->drift_net + step > FTTR_DRIFT_MAX_NET ||
	    o->drift_net + step < -FTTR_DRIFT_MAX_NET ||
	    (step < 0 && o->eqd_bits < lim)) {
		if (!o->drift_capped)
			fprintf(stderr, "zte-fttrd: onu=%u SN=%s drift control at its limit (%+d bits), leaving it to the BIP watch\n",
				o->onu_id, o->sn, o->drift_net);
		o->drift_capped = true;
		return;
	}

	old = sig;
	o->eqd_bits = (uint32_t)((int64_t)o->eqd_bits + step);	/* eqd_adj stays */
	o->drift_net += step;
	o->drift_steps++;
	o->drift_sig = o->eqd_bits + o->eqd_adj;
	zx201_send_ranging_time(ctx, o);	/* msg 0x04, path 0, EqD BE */
	ctx->drift_step_mono = fttr_mono_sec();
	if (o->drift_steps <= 32U || !(o->drift_steps & 0x1fU))
		fprintf(stderr, "zte-fttrd: onu=%u SN=%s %s drift (pos %u neg %u bits/burst over %u, limit %u): EqD %u -> %u (net %+d, step %u)\n",
			o->onu_id, o->sn, step < 0 ? "positive" : "negative",
			avg_p, avg_n, tot, lim, old, o->drift_sig, o->drift_net,
			o->drift_steps);
}

void zx201_olt_drift_tick(struct fttr_ctx *ctx)
{
	int64_t now_ms = fttr_mono_ms();
	bool disturbed = ctx->drift_disturbed;

	ctx->drift_disturbed = false;
	if (!ctx->hw_ready || !ctx->laser_on || !ctx->urx_ind_ok ||
	    fttr_drift_mode(ctx) == FTTR_DRIFT_OFF)
		return;
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &ctx->onus[i];

		/* stock: every active ONU (ranged, before and after OMCI) */
		if (!o->present || !o->online || o->blocked) {
			o->drift_read_ms = 0;
			continue;
		}
		zx201_drift_onu(ctx, o, now_ms, disturbed);
	}
}

/* Test only: move one ONU's burst by a known amount. Holds the BIP watch
 * back like a drift step does, so a short nudge does not end in a relock.
 */
int zx201_olt_eqd_nudge(struct fttr_ctx *ctx, int onu_id, int bits)
{
	struct fttr_onu *o;

	if (onu_id < 0 || onu_id >= FTTR_MAX_ONUS || bits < -32 || bits > 32)
		return -EINVAL;
	o = &ctx->onus[onu_id];
	if (!o->online || (bits < 0 && o->eqd_bits < (uint32_t)-bits))
		return -ENODEV;
	o->eqd_bits = (uint32_t)((int64_t)o->eqd_bits + bits);
	zx201_send_ranging_time(ctx, o);
	ctx->drift_step_mono = fttr_mono_sec();
	ctx->drift_hold_ticks = 0;
	o->win_open = false;
	o->win_bad = 0;
	fprintf(stderr, "zte-fttrd: onu=%u SN=%s EqD nudged %+d to %u (test)\n",
		o->onu_id, o->sn, bits, o->eqd_bits + o->eqd_adj);
	return 0;
}

void zx201_olt_relight_complete(struct fttr_ctx *ctx)
{
	if (!ctx->relight_pending)
		return;
	ctx->relight_pending = false;
	/* A new lock: garbled rounds from before it do not count */
	ctx->garbled_streak = 0;
	if (!ctx->hw_ready || !ctx->cfg.enabled || !ctx->bosa.calibrated)
		return;
	(void)zx201_olt_set_laser(ctx, true);
}

/*
 * The kernel switched the laser off behind our back: the lease ran out while
 * this process was stopped or stuck, or another program switched the laser on
 * and exited. The ONUs have lost the downstream, so drop them and switch the
 * laser on again the way zx201_relock() does. zx201_olt_drop_onus() is the
 * drop part alone, also used when a UX3326S I2C fault takes the laser off.
 */
void zx201_olt_drop_onus(struct fttr_ctx *ctx)
{
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		if (ctx->onus[i].online)
			zx201_onu_offline(ctx, &ctx->onus[i]);
	}
}

void zx201_olt_laser_lease_lost(struct fttr_ctx *ctx)
{
	bool relight = ctx->laser_on;

	zx201_olt_drop_onus(ctx);
	(void)zx201_olt_set_laser(ctx, false);
	if (!relight || !ctx->hw_ready || !ctx->cfg.enabled || !ctx->bosa.calibrated)
		return;
	fprintf(stderr, "zte-fttrd: switching the 1490nm laser on again\n");
	/* Every slave registers again: a fresh start, not a relock */
	zx201_olt_relock_reset(ctx);
	ctx->relight_pending = true;
	fttr_schedule_relight(ctx, (int)FTTR_RELOCK_MS);
}

/*
 * Continuous 100%-duty-cycle BIP counter delta monitor with burst-loss guard
 * and exponential relock backoff.
 */
static void zx201_watch_upstream(struct fttr_ctx *ctx, int64_t mono_now,
				 bool *mask_changed)
{
	uint32_t online = (uint32_t)zx201_online_count(ctx);
	uint32_t bip = 0, sop = 0, frm = 0, delta;
	uint32_t frm_delta, want, got;
	struct fttr_onu *relock_onu = NULL;
	int64_t clean_need;
	bool any_healthy = false;
	bool ok = true;

	if (!ctx->urx_2x || !online || ctx->relight_pending) {
		ctx->bip_watch_valid = false;
		ctx->bip_watch_online = 0;
		ctx->us_bad_ticks = 0;
		return;
	}
	if (zx201_reg_read(ctx, ZX201_REG_URX_BIP_ERR, &bip) != 0 ||
	    zx201_reg_read(ctx, ZX201_REG_UGTC_BURST_CNT, &sop) != 0 ||
	    zx201_reg_read(ctx, ZX201_REG_DTX_SUPERCNT, &frm) != 0)
		return;

	if (!ctx->bip_watch_valid || ctx->bip_watch_online != online) {
		ctx->bip_watch_prev = bip;
		ctx->bip_watch_prev_sop = sop;
		ctx->bip_watch_prev_frm = frm;
		ctx->bip_watch_online = online;
		ctx->bip_watch_valid = true;
		ctx->bip_watch_last_delta = 0;
		ctx->bip_clean_since_mono = mono_now;
		ctx->us_bad_ticks = 0;
		ctx->drift_hold_ticks = 0;
		return;
	}

	delta = (bip - ctx->bip_watch_prev) & 0xffffffU;
	frm_delta = frm - ctx->bip_watch_prev_frm;
	want = frm_delta * online;
	if (ctx->dba_hw)
		want /= FTTR_DBA_FRAMES_PER_MAP;
	got = ((sop >> 16) - (ctx->bip_watch_prev_sop >> 16)) & 0xffffU;
	ctx->bip_watch_prev = bip;
	ctx->bip_watch_prev_sop = sop;
	ctx->bip_watch_prev_frm = frm;
	ctx->bip_watch_last_delta = delta;
	ctx->bip_watch_total += delta;

	/* Hardly a burst from the ONU(s): gone/unplugged, not marginal clock
	 * phase. hw DBA: against the one OMCC grant per map it always gives.
	 */
	if (frm_delta < 0x10000U && want > 0U && want < 0xe000U &&
	    got <= want / 8U) {
		ctx->us_bad_ticks = 0;
		return;
	}

	if (delta == 0U) {
		ctx->us_bad_ticks = 0;
		ctx->drift_hold_ticks = 0;
		clean_need = ctx->relock_wait > FTTR_RELOCK_CLEAN_SEC ?
			     ctx->relock_wait : FTTR_RELOCK_CLEAN_SEC;
		if (ctx->relocks > 0 && ctx->bip_clean_since_mono > 0 &&
		    (mono_now - ctx->bip_clean_since_mono) >= clean_need) {
			ctx->relocks = 0;
			ctx->relock_wait = FTTR_RELOCK_MIN_SEC;
		}
		return;
	}

	ctx->bip_clean_since_mono = mono_now;

	/* Drift control moved an EqD a moment ago: these errors are most likely
	 * the drift it is still following. Hold back retune and relock for a
	 * few ticks; after that they run as before.
	 */
	if (ctx->drift_step_mono > 0 &&
	    mono_now - ctx->drift_step_mono <= FTTR_DRIFT_SETTLE_SEC &&
	    ctx->drift_hold_ticks < FTTR_DRIFT_HOLD_TICKS) {
		ctx->drift_hold_ticks++;
		ctx->us_bad_ticks = 0;
		fprintf(stderr, "zte-fttrd: BIP errors (%u) while drift control follows the EqD, retune held (%u/%u)\n",
			delta, ctx->drift_hold_ticks, FTTR_DRIFT_HOLD_TICKS);
		return;
	}

	if (++ctx->us_bad_ticks < FTTR_TUNE_BAD_TICKS &&
	    delta <= FTTR_BIP_BURST_THRESH)
		return;

	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &ctx->onus[i];

		if (!o->present || !o->online || o->blocked)
			continue;
		if (o->state == ONU_STATE_OMCI_SYNCED)
			any_healthy = true;
		else if (!relock_onu && o->rate == FTTR_RATE_GPON)
			relock_onu = o;
	}
	if (online == 1U && !relock_onu) {
		for (int i = 0; i < FTTR_MAX_ONUS; i++) {
			struct fttr_onu *o = &ctx->onus[i];

			if (o->present && o->online && !o->blocked &&
			    o->rate == FTTR_RATE_GPON) {
				relock_onu = o;
				break;
			}
		}
	}
	const bool can_relock = relock_onu && (online == 1U || !any_healthy) &&
				!zx201_sym_online(ctx);

	/* Recurring errors soon after a runtime retune indicate a bad sub-bit
	 * clock phase: relock (subject to exponential backoff) when no other
	 * ONU is already healthy (OMCI synced).
	 */
	if (can_relock && ctx->tune_mono > 0 &&
	    (mono_now - ctx->tune_mono) <= FTTR_RELOCK_CLEAN_SEC) {
		fprintf(stderr, "zte-fttrd: onu=%u SN=%s BIP errors recurred (%u) after retune, relocking\n",
			relock_onu->onu_id, relock_onu->sn, delta);
		if (zx201_relock(ctx, relock_onu, mono_now, true)) {
			*mask_changed = true;
			ctx->bip_watch_valid = false;
			ctx->us_bad_ticks = 0;
			ctx->tune_mono = mono_now;
			return;
		}
	}

	if (mono_now - ctx->tune_mono < ctx->tune_wait)
		return;

	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		if (ctx->onus[i].online)
			ok = zx201_tune_onu(ctx, &ctx->onus[i]) && ok;
	}
	ctx->bip_watch_valid = false;
	ctx->us_bad_ticks = 0;
	ctx->tune_mono = mono_now;
	if (!ok && can_relock &&
	    zx201_relock(ctx, relock_onu, mono_now, true)) {
		*mask_changed = true;
		return;
	}
	ctx->tune_wait = ok ? FTTR_TUNE_MIN_SEC : ctx->tune_wait * 2;
	if (ctx->tune_wait < FTTR_TUNE_MIN_SEC)
		ctx->tune_wait = FTTR_TUNE_MIN_SEC;
	if (ctx->tune_wait > FTTR_TUNE_MAX_SEC)
		ctx->tune_wait = FTTR_TUNE_MAX_SEC;
}

bool zx201_native_relock_active(const struct fttr_ctx *ctx)
{
	return ctx->cfg.native_relock && !ctx->urx_2x && !ctx->dba_hw && ctx->urx_ind_ok;
}

/*
 * Test option native_relock: the watch of the 1.244G native receiver, by the
 * counters of each slave. A slave whose bursts are all gone is left to
 * zx201_onu_burst_tick() and the LOS scan. The restart interrupts every slave.
 */
static void zx201_watch_native(struct fttr_ctx *ctx, int64_t mono_now, bool *mask_changed)
{
	const struct fttr_onu *bad = NULL;

	if (!zx201_native_relock_active(ctx)) {
		for (int i = 0; i < FTTR_MAX_ONUS; i++)
			ctx->onus[i].win_open = false;
		return;
	}
	if (ctx->relight_pending)
		return;
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &ctx->onus[i];
		bool judge;

		if (!o->present || !o->online || o->blocked || !o->burst_valid ||
		    (o->win_open && mono_now - o->win_mono < FTTR_NATIVE_WIN_SEC))
			continue;
		/* Both counters at one moment, so they cover the same bursts */
		judge = zx201_onu_burst_read(ctx, o, NULL) == 0 &&
			zx201_onu_bip_read(ctx, o, NULL) == 0 && o->win_open;
		const uint64_t all = (uint64_t)o->win_det + o->win_lost;

		if (judge && o->win_det && all >= FTTR_NATIVE_WIN_MIN &&
		    ((uint64_t)o->win_bip * FTTR_NATIVE_BAD_BYTES >=
		     (uint64_t)o->win_det * o->grant_bytes ||
		     (uint64_t)o->win_lost * FTTR_NATIVE_LOST_DIV >= all)) {
			ctx->native_bad_mono = mono_now;
			if (o->win_bad < FTTR_NATIVE_BAD_WINS)
				o->win_bad++;
			if (o->win_bad == FTTR_NATIVE_BAD_WINS && !bad) {
				bad = o;
				if (ctx->native_relocks <= FTTR_NATIVE_RELOCKS)
					fprintf(stderr, "zte-fttrd: native_relock: onu=%u SN=%s %u BIP errors, %u bursts lost, %u received of %u bytes in %llds, %s\n",
						o->onu_id, o->sn, o->win_bip, o->win_lost, o->win_det,
						o->grant_bytes, (long long)(mono_now - o->win_mono),
						ctx->native_relocks < FTTR_NATIVE_RELOCKS ?
						"restarting laser" : "limit reached, left as it is");
			}
		} else if (judge) {
			o->win_bad = 0;
		}
		o->win_open = true;
		o->win_mono = mono_now;
		o->win_det = 0;
		o->win_lost = 0;
		o->win_bip = 0;
	}
	if (!bad) {
		if (ctx->native_relocks &&
		    mono_now - ctx->native_bad_mono >= FTTR_NATIVE_CLEAN_SEC)
			ctx->native_relocks = 0;
		return;
	}
	if (ctx->native_relocks <= FTTR_NATIVE_RELOCKS)
		ctx->native_relocks++;
	if (ctx->native_relocks > FTTR_NATIVE_RELOCKS)
		return;
	ctx->native_relock_total++;
	ctx->drift_disturbed = true;
	zx201_laser_restart(ctx);
	*mask_changed = true;
}

/*
 * Factory GetEqdValue(): EqD = Teqd + expected - actual arrival. The frame
 * numbers are modulo 16. Without Teqd the result wraps to almost 16 frames;
 * the ONU then answers nowhere near the slot the receiver listens to.
 */
static uint32_t zx201_calc_eqd(uint32_t info3, uint32_t info4, uint8_t rate)
{
	uint32_t exp_frm = info3 & 0x0fU;
	uint32_t act_frm = (info3 >> 4) & 0x0fU;
	uint32_t bit_shift = (info3 >> 13) & 0x07U;
	uint32_t exp_start = (info4 >> 16) & 0xffffU;
	uint32_t act_start = info4 & 0xffffU;

	/* 2.488G: both starts count half units, the EqD stays in 1.244G bits
	 * (stock get_gurx_ploamu_info @0x2c6e5c)
	 */
	if (rate == FTTR_RATE_SYM) {
		exp_start >>= 1;
		act_start >>= 1;
	}

	if (act_frm < exp_frm)
		act_frm += 16U;
	exp_frm += FTTR_TEQD_FRAMES;

	int64_t eqd = ((int64_t)exp_frm - act_frm) * FTTR_FRAME_BITS +
		      ((int64_t)exp_start - act_start) * 8 - bit_shift;

	return (eqd > 0) ? (uint32_t)eqd : 0U;
}

/* Returns: 1 = valid CRC-OK PLOAMu, 0 = FIFO empty, -1 = popped CRC-error entry */
static int zx201_pop_ploamu(struct fttr_ctx *ctx, uint8_t *onu_id,
			    uint8_t *msg_id, uint8_t data[10],
			    uint32_t *info3, uint32_t *info4)
{
	uint32_t sta = 0, d0 = 0, d1 = 0, d2 = 0, i3 = 0, i4 = 0;

	if (zx201_reg_read(ctx, ZX201_REG_UPPPFDTS, &sta) < 0 || !(sta & 1U))
		return 0;

	(void)zx201_reg_read(ctx, ZX201_REG_UPPPFDT0, &d0);
	(void)zx201_reg_read(ctx, ZX201_REG_UPPPFDT1, &d1);
	(void)zx201_reg_read(ctx, ZX201_REG_UPPPFDT2, &d2);
	(void)zx201_reg_read(ctx, ZX201_REG_UPPPFDT3, &i3);
	(void)zx201_reg_read(ctx, ZX201_REG_UPPPFDT4, &i4);
	/* Pop FIFO entry (set_gurx_ploamu_state: write 1 to 0x03022c) */
	(void)zx201_reg_write(ctx, ZX201_REG_UPPPFDTS, 1U);

	/* Skip if hardware CRC error bit (upppfdt3 BIT9) is set; info3/info4
	 * are still handed out for the debug log (never the data words)
	 */
	*info3 = i3;
	*info4 = i4;
	if (i3 & (1U << 9))
		return -1;

	*onu_id = (uint8_t)((d0 >> 24) & 0xffU);
	*msg_id = (uint8_t)((d0 >> 16) & 0xffU);
	data[0] = (uint8_t)((d0 >> 8) & 0xffU);
	data[1] = (uint8_t)(d0 & 0xffU);
	data[2] = (uint8_t)((d1 >> 24) & 0xffU);
	data[3] = (uint8_t)((d1 >> 16) & 0xffU);
	data[4] = (uint8_t)((d1 >> 8) & 0xffU);
	data[5] = (uint8_t)(d1 & 0xffU);
	data[6] = (uint8_t)((d2 >> 24) & 0xffU);
	data[7] = (uint8_t)((d2 >> 16) & 0xffU);
	data[8] = (uint8_t)((d2 >> 8) & 0xffU);
	data[9] = (uint8_t)(d2 & 0xffU);
	return 1;
}

/* debug: the receiver's view of a PLOAMu that failed its CRC */
static void zx201_log_garbled(uint32_t i3, uint32_t i4)
{
	fprintf(stderr, "zte-fttrd: PLOAMu garbled info3=0x%08x info4=0x%08x (onu=%u bit_shift=%u sn=%u rg=%u frm exp=%u act=%u, start exp=%u act=%u)\n",
		i3, i4, (i3 >> 16) & 0xffU, (i3 >> 13) & 0x7U, (i3 >> 10) & 1U,
		(i3 >> 8) & 1U, i3 & 0xfU, (i3 >> 4) & 0xfU, i4 >> 16, i4 & 0xffffU);
}

/*
 * Password PLOAMu (G.984.3 9.2.4.2) after uci request_password: the last
 * reply is kept as received (ubus status) and logged once per request, as
 * text (leading printable part) and as hex.
 */
static void zx201_password_reply(struct fttr_onu *o, const uint8_t data[10])
{
	char text[11], hex[21];

	if (o->pw_replies < UINT32_MAX)
		o->pw_replies++;
	memcpy(o->pw, data, sizeof(o->pw));
	o->pw_got = true;
	if (!o->pw_req_mono || o->pw_logged)
		return;
	fttr_printable_part(data, 10U, text);
	fttr_hex(data, 10U, hex);
	o->pw_logged = true;
	fprintf(stderr, "zte-fttrd: onu=%u SN=%s Password reply %llds after Request_Password: \"%s\" (hex %s)\n",
		o->onu_id, o->sn, (long long)(fttr_mono_sec() - o->pw_req_mono), text, hex);
}

/* *garbled: number of messages that arrived with a CRC error */
static bool zx201_drain_ploamu(struct fttr_ctx *ctx, bool *mask_changed,
			       unsigned int *garbled)
{
	uint8_t onu_id = 0, msg_id = 0, data[10];
	uint32_t info3 = 0, info4 = 0;
	unsigned int bad = 0;
	bool got_any = false;
	int64_t mono_now = fttr_mono_sec();

	/* A quiet window is answered many times over; drain the whole backlog */
	for (int n = 0; n < 256; n++) {
		int prc = zx201_pop_ploamu(ctx, &onu_id, &msg_id, data, &info3, &info4);
		if (prc == 0)
			break;
		if (prc < 0) {
			(*garbled)++;
			if (ctx->cfg.debug && bad++ < FTTR_DEBUG_GARBLED_MAX)
				zx201_log_garbled(info3, info4);
			continue;
		}
		got_any = true;

		bool is_sn = (info3 & (1U << 10)) != 0;
		bool is_rg = (info3 & (1U << 8)) != 0;

		if (msg_id == 0x01U && is_sn) {
			/* O2/O3: Serial_Number_ONU received during SN_Request Quiet Window */
			char sn_str[17];
			format_gpon_sn(data, sn_str);
			struct fttr_onu *o = alloc_or_find_onu(ctx, sn_str, data);
			if (!o || o->blocked || (!ctx->cfg.auto_auth && !o->whitelisted))
				continue;

			o->enable_sn_left = 0;
			o->last_seen_mono = mono_now;
			/* Repeated answers to the same SN_Request need one Assign_ONU-ID */
			if (o->state == ONU_STATE_O4_RANGING && o->assign_mono == mono_now)
				continue;

			/* Restarted before it was missed: its old grants would
			 * collide with the ranging window.
			 */
			if (o->online) {
				zx201_onu_offline(ctx, o);
				*mask_changed = true;
			}
			o->assign_mono = mono_now;
			o->state = ONU_STATE_O4_RANGING;
			/* The rate is the one of the window it answered. A start
			 * past the end of a 1.244G frame is on the half-unit
			 * grid of a 2.488G burst.
			 */
			o->rate = ctx->sym && (ctx->qwin_rate == FTTR_RATE_SYM ||
					       (info4 >> 16) >= FTTR_FRAME_BYTES) ?
				  FTTR_RATE_SYM : FTTR_RATE_GPON;
			if (o->rate == FTTR_RATE_SYM) {
				ctx->sym_sn++;
				zx201_send_sym_overhead(ctx);
				fprintf(stderr, "zte-fttrd: SN=%s answers at 2.488G (info3=0x%08x info4=0x%08x)\n",
					o->sn, info3, info4);
			}
			/* Send ITU-T G.984.3 Assign_ONU-ID (msg_id=0x03) 3x */
			uint8_t assign_pl[10];
			assign_pl[0] = o->onu_id;
			memcpy(&assign_pl[1], o->raw_sn, 8);
			assign_pl[9] = 0x00;
			zx201_send_ploamd_repeat(ctx, 0xffU, 0x03U, assign_pl, 3);
			/* Enable default Alloc-ID (= onu_id) in GURX T-CONT table */
			(void)zx201_set_tcont_entry(ctx, o->onu_id, o->onu_id, true);
			fprintf(stderr, "zte-fttrd: O3->O4 discovered SN=%s %s (info3=0x%08x info4=0x%08x) -> Assign_ONU-ID=%u\n",
				o->sn, o->rate == FTTR_RATE_SYM ? "2.488G" : "1.244G",
				info3, info4, o->onu_id);
		} else if (msg_id == 0x01U && is_rg && onu_id < FTTR_MAX_ONUS) {
			/* O4->O5: Ranging response received -> compute EqD & activate ONU */
			struct fttr_onu *o = &ctx->onus[onu_id];
			if (!o->present || o->blocked)
				continue;
			/* Later copies would restart OMCI provisioning every time */
			if (o->state != ONU_STATE_O4_RANGING) {
				o->last_seen_mono = mono_now;
				continue;
			}

			uint32_t eqd = zx201_calc_eqd(info3, info4, o->rate);
			o->eqd_bits = eqd;
			/* The zero point is known for 1.244G only */
			o->distance_m = (eqd < FTTR_EQD_AT_ZERO_M && o->rate == FTTR_RATE_GPON) ?
					((double)(FTTR_EQD_AT_ZERO_M - eqd) * 0.0804) : 0.0;
			o->last_seen_mono = mono_now;
			/* First slave of a fresh link-up, not a relocked one
			 * coming back: relocks in the next
			 * FTTR_RELOCK_BRINGUP_SEC skip the backoff. The
			 * FTTR_MAX_RELOCKS budget is renewed too, but only
			 * once the backoff of the last relock has run out:
			 * relock_wait is kept, so a slave that keeps dropping
			 * out by itself gets a new budget at most every
			 * 30, 60, ... 600 s, never a relock storm.
			 */
			if (!zx201_online_count(ctx) &&
			    (ctx->relock_mono <= 0 ||
			     mono_now - ctx->relock_mono > FTTR_RELOCK_REJOIN_SEC)) {
				ctx->bringup_mono = mono_now;
				if (ctx->relocks > 0 &&
				    mono_now - ctx->relock_mono >= ctx->relock_wait)
					ctx->relocks = 0;
			}
			if (!o->online)
				o->online_since_mono = mono_now;
			o->online = true;
			o->state = ONU_STATE_O5_OPERATION;

			/* 1. Extended_Burst_Length (0x14) and Ranging_Time (0x04) */
			o->eqd_adj = (ctx->urx_2x && o->rate == FTTR_RATE_GPON) ?
				     FTTR_EQD_ADJ_2X : 0U;
			o->t3_ranged = o->rate == FTTR_RATE_SYM ?
				       FTTR_SYM_T3_RANGED : zx201_t3_ranged(ctx);
			o->drift_net = 0;
			o->drift_steps = 0;
			o->drift_no_dowi = 0;
			o->drift_both = 0;
			o->drift_read_ms = 0;
			o->drift_capped = false;
			zx201_onu_burst_reset(ctx, o);
			o->burst_seen_mono = mono_now;
			/* Kept across registrations of the same SN: one that
			 * answered OMCI before gets FTTR_KEEPALIVE_OMCI_SEC from
			 * here, so a hung slave that ranges again after being
			 * dropped is not held by its bursts for good
			 */
			if (o->omci_rx_mono > 0)
				o->omci_rx_mono = mono_now;
			o->pw_req_mono = 0;
			o->pw_logged = false;
			zx201_send_burst_length(ctx, o->onu_id, o->rate, o->t3_ranged);
			zx201_send_ranging_time(ctx, o);

			/* LOID authentication: a fresh start for every ranging.
			 * In legacy mode the ONU is open and steps 3 and 4 run
			 * here as they always did; otherwise it gets the OMCC
			 * only, and zx201_olt_open_service() adds the rest once
			 * it has passed.
			 */
			fttr_onu_auth_reset(ctx, o);
			omci_olt_onu_forget(o);
			bool svc = fttr_onu_service_open(ctx, o);

			/* 2. Configure_Port-ID (msg_id=0x0e): activate OMCC GEM = onu_id */
			uint8_t cp_pl[10] = { 0 };
			cp_pl[0] = 0x01; /* activate */
			cp_pl[1] = (uint8_t)((o->omci_gem >> 4) & 0xffU);
			cp_pl[2] = (uint8_t)((o->omci_gem & 0x0fU) << 4);
			zx201_send_ploamd_repeat(ctx, o->onu_id, 0x0eU, cp_pl, 3);

			/* 3. Assign_Alloc-ID (msg_id=0x0a): Data T-CONT = 0x100 + onu_id */
			if (svc)
				zx201_send_assign_alloc(ctx, o);

			/* 4. Configure ZX279201 GURX Alloc-ID & URSM GEM destinations */
			(void)zx201_set_tcont_entry(ctx, o->onu_id, o->onu_id, true);
			(void)zx201_set_tcont_entry(ctx, o->alloc_id, o->onu_id, svc);
			(void)zx201_set_gem_dest(ctx, o->omci_gem, 2U); /* 2 = CPU OMCI 0x0701 */
			zx201_set_service_gems(ctx, o, svc);

			/* 5. Commit steady-state DBA BWmap, tune the receiver and
			 *    trigger OMCI provisioning (or the LOID check)
			 */
			zx201_dba_rebuild_steady_map(ctx);
			usleep(20000);
			if (!zx201_tune_onu(ctx, o)) {
				if (zx201_relock(ctx, o, mono_now, false)) {
					*mask_changed = true;
					return true;
				}
			}
			/* Optional for the OLT (G.984.3 9.2.1); stock sends it
			 * after ranging. The reply is logged and kept.
			 */
			if (ctx->cfg.request_password) {
				static const uint8_t none[10];

				zx201_send_ploamd_repeat(ctx, o->onu_id, 0x09U, none, 1);
				o->pw_req_mono = mono_now;
			}
			ctx->bip_watch_valid = false;
			ctx->bip_clean_since_mono = mono_now;
			o->prov_tries = 0;
			o->omci_timeouts = 0;
			o->omci_loss = 0;
			o->sync_unanswered = 0;
			if (svc)
				(void)omci_olt_provision_onu(ctx, o);
			else
				omci_olt_auth_start(ctx, o);
			*mask_changed = true;
			fprintf(stderr, "zte-fttrd: O4->O5 ONLINE onu=%u SN=%s %s EqD=%u bits (~%.1fm) omci_gem=%u data_gem=0x%x\n",
				o->onu_id, o->sn, o->rate == FTTR_RATE_SYM ? "2.488G" : "1.244G",
				eqd, o->distance_m, o->omci_gem, o->data_gem);
			if (o->rate == FTTR_RATE_SYM)
				fprintf(stderr, "zte-fttrd: onu=%u ranging info3=0x%08x info4=0x%08x\n",
					o->onu_id, info3, info4);
		} else if (msg_id == 0x02U && onu_id < FTTR_MAX_ONUS && ctx->onus[onu_id].present) {
			/* Password, the answer to Request_Password */
			ctx->onus[onu_id].last_seen_mono = mono_now;
			zx201_password_reply(&ctx->onus[onu_id], data);
		} else if (onu_id < FTTR_MAX_ONUS && ctx->onus[onu_id].present) {
			/* Keepalive PLOAMu from active ONU (e.g. Acknowledge 0x09, REI 0x08) */
			ctx->onus[onu_id].last_seen_mono = mono_now;
		}
	}
	fttr_secure_zero(data, sizeof(data));
	if (bad > FTTR_DEBUG_GARBLED_MAX)
		fprintf(stderr, "zte-fttrd: PLOAMu garbled: %u more not shown\n",
			bad - FTTR_DEBUG_GARBLED_MAX);
	return got_any;
}

static void zx201_onu_offline(struct fttr_ctx *ctx, struct fttr_onu *o)
{
	static const uint8_t none[10];

	/* Deactivate_ONU-ID (0x05): an ONU still in O5 ignores SN_Request, so
	 * without this it would never register again.
	 */
	zx201_send_ploamd_repeat(ctx, o->onu_id, 0x05U, none, 3);

	/* Per-ONU ZCAM flush only; NEVER global flow_offload_flush (#136) */
	o->online = false;
	o->state = ONU_STATE_OFFLINE;
	o->online_since_mono = 0;
	fttr_onu_auth_reset(ctx, o);
	omci_olt_onu_forget(o);
	(void)zx201_set_tcont_entry(ctx, o->alloc_id, o->onu_id, false);
	(void)zx201_set_gem_dest(ctx, o->omci_gem, 0U);
	(void)zx201_set_gem_dest(ctx, o->data_gem, 0U);
	fttr_flush_onu_datapath(o->onu_id);
	zx201_dba_rebuild_steady_map(ctx);
}

/*
 * Type 3 preamble to announce during discovery. The broadcast reaches ONUs in O5
 * too, and the wrong length costs them frames until the directed message follows,
 * so use the length they have. *mixed: they do not all have the same.
 */
static uint8_t zx201_discovery_t3(const struct fttr_ctx *ctx, bool *mixed)
{
	uint8_t t3 = 0;

	*mixed = false;
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		const struct fttr_onu *o = &ctx->onus[i];

		/* Symmetric slaves have their own overhead */
		if (!o->online || o->rate != FTTR_RATE_GPON)
			continue;
		if (t3 && o->t3_ranged != t3)
			*mixed = true;
		t3 = o->t3_ranged;
	}
	return t3 ? t3 : zx201_t3_ranged(ctx);
}

/* Worktype 0: G.984 ONUs (UO/EBL to 0xff, SN grant Alloc-ID 0xfe) */
static void zx201_discover_gpon(struct fttr_ctx *ctx, uint8_t t3,
				unsigned int *garbled, bool *mask_changed,
				bool *active, bool *has_ranging,
				unsigned int *round_garbled, bool *decoded)
{
	uint8_t overhead[10];

	zx201_upstream_overhead(ctx, overhead);
	zx201_send_ploamd_repeat(ctx, 0xffU, 0x01U, overhead, 3);
	zx201_send_burst_length(ctx, 0xffU, FTTR_RATE_GPON, t3);
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		const struct fttr_onu *o = &ctx->onus[i];

		if (o->online && (o->t3_ranged != t3 || o->rate != FTTR_RATE_GPON))
			zx201_send_burst_length(ctx, o->onu_id, o->rate, o->t3_ranged);
	}
	/* The second reset lead is for an ONU that does not get through */
	int tries = *garbled ? 6 : zx201_online_count(ctx) ? 1 : 2;

	for (int n = 0; n < tries && !*has_ranging && !ctx->relight_pending; n++) {
		uint32_t err0 = 0, err1 = 0;
		const bool have_err0 = (zx201_urx_stock(ctx) || zx201_urx_native_stock(ctx)) &&
				       zx201_reg_read(ctx, ZX201_REG_PLOAMU_ERR, &err0) == 0;

		*garbled = 0;
		zx201_dba_open_quiet_window(ctx, 0x00feU, true, n & 1, FTTR_RATE_GPON);
		if (zx201_drain_ploamu(ctx, mask_changed, garbled)) {
			*active = true;
			*decoded = true;
		}
		/* The stock setup keeps CRC-error PLOAMu out of the FIFO: count
		 * them in plm_crc_err_cnt, zx201_garbled_relight() needs them
		 */
		if (have_err0 &&
		    zx201_reg_read(ctx, ZX201_REG_PLOAMU_ERR, &err1) == 0)
			*garbled = (err1 - err0) & 0xffffU;
		if (ctx->relight_pending)
			break;
		zx201_dba_rebuild_steady_map(ctx);
		*round_garbled += *garbled;
		if (*garbled)
			tries = 6;
		for (int i = 0; i < FTTR_MAX_ONUS; i++)
			*has_ranging |= ctx->onus[i].present &&
					ctx->onus[i].state == ONU_STATE_O4_RANGING;
	}
}

/*
 * Symmetric slaves (UO/EBL to 0xfe, SN grant Alloc-ID 0xff). Stock alternates
 * the two kinds; here this one follows every 1.244G round, so the discovery of
 * those keeps its pace.
 */
static void zx201_discover_sym(struct fttr_ctx *ctx, bool *mask_changed,
			       bool *active, bool *has_ranging, bool *decoded)
{
	const int tries = zx201_online_count(ctx) ? 1 : 2;

	zx201_send_sym_overhead(ctx);
	for (int n = 0; n < tries && !*has_ranging && !ctx->relight_pending; n++) {
		uint32_t err0 = 0, err1 = 0;
		unsigned int garbled = 0;
		const bool have_err0 = zx201_reg_read(ctx, ZX201_REG_PLOAMU_ERR, &err0) == 0;

		ctx->sym_windows++;
		zx201_dba_open_quiet_window(ctx, FTTR_SYM_SN_ALLOC, true, false,
					    FTTR_RATE_SYM);
		if (zx201_drain_ploamu(ctx, mask_changed, &garbled)) {
			*active = true;
			*decoded = true;
		}
		/* Only counted: the laser restart is for 1.244G slaves */
		if (have_err0 &&
		    zx201_reg_read(ctx, ZX201_REG_PLOAMU_ERR, &err1) == 0)
			garbled = (err1 - err0) & 0xffffU;
		if (garbled && !ctx->sym_garbled)
			fprintf(stderr, "zte-fttrd: garbled answers in the 2.488G window (%u), see sym_garbled in the status\n",
				garbled);
		ctx->sym_garbled += garbled;
		if (ctx->relight_pending)
			break;
		zx201_dba_rebuild_steady_map(ctx);
		for (int i = 0; i < FTTR_MAX_ONUS; i++)
			*has_ranging |= ctx->onus[i].present &&
					ctx->onus[i].state == ONU_STATE_O4_RANGING;
	}
}

/*
 * An ONU whose SN answers all arrive with a CRC error: the receiver sees every
 * burst and its delimiter, but each answer has the same few bits wrong, the
 * last 0 before a rising edge, burst after burst. The phase the ONU locked to
 * at this start does not suit the 2x sampling. No receiver setting helped on
 * the bench, nor a broadcast Deactivate_ONU-ID that moved the burst; the ONU
 * stays like this for up to minutes. Losing the downstream makes it lock
 * again, and that cured it. As zx201_relock(), only when no ONU is online,
 * and the same way: laser off now, back on from the relight timer
 * (fttr_schedule_relight) after FTTR_RELOCK_MS, so the daemon never blocks.
 * Polling waits while relight_pending is set. The relock budget and
 * bring-up window are left alone: the slave that reaches O5 afterwards is a
 * fresh link-up, or a relock's return if one ran in the last
 * FTTR_RELOCK_REJOIN_SEC, as for any other start.
 * The new lock may be bad too (about one in three on the bench), so it
 * repeats: a few times quickly, then once a minute.
 * Stock firmware filters CRC errors in the receiver and has nothing for this.
 */
static void zx201_garbled_relight(struct fttr_ctx *ctx, unsigned int garbled,
				  bool decoded, bool has_ranging)
{
	int64_t mono_now = fttr_mono_sec();
	int64_t gap;

	/* A native 1.244G receiver has no such 2x sampling phase */
	if (!ctx->urx_2x)
		return;
	if (zx201_online_count(ctx)) {
		ctx->garbled_streak = 0;
		ctx->garbled_relights = 0;
		return;
	}
	/* Dark or a restart under way (also a ubus rescan meanwhile): no
	 * answers to judge. relight_complete() clears the streak.
	 */
	if (ctx->relight_pending || !ctx->laser_on)
		return;
	/* A decoded answer that fails later in ranging keeps the count */
	if (has_ranging || decoded)
		return;
	if (!garbled) {
		ctx->garbled_streak = 0;
		return;
	}
	if (ctx->garbled_streak < 0xffU)
		ctx->garbled_streak++;
	if (ctx->garbled_streak < FTTR_GARBLED_ROUNDS)
		return;
	if (ctx->garbled_relights >= FTTR_GARBLED_MAX) {
		if (ctx->garbled_relights == FTTR_GARBLED_MAX) {
			ctx->garbled_relights++;
			fprintf(stderr, "zte-fttrd: garbled SN laser restart cap (%u) reached; holding laser on until link-up or rescan\n",
				FTTR_GARBLED_MAX);
		}
		ctx->garbled_streak = 0;
		return;
	}
	gap = !ctx->garbled_relights ? 0 :
	      ctx->garbled_relights < FTTR_GARBLED_FAST ? FTTR_GARBLED_GAP_SEC :
	      FTTR_GARBLED_GAP_MAX;
	if (mono_now - ctx->garbled_relight_mono < gap)
		return;
	if (ctx->garbled_relights < 0xffU)
		ctx->garbled_relights++;
	ctx->garbled_relight_total++;
	ctx->garbled_relight_mono = mono_now;
	fprintf(stderr, "zte-fttrd: SN answers garbled for %u rounds, none decoded, restarting laser (%u)\n",
		ctx->garbled_streak, ctx->garbled_relights);
	ctx->garbled_streak = 0;
	ctx->drift_disturbed = true;
	(void)zx201_olt_set_laser(ctx, false);
	ctx->relight_pending = true;
	fttr_schedule_relight(ctx, (int)FTTR_RELOCK_MS);
}

/*
 * Bursts counted for an ONU in O5 since the last poll. Warns once when a
 * 1.244G ONU has none for FTTR_O5_NOBURST_WARN_SEC. On a native 1.244G receiver it then
 * deactivates the ONU after FTTR_O5_NOBURST_DEACT_SEC, so it registers again
 * sooner, but only if nothing else came from it either (no PLOAMu, no OMCI):
 * a counter that does not work on some chip cannot drop a working slave.
 * Returns true if the ONU was taken offline.
 */
static bool zx201_onu_burst_tick(struct fttr_ctx *ctx, struct fttr_onu *o,
				 int64_t mono_now)
{
	const int64_t idle = mono_now - o->burst_seen_mono;
	/* A slave that never gets through cycles every ~15 s: the long lines
	 * for the first rounds of such a streak, then every 20th (all of them
	 * in debug mode). A counted burst ends the streak.
	 */
	const bool quiet = !ctx->cfg.debug && o->burst_deact_streak >= 5U &&
			   o->burst_deact_streak % 20U != 0U;
	char sum[256];

	o->burst_valid = zx201_onu_burst_read(ctx, o, NULL) == 0;
	if (!o->burst_valid)
		return false;
	o->burst_det_delta = o->burst_det_pend;
	o->burst_lost_delta = o->burst_lost_pend;
	o->burst_det_pend = 0;
	o->burst_lost_pend = 0;
	o->burst_det_o5 += o->burst_det_delta;

	if (o->burst_det_delta) {
		if (o->burst_warned)
			fprintf(stderr, "zte-fttrd: onu=%u bursts counted again after %llds (%u)\n",
				o->onu_id, (long long)idle, o->burst_det_delta);
		o->burst_warned = false;
		o->burst_deact_streak = 0;
		o->burst_seen_mono = mono_now;
		return false;
	}

	/* Counting was only checked for 1.244G bursts: at 2.488G (sym) a
	 * counter that never moves would warn on every O5
	 */
	if (idle < FTTR_O5_NOBURST_WARN_SEC || o->rate != FTTR_RATE_GPON)
		return false;
	if (!o->burst_warned) {
		o->burst_warned = true;
		if (quiet)
			goto warned;
		zx201_urx_counters_summary(ctx, sum, sizeof(sum));
		fprintf(stderr, "zte-fttrd: WARNING onu=%u in O5 for %llds but the receiver counted %s burst from it (burst_detect did not grow, %u lost; %s receiver). %s\n",
			o->onu_id, (long long)idle, o->burst_det_o5 ? "no further" : "no",
			o->burst_lost_delta, ctx->urx_2x ? "2x" : "native 1.244G", sum);
	}
warned:
	if (ctx->urx_2x || !ctx->cfg.o5_burst_watchdog || o->rate != FTTR_RATE_GPON ||
	    idle < FTTR_O5_NOBURST_DEACT_SEC ||
	    mono_now - o->last_seen_mono < FTTR_O5_NOBURST_DEACT_SEC)
		return false;

	if (o->burst_deacts < UINT32_MAX)
		o->burst_deacts++;
	if (o->burst_deact_streak < UINT32_MAX)
		o->burst_deact_streak++;
	fttr_loid_released(ctx, o);
	if (quiet) {
		fprintf(stderr, "zte-fttrd: onu=%u silent for %llds in O5, deactivated early (%u in a row)\n",
			o->onu_id, (long long)idle, o->burst_deact_streak);
		zx201_onu_offline(ctx, o);
		return true;
	}
	/* Hints only: the counters cover every burst, quiet windows included */
	zx201_urx_counters_summary(ctx, sum, sizeof(sum));
	fprintf(stderr, "zte-fttrd: onu=%u no burst, PLOAMu or OMCI for %llds in O5, deactivating it early (%s). %s\n",
		o->onu_id, (long long)idle,
		!ctx->urx_ctr_valid ? "no counter reading" :
		ctx->urx_ctr_delta[URXC_ED] && !ctx->urx_ctr_delta[URXC_SYNC] ?
		"energy detected without delimiter sync: receiver setup or optical level" :
		!ctx->urx_ctr_delta[URXC_ED] ?
		"no energy detected: the ONU may not be in O5 or not sending" :
		"delimiters found, none for this ONU-ID: check EqD",
		sum);
	zx201_onu_offline(ctx, o);
	return true;
}

/*
 * uci keepalive_by_burst: an ONU with no PLOAMu or OMCI for FTTR_ONU_STALE_SEC
 * stays online while the receiver still counts its bursts (last_seen_mono
 * itself only ever means PLOAMu or OMCI). Fallback for a slave that hangs but
 * keeps sending: once this SN has answered OMCI (in any registration since it
 * took the slot), FTTR_KEEPALIVE_OMCI_SEC without an answer in the current O5
 * ends it. One that never answered OMCI (its OMCC does not reach this daemon)
 * is held for as long as it sends bursts.
 */
static bool zx201_burst_keepalive(struct fttr_ctx *ctx, struct fttr_onu *o,
				  int64_t mono_now)
{
	if (!ctx->cfg.keepalive_by_burst || !o->burst_valid ||
	    mono_now - o->burst_seen_mono > FTTR_ONU_STALE_SEC)
		return false;
	if (o->omci_rx_mono > 0 &&
	    mono_now - o->omci_rx_mono > FTTR_KEEPALIVE_OMCI_SEC) {
		fprintf(stderr, "zte-fttrd: onu=%u still sends bursts but has not answered OMCI for %llds, keepalive_by_burst no longer holds it\n",
			o->onu_id, (long long)(mono_now - o->omci_rx_mono));
		return false;
	}
	if (!o->burst_kept) {
		o->burst_kept = true;
		fprintf(stderr, "zte-fttrd: onu=%u no PLOAMu or OMCI for %llds, held online by its bursts (keepalive_by_burst%s)\n",
			o->onu_id, (long long)(mono_now - o->last_seen_mono),
			o->omci_rx_mono ? "" : ", never answered OMCI");
	}
	return true;
}

/*
 * A slave let in again that has not answered since may have missed the message
 * (dark, fibre out). One that missed the 0xff before it is still in O5 and
 * ignores SN_Request, so Deactivate_ONU-ID goes along; in O7 it does nothing.
 * Bound retries so a permanently unplugged slave does not flood PLOAMd forever.
 */
static void zx201_repeat_enable_sn(struct fttr_ctx *ctx)
{
	static const uint8_t none[10];

	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &ctx->onus[i];
		uint8_t msg[10] = { 0x00U };

		if (!o->present || o->blocked || o->online || !o->enable_sn_left)
			continue;
		o->enable_sn_left--;
		memcpy(msg + 1, o->raw_sn, 8);
		zx201_send_ploamd_repeat(ctx, 0xffU, 0x06U, msg, 3);
		zx201_send_ploamd_repeat(ctx, o->onu_id, 0x05U, none, 3);
	}
}

bool zx201_olt_poll_ploam_and_ranging(struct fttr_ctx *ctx)
{
	uint32_t rogue = 0, ploam_cnt = 0;
	unsigned int garbled = 0;
	bool mask_changed = false;
	bool active = false;
	int64_t mono_now = fttr_mono_sec();

	if (!ctx->hw_ready || !ctx->laser_on)
		return false;

	ctx->poll_tick++;

	/* 1. Check hardware rogue continuous-laser detector */
	if (ctx->cfg.rogue_detect &&
	    zx201_reg_read(ctx, ZX201_REG_ROGUE_RESULT, &rogue) == 0 &&
	    (rogue & 0x80000000U)) {
		uint8_t bad_id = (uint8_t)(rogue & 0x0fU);
		ctx->rogue_alarm = true;
		ctx->rogue_slot = bad_id;
		active = true;
		if (ctx->onus[bad_id].present && !ctx->onus[bad_id].blocked)
			(void)zx201_olt_isolate_onu(ctx, bad_id, true);
	}

	/* 2. Drain any pending upstream PLOAMu messages first. A late answer
	 *    counts as 1.244G; a 2.488G one still shows by its burst start.
	 */
	ctx->qwin_rate = FTTR_RATE_GPON;
	if (zx201_drain_ploamu(ctx, &mask_changed, &garbled))
		active = true;

	/* 3. Process any ONUs waiting in O4 (Ranging) */
	bool has_ranging = false;
	for (int i = 0; i < FTTR_MAX_ONUS && !ctx->relight_pending; i++) {
		struct fttr_onu *o = &ctx->onus[i];
		if (!o->present || o->blocked || o->state != ONU_STATE_O4_RANGING)
			continue;
		/* One ONU lost during ranging must not stop discovery of the others */
		if (mono_now - o->assign_mono > FTTR_ONU_RANGING_SEC) {
			fprintf(stderr, "zte-fttrd: ranging timeout onu=%u SN=%s\n",
				o->onu_id, o->sn);
			zx201_onu_offline(ctx, o);
			mask_changed = true;
			continue;
		}
		has_ranging = true;
		active = true;
		for (int n = 0; n < 2 && o->state == ONU_STATE_O4_RANGING && !ctx->relight_pending; n++) {
			zx201_dba_open_quiet_window(ctx, o->onu_id, false, n & 1, o->rate);
			(void)zx201_drain_ploamu(ctx, &mask_changed, &garbled);
			if (ctx->relight_pending)
				break;
			zx201_dba_rebuild_steady_map(ctx);
		}
	}

	/* 4. Periodically broadcast Upstream_Overhead (0x01) + Extended_Burst_Length (0x14)
	 *    + SN_Request Quiet Window (O2->O3)
	 */
	bool mixed_t3;
	uint8_t t3 = zx201_discovery_t3(ctx, &mixed_t3);

	if (!has_ranging && !ctx->relight_pending &&
	    (ctx->poll_tick % (mixed_t3 ? 15U : 3U) == 1U ||
	     (!ctx->dba_active && ctx->dba_fail_streak < ZX201_DBA_RECOVER_AFTER))) {
		unsigned int round_garbled = 0;
		bool decoded = false;

		zx201_repeat_enable_sn(ctx);
		zx201_discover_gpon(ctx, t3, &garbled, &mask_changed, &active,
				    &has_ranging, &round_garbled, &decoded);
		if (ctx->sym && !has_ranging && !ctx->relight_pending)
			zx201_discover_sym(ctx, &mask_changed, &active,
					   &has_ranging, &decoded);
		zx201_garbled_relight(ctx, round_garbled, decoded, has_ranging);
	}

	/* 5. Monitor verified upstream PLOAM CRC-OK counter (0x030234) */
	if (zx201_reg_read(ctx, ZX201_REG_PLOAMU_OK, &ploam_cnt) == 0 &&
	    (ploam_cnt & 0xffffU) > 0)
		active = true;

	/* 6. Global URX counters (read only), for ubus status and the logs */
	zx201_urx_counters_update(ctx);
	if (ctx->cfg.debug && ctx->urx_ctr_valid && zx201_online_count(ctx)) {
		char sum[256];

		zx201_urx_counters_summary(ctx, sum, sizeof(sum));
		fprintf(stderr, "zte-fttrd: %s\n", sum);
	}

	/* 7. Age out silent ONUs using monotonic clock & sample live burst RSSI */
	for (int i = 0; i < FTTR_MAX_ONUS && !ctx->relight_pending; i++) {
		struct fttr_onu *o = &ctx->onus[i];
		if (!o->present || !o->online)
			continue;
		/* Bursts counted for it: warning, watchdog (keepalive_by_burst below) */
		if (zx201_onu_burst_tick(ctx, o, mono_now)) {
			mask_changed = true;
			continue;
		}
		if (mono_now - o->last_seen_mono <= FTTR_ONU_STALE_SEC)
			o->burst_kept = false;
		if (o->last_seen_mono > 0 &&
		    (mono_now - o->last_seen_mono) > FTTR_ONU_STALE_SEC &&
		    !zx201_burst_keepalive(ctx, o, mono_now)) {
			fprintf(stderr, "zte-fttrd: onu=%u SN=%s silent for %llds, offline\n",
				o->onu_id, o->sn, (long long)FTTR_ONU_STALE_SEC);
			fttr_loid_released(ctx, o);
			zx201_onu_offline(ctx, o);
			mask_changed = true;
			continue;
		}
		active = true;
		/* Not zx201_relock(): the other slave would lose its service */
		if (ctx->urx_2x && fttr_rereg_due(o, mono_now) &&
		    zx201_other_onu_in_service(ctx, o)) {
			o->reregs++;
			o->rereg_mono = mono_now;
			ctx->rereg_mono = mono_now;
			fprintf(stderr, "zte-fttrd: onu=%u SN=%s %u OMCI runs timed out and its answers get lost, registering it again (%u/%u)\n",
				o->onu_id, o->sn, o->omci_timeouts, o->reregs, FTTR_REREG_MAX);
			zx201_onu_offline(ctx, o);
			mask_changed = true;
			continue;
		}
		(void)zx201_reg_write(ctx, ZX201_REG_RSSI_TRIG,
				      0xc100002bU | ((uint32_t)o->onu_id << 8));
		usleep(1000);
		o->olt_rx_dbm = ux3326_sample_burst_rssi_dbm(ctx);
		/* Each attempt starts with a MIB Reset, so back off and give up.
		 * Never for a slave that has not passed LOID authentication:
		 * that one is asked again on its own timer.
		 */
		if (o->state == ONU_STATE_O5_OPERATION && !o->prov_phase &&
		    fttr_onu_service_open(ctx, o) &&
		    o->prov_tries < FTTR_OMCI_MAX_TRIES &&
		    mono_now - o->provision_mono >=
		    (FTTR_OMCI_RETRY_SEC << (o->prov_tries ? o->prov_tries - 1U : 0U))) {
			(void)omci_olt_provision_onu(ctx, o);
			fprintf(stderr, "zte-fttrd: onu=%u SN=%s OMCI provisioning retry, attempt %u\n",
				o->onu_id, o->sn, o->prov_tries);
		} else if (ctx->cfg.loid_mode != FTTR_LOID_LEGACY &&
			   o->state == ONU_STATE_O5_OPERATION && !o->prov_phase &&
			   (o->auth_state == FTTR_AUTH_PENDING ||
			    o->auth_state == FTTR_AUTH_REJECTED) &&
			   mono_now >= o->auth_retry_mono) {
			omci_olt_auth_start(ctx, o);
		}
		(void)omci_olt_poll_onu_telemetry(ctx, o);
	}

	zx201_dba_poll(ctx, mono_now);
	zx201_watch_upstream(ctx, mono_now, &mask_changed);
	zx201_watch_native(ctx, mono_now, &mask_changed);

	if (mask_changed)
		fttr_sync_datapath_sysfs(ctx, false);
	zx201_led_update(ctx);
	return active;
}

/*
 * The slave passed LOID authentication: the rest of what legacy mode opens at
 * O5 (data Alloc-ID, T-CONT, GEMs, data grant, fttr0 mask).
 */
void zx201_olt_open_service(struct fttr_ctx *ctx, struct fttr_onu *o)
{
	if (!fttr_onu_service_open(ctx, o))
		return;
	zx201_send_assign_alloc(ctx, o);
	(void)zx201_set_tcont_entry(ctx, o->alloc_id, o->onu_id, true);
	zx201_set_service_gems(ctx, o, true);
	zx201_dba_rebuild_steady_map(ctx);
	fttr_sync_datapath_sysfs(ctx, false);
}

/*
 * The admission rules changed: every slave in O5 was let in under the old
 * ones. Deactivate them all; each ranges again and is checked anew (or, back
 * in legacy mode, simply opened).
 */
void zx201_olt_auth_policy_changed(struct fttr_ctx *ctx)
{
	bool any = false;

	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &ctx->onus[i];

		if (!o->present || !o->online)
			continue;
		fprintf(stderr, "zte-fttrd: onu=%u SN=%s LOID settings changed, registering it again\n",
			o->onu_id, o->sn);
		zx201_onu_offline(ctx, o);
		any = true;
	}
	if (ctx->cfg.loid_mode != FTTR_LOID_LEGACY) {
		(void)zx201_set_gem_dest(ctx, 0x0ffdU, 0U);
		(void)zx201_set_gem_dest(ctx, 0x0ffeU, 0U);
	}
	if (any)
		fttr_sync_datapath_sysfs(ctx, false);
}

/*
 * ubus action reauth: ask a refused or waiting slave again now. One that is
 * admitted already is deactivated and checked from scratch. onu_id < 0: all.
 */
int zx201_olt_reauth(struct fttr_ctx *ctx, int onu_id)
{
	bool found = false, changed = false;

	if (ctx->cfg.loid_mode == FTTR_LOID_LEGACY)
		return -EINVAL;
	if (onu_id >= FTTR_MAX_ONUS)
		return -ENOENT;
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &ctx->onus[i];

		if ((onu_id >= 0 && i != onu_id) || !o->present || !o->online || o->blocked)
			continue;
		found = true;
		if (o->auth_state == FTTR_AUTH_OK) {
			zx201_onu_offline(ctx, o);
			changed = true;
			continue;
		}
		if (o->state != ONU_STATE_O5_OPERATION || o->prov_phase)
			continue;	/* being checked right now */
		o->auth_backoff = ctx->cfg.loid_retry_sec;
		o->auth_retry_mono = 0;
		omci_olt_auth_start(ctx, o);
	}
	if (changed)
		fttr_sync_datapath_sysfs(ctx, false);
	return found ? 0 : -ENOENT;
}

int zx201_olt_isolate_onu(struct fttr_ctx *ctx, uint8_t onu_id, bool isolate)
{
	if (onu_id >= FTTR_MAX_ONUS || !ctx->onus[onu_id].present)
		return -ENOENT;
	struct fttr_onu *o = &ctx->onus[onu_id];
	/* ITU-T G.984.3 Table 9.2 Disable_Serial_Number (msg_id = 0x06):
	 * byte 3 = 0xFF (disable matching SN) / 0x00 (re-enable matching SN),
	 * bytes 4..11 = 8-byte raw ONU Serial_Number.
	 */
	uint8_t msg[10] = { isolate ? 0xffU : 0x00U };

	if (!o->raw_sn[0] && !o->raw_sn[1] && o->sn[0])
		zx201_parse_gpon_sn(o->sn, o->raw_sn);
	memcpy(msg + 1, o->raw_sn, 8);

	bool was_blocked = o->blocked;

	o->blocked = isolate;
	o->enable_sn_left = (!isolate && was_blocked && !o->online) ? 120U : 0U;
	if (isolate) {
		fttr_loid_released(ctx, o);
		o->online = false;
		o->online_since_mono = 0;
		o->state = ONU_STATE_ROGUE_ISOLATED;
		omci_olt_onu_forget(o);
		fttr_flush_onu_datapath(onu_id);
	} else {
		o->state = ONU_STATE_OFFLINE;
	}
	/* hw DBA: its T-CONTs off now (static keeps its grant until a rebuild) */
	(void)zx201_dba_sync(ctx);
	fttr_sync_datapath_sysfs(ctx, false);
	zx201_send_ploamd_repeat(ctx, 0xffU, 0x06U, msg, 2);
	return zx201_send_ploamd(ctx, 0xffU, 0x06U, msg);
}

int zx201_olt_reboot_onu(struct fttr_ctx *ctx, uint8_t onu_id)
{
	if (onu_id >= FTTR_MAX_ONUS || !ctx->onus[onu_id].present)
		return -ENOENT;
	/* Deactivate_ONU-ID PLOAMd (msg_id = 0x05) triggers clean ONU re-ranging */
	uint8_t msg[10] = {0};

	ctx->onus[onu_id].online = false;
	ctx->onus[onu_id].online_since_mono = 0;
	ctx->onus[onu_id].state = ONU_STATE_OFFLINE;
	omci_olt_onu_forget(&ctx->onus[onu_id]);
	fttr_flush_onu_datapath(onu_id);
	(void)zx201_dba_sync(ctx);
	fttr_sync_datapath_sysfs(ctx, false);
	return zx201_send_ploamd(ctx, onu_id, 0x05U, msg);
}

void zx201_led_update(struct fttr_ctx *ctx)
{
	static int last_val = -1;
	bool muted = (access("/var/run/zte-leds-muted", F_OK) == 0);
	bool any_online = false;

	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		if (ctx->onus[i].present && ctx->onus[i].online) {
			any_online = true;
			break;
		}
	}
	int want = (!muted && ctx->laser_on && any_online) ? 1 : 0;
	if (want == last_val)
		return;
	int fd = open("/sys/class/leds/green:fttr/brightness", O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	const char *val = want ? "1" : "0";
	if (write(fd, val, 1) == 1)
		last_val = want;
	close(fd);
}
