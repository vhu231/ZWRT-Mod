/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host test: a slave whose upstream hardly gets through while another one is
 * in service. Runs zx201_olt.c and omci_olt.c against a small model of the
 * mini-OLT and two slaves, with its own clock. Also the start of the daemon
 * (zx201_olt_hw_init) and slaves with 1.244G and 2.488G upstream (gpon_sym),
 * with the static map and with the hardware DBA. And the test options of
 * ZWRT-Mod#10: urx_profile stock on a native receiver, native_relock and
 * omci_veip_only:
 *   cc -std=gnu11 -Wall -Wextra -I../src test_rereg.c ../src/loid_auth.c ../src/zx201_dba.c
 */
#include <arpa/inet.h>
#include <assert.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int sim_ioctl(int fd, unsigned long cmd, ...);
static int sim_usleep(unsigned int us);
static int sim_clock(int id, struct timespec *ts);
static ssize_t sim_send(int fd, const void *buf, size_t n, int flags);
static ssize_t sim_recv(int fd, void *buf, size_t n, int flags);
static int sim_open(const char *path, int flags, ...);

#define ZX201_DBA_SAVE "test_rereg.dba-hw.orig"
#define ZX201_DBA_GUARD "test_rereg.dba-hw.arming"
#define ZX201_URX_SAVE "test_rereg.urx-native.orig"
#define open sim_open
#define ioctl sim_ioctl
#define usleep sim_usleep
#define clock_gettime sim_clock
#define send sim_send
#define recv sim_recv
#include "../src/zx201_olt.c"
#include "../src/omci_olt.c"

static struct slave {
	bool here;
	uint8_t st;		/* 3, 4, 5: O3, O4, O5 */
	uint8_t id;
	uint8_t sn[8];
	unsigned int bad;	/* registrations from now on that come out bad */
	bool quiet;		/* bad, but without BIP errors */
	bool noisy;		/* BIP errors, but every answer gets through */
	bool sym;		/* 2.488G upstream: answers symmetric windows only */
	uint16_t mute_me;	/* never answers requests for this ME */
	uint8_t sync;		/* MIB data sync it reports */
	uint8_t gem_res;	/* result of a Get on its GEM port */
	unsigned int resets;	/* MIB resets */
	unsigned int regs;
	int64_t said_us;	/* last PLOAMu */
	uint32_t det;		/* bursts counted since the last read */
	/* Until the laser has restarted this often: a BIP error every err-th
	 * burst, every lose-th burst lost. Registering again changes nothing.
	 */
	unsigned int locks, err, lose;
	uint32_t n, bip, lost;
	bool mib;		/* two LAN ports, a VEIP and an IP host */
	bool zwrt;		/* answers the marker probe */
	uint16_t refuse_me;	/* refuses this ME with refuse_res */
	uint8_t refuse_act, refuse_res;
	struct zx201_omci_frame got[96];	/* requests of ME 2 onwards, no Gets */
	unsigned int ngot;
} sl[2];

static struct fttr_ctx ctx;
static uint32_t sim_chip = 0x201d0000U;
/* Register writes while wlog_on */
static struct { uint32_t reg, val; } wlog[1024];
static unsigned int nwlog;
static bool wlog_on;
static int64_t now_us;
static uint32_t regs[0xc0000];
static struct zx201_bwm_entry bwm[4][64];	/* map banks 0 and 1, SN memory 3 */
static struct zx201_bwm_entry win;		/* grant of the last window */
static unsigned int windows[2];			/* discovery windows, by rate */
static uint32_t tcont[0x120][FTTR_DBA_WORDS];	/* tcont_cfg_ram */
static uint32_t urx_tcont[0x1000];
static uint32_t drift;				/* what the drift_pos words read */
static bool stalled;				/* the map switch never completes until the engine is off */
static bool want_sym;				/* gpon_sym of the next hw_start() */
static uint8_t want_t3;				/* t3_ranged of the next hw_start() */
static uint16_t ebl[256];			/* Extended_Burst_Length by ONU-ID */
/* Counter tables: 24 words per slave upstream, 2 downstream; clear on read */
static bool counters;
static unsigned int cnt_reads, cnt_stuck;
static uint32_t cnt_up[FTTR_MAX_ONUS * 24], cnt_down[FTTR_MAX_ONUS * 2];
static uint32_t frames_us, sop, bip, rnd, laser_restarts;
static struct zx201_omci_frame rxq[64];
static unsigned int rxn;

static bool is_bad(const struct slave *s)
{
	return s->st == 5U && s->regs <= s->bad;
}

static int sim_clock(int id, struct timespec *ts)
{
	(void)id;
	ts->tv_sec = now_us / 1000000;
	ts->tv_nsec = now_us % 1000000 * 1000;
	return 0;
}

/* 125 us frames: one burst per slave in O5, a BIP error every third burst */
static int sim_usleep(unsigned int us)
{
	now_us += us;
	frames_us += us;
	for (; frames_us >= 125U; frames_us -= 125U) {
		regs[ZX201_REG_DTX_SUPERCNT]++;
		for (int i = 0; i < 2; i++) {
			if (sl[i].st != 5U)
				continue;
			if (laser_restarts < sl[i].locks) {
				sl[i].n++;
				if (sl[i].lose && sl[i].n % sl[i].lose == 0U) {
					sl[i].lost++;
					continue;
				}
				if (sl[i].err && sl[i].n % sl[i].err == 0U) {
					sl[i].bip++;
					bip++;
				}
			}
			sop++;
			sl[i].det++;
			if (((is_bad(&sl[i]) && !sl[i].quiet) || sl[i].noisy) &&
			    sop % 3U == 0U)
				bip++;
		}
	}
	return 0;
}

static void ploamd(void)
{
	const uint32_t d0 = regs[ZX201_REG_PLOAMD_DATA0], d1 = regs[ZX201_REG_PLOAMD_DATA1];
	const uint32_t d2 = regs[ZX201_REG_PLOAMD_DATA2];
	const uint8_t sn[8] = {
		(uint8_t)d0, (uint8_t)(d1 >> 24), (uint8_t)(d1 >> 16), (uint8_t)(d1 >> 8),
		(uint8_t)d1, (uint8_t)(d2 >> 24), (uint8_t)(d2 >> 16), (uint8_t)(d2 >> 8)
	};

	if ((d0 >> 16 & 0xffU) == 0x14U)
		ebl[d0 >> 24] = (uint16_t)d0;
	for (int i = 0; i < 2; i++) {
		struct slave *s = &sl[i];

		if ((d0 >> 16 & 0xffU) == 0x03U && s->st == 3U && !memcmp(sn, s->sn, 8)) {
			s->id = (uint8_t)(d0 >> 8);
			s->st = 4;
		} else if ((d0 >> 16 & 0xffU) == 0x05U && s->st > 3U && d0 >> 24 == s->id) {
			s->st = 3;
			s->said_us = now_us + 3000000;
		}
	}
}

/* The last write of an entry of the DBA memories */
static void dba_mem(uint32_t dat0)
{
	const uint32_t mem = regs[ZX201_REG_DBA_BWMCMD] >> 20 & 0xfU;
	const uint32_t a = regs[ZX201_REG_DBA_BWMCMD] & 0xfffffU;
	struct zx201_bwm_entry *e;

	if (mem == ZX201_DBA_MEM_TCONT_CFG) {
		assert(a < 0x120U);
		for (unsigned int i = 0; i < FTTR_DBA_WORDS; i++)
			tcont[a][i] = i ? regs[ZX201_REG_DBA_BWMDAT(i)] : dat0;
		return;
	}
	if (mem == ZX201_DBA_MEM_TCONT_DYN)
		return;
	assert(a < 64U);
	e = bwm[mem];
	e[a].hi = regs[ZX201_REG_DBA_BWMDAT1];
	e[a].lo = dat0;
	if (!(e[a].hi & ZX201_BWM_RANG_WIN) || !(e[a].hi & ZX201_BWM_END_OF_MAP))
		return;
	/* The end of a discovery or ranging window: one rate in all of it */
	assert(a == 3U);
	win = e[2];
	for (int i = 0; i < 4; i++)
		assert((e[i].hi & ZX201_BWM_RATEMODE) == (win.hi & ZX201_BWM_RATEMODE));
	assert(win.lo == (win.hi & ZX201_BWM_RATEMODE ? 0x3779377fU : 0x37793785U));
	assert(e[3].lo == (win.hi & ZX201_BWM_RATEMODE ? 0x37804bc8U : 0x37864bc8U));
	if (win.hi & ZX201_BWM_SN_ACCESS) {
		assert((win.hi >> 12 & 0xfffU) == (win.hi & ZX201_BWM_RATEMODE ? 0xffU : 0xfeU));
		windows[!!(win.hi & ZX201_BWM_RATEMODE)]++;
	}
}

/* A slave in O3 or O4 answers the next look at the PLOAMu FIFO */
static uint32_t ploamu(void)
{
	for (int i = 0; i < 2; i++) {
		struct slave *s = &sl[i];
		const uint8_t *n = s->sn;

		if (!s->here || !ctx.laser_on || (s->st != 3U && s->st != 4U) ||
		    now_us < s->said_us + 100000)
			continue;
		if (s->sym != !!(win.hi & ZX201_BWM_RATEMODE))
			continue;
		if (s->sym && (s->st == 4U ? (win.hi >> 12 & 0xfffU) != s->id :
					    !(win.hi & ZX201_BWM_SN_ACCESS)))
			continue;
		s->said_us = now_us;
		regs[ZX201_REG_UPPPFDT0] = (s->st == 4U ? (uint32_t)s->id << 24 : 0xff000000U) |
					   0x010000U | (uint32_t)n[0] << 8 | n[1];
		regs[ZX201_REG_UPPPFDT1] = (uint32_t)n[2] << 24 | (uint32_t)n[3] << 16 |
					   (uint32_t)n[4] << 8 | n[5];
		regs[ZX201_REG_UPPPFDT2] = (uint32_t)n[6] << 24 | (uint32_t)n[7] << 16;
		regs[ZX201_REG_UPPPFDT3] = s->st == 4U ? 0x4110U : 0x4410U;
		/* 14201 and 1475 bytes; at 2.488G in half bytes */
		regs[ZX201_REG_UPPPFDT4] = s->sym ? 0x6ef20b86U : 0x377905c3U;
		if (s->st == 4U) {
			s->st = 5;
			s->regs++;
		}
		return 1U;
	}
	return 0U;
}

static int sim_open(const char *path, int flags, ...)
{
	(void)path;
	(void)flags;
	return 77;	/* only handed to sim_ioctl(); closing it fails */
}

/* URX tables: T-CONT entries as written, burst and drift counts */
static uint32_t urx_read(void)
{
	const uint32_t mem = regs[ZX201_REG_URX_IND_CMD] >> 20 & 0xffU;
	const uint32_t a = regs[ZX201_REG_URX_IND_CMD] & 0xfffffU;
	uint32_t v;

	if (mem == ZX201_URX_MEM_TCONT)
		return urx_tcont[a & 0xfffU];
	if (mem == ZX201_URX_MEM_ONU_ALARM)
		return ZX201_URX_ALARM_DOWI;
	if (mem != ZX201_URX_MEM_ONU_INFO)
		return 0;
	if (a % ZX201_URX_ONU_INFO_WORDS == ZX201_URX_INFO_DRIFT_POS)
		return drift;
	for (int i = 0; i < 2; i++) {
		if (sl[i].st == 5U && a == sl[i].id * ZX201_URX_ONU_INFO_WORDS + ZX201_URX_INFO_BURST) {
			v = (sl[i].det & 0xffffU) << 16 | (sl[i].lost & 0xffffU);
			sl[i].det = 0;
			sl[i].lost = 0;
			return v;
		}
		if (sl[i].st == 5U && a == sl[i].id * ZX201_URX_ONU_INFO_WORDS + ZX201_URX_INFO_BIP) {
			v = sl[i].bip;
			sl[i].bip = 0;
			return v;
		}
	}
	return 0;
}

static void count_read(uint32_t *word, uint32_t data0)
{
	assert((word >= cnt_up && word < &cnt_up[FTTR_MAX_ONUS * 24]) ||
	       (word >= cnt_down && word < &cnt_down[FTTR_MAX_ONUS * 2]));
	if (++cnt_reads == cnt_stuck)
		return;
	regs[data0] = *word;
	*word = 0;
}

/* What a register keeps: a chip with ID 0xffffffff has no top byte in wincfg
 * and no BIT12 in rxcfg (read back on a G7615V2, ZWRT#323)
 */
static uint32_t kept(uint32_t reg, uint32_t val)
{
	if (sim_chip != 0xffffffffU)
		return val;
	return reg == ZX201_REG_URX_WIN_CFG ? val & 0x00ffffffU :
	       reg == ZX201_REG_URX_RXCFG ? val & ~(1U << 12) : val;
}

static int sim_ioctl(int fd, unsigned long cmd, ...)
{
	struct zx201_kreq *r;
	uint32_t reg, val;
	va_list ap;

	(void)fd;
	va_start(ap, cmd);
	r = va_arg(ap, struct zx201_kreq *);
	va_end(ap);
	if (cmd != ZX201_IOC_READ && cmd != ZX201_IOC_WRITE)
		return 0;
	reg = ((uint32_t)r->address[0] << 24 | (uint32_t)r->address[1] << 16 |
	       (uint32_t)r->address[2] << 8 | r->address[3]) >> 7;
	assert(reg < sizeof(regs) / sizeof(regs[0]));
	if (cmd == ZX201_IOC_WRITE) {
		val = (uint32_t)r->data[0] << 24 | (uint32_t)r->data[1] << 16 |
		      (uint32_t)r->data[2] << 8 | r->data[3];
		if (wlog_on) {
			assert(nwlog < sizeof(wlog) / sizeof(wlog[0]));
			wlog[nwlog].reg = reg;
			wlog[nwlog++].val = val;
		}
		if (reg == ZX201_REG_PLOAMD_CTRL)
			ploamd();
		else
			regs[reg] = kept(reg, val);
		if (reg == ZX201_REG_DBA_BWMDAT0)
			dba_mem(val);
		if (reg == ZX201_REG_DBA_CBAC && !val)
			stalled = false;
		if (reg == ZX201_REG_URX_IND_DATA0 &&
		    regs[ZX201_REG_URX_IND_CMD] >> 20 == ZX201_URX_MEM_TCONT)
			urx_tcont[regs[ZX201_REG_URX_IND_CMD] & 0xfffU] = val;
		if (counters && reg == ZX201_REG_URX_IND_CMD && val >> 20 == 0x100U)
			count_read(&cnt_up[val & 0xfffffU], ZX201_REG_URX_IND_DATA0);
		else if (counters && reg == ZX201_REG_DTX_IND_CMD && val >> 20 == 0x103U)
			count_read(&cnt_down[val & 0xfffffU], ZX201_REG_DTX_IND_DATA0);
		return 0;
	}
	if (counters && cnt_reads == cnt_stuck &&
	    (reg == ZX201_REG_URX_IND_STA || reg == ZX201_REG_DTX_IND_STA)) {
		r->result_le = 0;
		return 0;
	}
	switch (reg) {
	case ZX201_REG_DTX_IND_STA:
	case ZX201_REG_URX_IND_STA:
	case ZX201_REG_URSM_IND_STA:
	case ZX201_REG_DBA_BWMST:
	case ZX201_REG_INNER_LINK:
		val = 1U;
		break;
	case ZX201_REG_CHIP_ID:
		val = sim_chip;
		break;
	case ZX201_REG_DBA_CHS:		/* sn_end, tbl_ack, ch_sel */
		val = 7U;
		break;
	case ZX201_REG_DBA_CPU_CTRL:	/* sn_start: the window is taken at once */
		val = regs[reg] & ~ZX201_DBA_CPU_SN_START;
		break;
	case ZX201_REG_DBA_EOM_EOF_CNT:	/* a map every 500 us */
		val = (uint32_t)(now_us / 500) << 16;
		break;
	case ZX201_REG_DBA_CBAC:	/* ready, and the commit is done at once */
		val = (regs[reg] & ~(1U << 8)) | 1U << 16 | (stalled ? 1U << 8 : 0U);
		break;
	case ZX201_REG_URX_IND_DATA0:
		val = !counters && regs[ZX201_REG_URX_IND_CMD] & ZX201_URX_IND_RD ? urx_read() : regs[reg];
		break;
	case ZX201_REG_UPPPFDTS:
		val = ploamu();
		break;
	case ZX201_REG_UGTC_BURST_CNT:
		val = sop << 16;
		break;
	case ZX201_REG_URX_BIP_ERR:
		val = bip & 0xffffffU;
		break;
	default:
		val = regs[reg];
	}
	r->result_le = htole32(val);
	return 0;
}

/* The slave's answer; one in four gets through from a bad one */
/* What the other end says to a request */
static void answer(struct slave *s, struct zx201_omci_frame *f)
{
	static const uint16_t me[][2] = {
		{ 11, 0x101 }, { 11, 0x102 }, { 329, 0x501 }, { 262, 0x8001 }, { 134, 1 }
	};
	const uint8_t act = f->msg_type & 0x1fU;
	const uint16_t class = ntohs(f->me_class_be), seq = get16(f->content);

	if (act != 9U && act != 14U && s->ngot < 96U)
		s->got[s->ngot++] = *f;
	memset(f->content, 0, sizeof(f->content));
	if (act == 9U && class == 65530U) {
		f->content[1] = 0x40U;
		memcpy(&f->content[3], FTTR_CT_FTTR_LOID, sizeof(FTTR_CT_FTTR_LOID));
	} else if (act == 9U && class == FTTR_ZWRT_ME && s->zwrt) {
		put16(&f->content[1], 0xe000U);
		memcpy(&f->content[3], "ZWRT", 4);
	} else if (act == 9U && class == FTTR_ZWRT_ME) {
		f->content[0] = 4U;
	} else if (s->mib && act == 13U) {
		put16(f->content, 5U);
	} else if (s->mib && act == 14U) {
		assert(seq < 5U);
		put16(&f->content[0], me[seq][0]);
		put16(&f->content[2], me[seq][1]);
	} else {
		f->content[3] = s->sync;
	}
	if (act == 15U)
		s->resets++;
	if (act == 9U && class == 268U)
		f->content[0] = s->gem_res;
	if (s->refuse_me && class == s->refuse_me && act == s->refuse_act)
		f->content[0] = s->refuse_res;
	f->msg_type = 0x20U | act;
}

static ssize_t sim_send(int fd, const void *buf, size_t n, int flags)
{
	struct zx201_omci_frame f;

	(void)fd;
	(void)flags;
	assert(n == sizeof(f));
	memcpy(&f, buf, n);
	for (int i = 0; i < 2; i++) {
		if (sl[i].st != 5U || ntohs(f.gem_be) != sl[i].id)
			continue;
		if (sl[i].mute_me && ntohs(f.me_class_be) == sl[i].mute_me)
			break;
		rnd ^= rnd << 13;
		rnd ^= rnd >> 17;
		rnd ^= rnd << 5;
		if (is_bad(&sl[i]) && rnd % 4U)
			break;
		assert(rxn < 64U);
		answer(&sl[i], &f);
		rxq[rxn++] = f;
		break;
	}
	return (ssize_t)n;
}

static ssize_t sim_recv(int fd, void *buf, size_t n, int flags)
{
	(void)fd;
	(void)flags;
	if (!rxn) {
		errno = EAGAIN;
		return -1;
	}
	memcpy(buf, &rxq[0], n);
	memmove(&rxq[0], &rxq[1], --rxn * sizeof(rxq[0]));
	return (ssize_t)n;
}

/* The other files */
void fttr_sync_datapath_sysfs(struct fttr_ctx *c, bool force) { (void)c; (void)force; }
void fttr_flush_onu_datapath(uint8_t onu_id) { (void)onu_id; }
void fttr_schedule_relight(struct fttr_ctx *c, int ms) { (void)c; (void)ms; laser_restarts++; }
double ux3326_sample_burst_rssi_dbm(struct fttr_ctx *c) { (void)c; return -20.0; }
enum fttr_bob_chip ux3326_detect_chip(void) { return 0; }
bool fttr_dt_read_str(const char *p, char *v, size_t l) { (void)p; (void)v; (void)l; return false; }

/* The timers of zte_fttrd.c; true once slave 1 is provisioned */
static bool run(int sec, bool stop)
{
	const int64_t end = now_us + sec * 1000000LL;
	int64_t poll = now_us, prov = now_us;

	while (now_us < end) {
		sim_usleep(10000);
		omci_olt_handle_rx(&ctx);
		if (now_us >= prov) {
			(void)omci_olt_provision_tick(&ctx);
			prov = now_us + 250000;
		}
		if (now_us >= poll) {
			bool ranging = false;

			if (ctx.relight_pending)
				zx201_olt_relight_complete(&ctx);
			(void)zx201_olt_poll_ploam_and_ranging(&ctx);
			for (int i = 0; i < FTTR_MAX_ONUS; i++)
				ranging |= ctx.onus[i].present &&
					   ctx.onus[i].state == ONU_STATE_O4_RANGING;
			poll = now_us + (ranging ? 150000 : 2000000);
		}
		if (stop && ctx.onus[1].present && ctx.onus[1].online &&
		    ctx.onus[1].state == ONU_STATE_OMCI_SYNCED)
			return true;
	}
	return false;
}

static void start(uint8_t loid_mode, unsigned int bad)
{
	const struct fttr_loid_opts lo = {
		.auth = loid_mode == FTTR_LOID_ONLY ? "loid" : NULL
	};

	memset(&ctx, 0, sizeof(ctx));
	memset(sl, 0, sizeof(sl));
	memset(regs, 0, sizeof(regs));
	memset(&win, 0, sizeof(win));
	rxn = 0;
	laser_restarts = 0;
	now_us = 1000000000;
	rnd = 1;
	for (int i = 0; i < 2; i++) {
		sl[i].st = 3;
		memcpy(sl[i].sn, "TEST\0\0\0", 8);
		sl[i].sn[7] = (uint8_t)(i + 1);
		sl[i].sync = 1U;
	}
	assert(!fttr_loid_parse_cfg(&ctx.cfg, &lo));
	assert(ctx.cfg.loid_mode == loid_mode);
	ctx.cfg.enabled = true;
	ctx.cfg.auto_auth = true;
	ctx.bosa.calibrated = true;
	ctx.hw_ready = true;
	ctx.laser_on = true;
	ctx.urx_2x = true;
	ctx.urx_prof = FTTR_URX_STOCK;
	sl[0].here = true;
	run(100, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);
	sl[1].bad = bad;
	sl[1].here = true;
}

static void test_cured(uint8_t mode, bool quiet, int within)
{
	int64_t t0;

	start(mode, 1);
	sl[1].quiet = quiet;
	t0 = now_us;
	assert(run(within, true));
	printf("mode %u%s: in service %lld s after it came up, %u registrations\n", mode,
	       quiet ? ", no BIP errors" : "", (long long)(now_us - t0) / 1000000, sl[1].regs);
	assert(sl[1].regs == 2U && sl[0].regs == 1U && !laser_restarts);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && !ctx.onus[1].reregs);
}

static void test_onu_stats(void)
{
	struct fttr_onu *o = &ctx.onus[0];
	struct zx201_onu_stats s;

	start(FTTR_LOID_LEGACY, 0);
	counters = true;
	cnt_stuck = 0;
	ctx.urx_ind_ok = false;
	assert(zx201_olt_onu_stats(&ctx, 0, &s) == -EOPNOTSUPP);
	ctx.urx_ind_ok = true;
	assert(zx201_olt_onu_stats(&ctx, FTTR_MAX_ONUS, &s) == -EINVAL);
	assert(zx201_olt_onu_stats(&ctx, 5, &s) == -ENOENT);

	for (unsigned int id = 0; id < FTTR_MAX_ONUS; id++) {
		ctx.onus[id].present = ctx.onus[id].online = true;
		ctx.onus[id].onu_id = (uint8_t)id;
		for (uint32_t i = 0; i < 24U; i++)
			cnt_up[id * 24U + i] = (id + 1U) << 16 | i;
		cnt_down[id * 2U] = 1000U + id;
		cnt_down[id * 2U + 1U] = 2000U + id;
		assert(!zx201_olt_onu_stats(&ctx, id, &s));
		assert(s.up_ploam_valid == (id + 1U) << 16 && s.up_ploam_errors % 65536U == 1U);
		assert(s.up_ploam_fifo_full % 65536U == 2U && s.up_fec_error_blocks % 65536U == 5U);
		assert(s.up_fec_error_bits % 65536U == 6U && s.up_fec_corrected_blocks % 65536U == 7U);
		assert(s.up_fec_code_blocks % 65536U == 8U && s.up_gem_bytes % 65536U == 16U);
		assert(s.up_burst_detected == id + 1U && s.up_burst_lost == 12U);
		assert(s.up_bip_errors == ((id + 1U) << 16 | 13U));
		assert(s.up_gem_ogsl == id + 1U && s.up_gem_ocg == 15U);
		assert(s.down_gem_frames == 1000U + id && s.down_payload_bytes == 2000U + id);
		assert(!zx201_olt_onu_stats(&ctx, id, &s) && !s.up_gem_bytes && !s.up_burst_lost);
	}

	/* Shared with the DBA watchdog: neither side loses bursts to the other */
	zx201_onu_burst_tick(&ctx, o, fttr_mono_sec());
	cnt_up[12] = 70U << 16 | 3U;
	zx201_onu_burst_tick(&ctx, o, fttr_mono_sec());
	assert(o->burst_valid && o->burst_det_delta == 70U && o->burst_lost_delta == 3U);
	cnt_up[12] = 5U << 16 | 1U;
	assert(!zx201_olt_onu_stats(&ctx, 0, &s) && s.up_burst_detected == 75U && s.up_burst_lost == 4U);
	zx201_onu_burst_tick(&ctx, o, fttr_mono_sec());
	assert(o->burst_det_delta == 5U && o->burst_lost_delta == 1U);
	/* The drift monitor takes nothing from either */
	cnt_up[12] = 6U << 16 | 2U;
	cnt_up[13] = 4U;
	zx201_drift_dump(&ctx, o, 0, 0);
	zx201_onu_burst_tick(&ctx, o, fttr_mono_sec());
	assert(o->burst_det_delta == 6U && o->burst_lost_delta == 2U);
	assert(!zx201_olt_onu_stats(&ctx, 0, &s) && s.up_burst_detected == 6U);
	assert(s.up_burst_lost == 2U && s.up_bip_errors == 4U);

	/* What ranging left behind does not count */
	cnt_up[12] = 9U << 16 | 2U;
	cnt_up[13] = 3U;
	zx201_onu_burst_reset(&ctx, o);
	assert(!o->burst_det_pend && !o->burst_lost_pend && !o->burst_det_o5);
	assert(!zx201_olt_onu_stats(&ctx, 0, &s));
	assert(!s.up_burst_detected && !s.up_burst_lost && !s.up_bip_errors);

	/* Any read that does not complete fails the call */
	for (unsigned int n = 1; n <= 13U; n++) {
		cnt_reads = 0;
		cnt_stuck = n;
		memset(&s, 0x55, sizeof(s));
		assert(zx201_olt_onu_stats(&ctx, 0, &s) == -EIO && cnt_reads == n);
		assert(s.up_ploam_valid == 0x55555555U);
	}
	counters = false;
	printf("onu_stats: %u slaves\n", FTTR_MAX_ONUS);
}

/* Never gets better: FTTR_REREG_MAX tries, the other one is left alone */
static void test_cap(void)
{
	start(FTTR_LOID_LEGACY, 1000);
	assert(!run(3600, true));
	printf("never cured: %u registrations in an hour, %u asked for\n",
	       sl[1].regs, ctx.onus[1].reregs);
	assert(ctx.onus[1].reregs == FTTR_REREG_MAX);
	assert(sl[0].regs == 1U && !laser_restarts);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);
}

/*
 * Its own answers all get through; it only never answers one request the
 * service depends on, and stays in O5 with the service open. Not this case,
 * whatever the receiver counts for the other slave.
 */
static void test_mute_me(int noise)
{
	start(FTTR_LOID_LEGACY, 0);
	sl[1].mute_me = 266;
	run(3, false);
	assert(sl[1].st == 5U);
	sl[0].noisy = true;
	assert(!run(noise, true));
	sl[0].noisy = false;
	assert(!run(3600 - noise, true));
	printf("ME unanswered, %d s of errors from the other slave: %u registration(s), %u run(s) timed out\n",
	       noise, sl[1].regs, ctx.onus[1].omci_timeouts);
	assert(ctx.onus[1].omci_timeouts >= FTTR_REREG_TIMEOUTS);
	assert(sl[1].regs == 1U && sl[0].regs == 1U && !laser_restarts);
}

/* Answers were lost while it was in service, but no longer when its runs fail */
static void test_loss_over(void)
{
	start(FTTR_LOID_LEGACY, 0);
	assert(run(60, true));
	sl[1].bad = 1;
	run(60, false);
	assert(ctx.onus[1].online && ctx.onus[1].omci_loss >= FTTR_REREG_LOSS);
	sl[1].bad = 0;
	run(60, false);
	assert(!ctx.onus[1].omci_loss);
	sl[1].mute_me = 266;
	sl[1].sync = 0;
	run(3600, false);
	assert(ctx.onus[1].state == ONU_STATE_O5_OPERATION);
	assert(ctx.onus[1].omci_timeouts >= FTTR_REREG_TIMEOUTS);
	assert(sl[1].regs == 1U && sl[0].regs == 1U && !laser_restarts);
}

/* A slave that never counts its MIB data sync: provisioned once, unless its
 * GEM port is gone. That one is provisioned again, but not for ever.
 */
static void test_no_sync_count(void)
{
	start(FTTR_LOID_LEGACY, 0);
	sl[1].sync = 0;
	run(600, false);
	assert(ctx.onus[1].state == ONU_STATE_OMCI_SYNCED && sl[1].resets == 1U);
	assert(ctx.onus[1].mib_zero_logged && !ctx.onus[1].prov_tries);
	sl[1].gem_res = 2;		/* not supported: says nothing */
	run(600, false);
	assert(sl[1].resets == 1U);
	sl[1].gem_res = 5;		/* unknown instance */
	for (int i = 0; i < 600 && sl[1].resets == 1U; i++)
		run(1, false);
	assert(sl[1].resets == 2U);
	sl[1].gem_res = 0;
	run(600, false);
	assert(ctx.onus[1].state == ONU_STATE_OMCI_SYNCED && sl[1].resets == 2U);
	sl[1].gem_res = 5;
	run(3600, false);
	assert(sl[1].resets == 2U + FTTR_OMCI_MAX_TRIES);
	/* One that does count is still repaired at once */
	sl[1].gem_res = 0;
	sl[1].sync = 1;
	run(60, false);
	sl[1].sync = 0;
	run(10, false);
	assert(sl[1].resets == 3U + FTTR_OMCI_MAX_TRIES);
	assert(sl[1].regs == 1U && sl[0].regs == 1U && sl[0].resets == 1U && !laser_restarts);
	printf("no MIB data sync count: passed\n");
}

/* What counts as a timed-out run of the LOID check */
static void test_auth_timeouts(void)
{
	struct fttr_onu *o = &ctx.onus[1];

	/* LOID ME given: a refusal is an answer */
	start(FTTR_LOID_ONLY, 0);
	ctx.cfg.loid_me = FTTR_LOID_ME_ITU;
	run(120, false);
	assert(o->online && o->auth_state == FTTR_AUTH_REJECTED && !o->omci_timeouts);
	sl[1].mute_me = fttr_loid_me_class(FTTR_LOID_ME_ITU);
	run(1200, false);
	assert(o->auth_state == FTTR_AUTH_REJECTED && o->omci_timeouts >= FTTR_REREG_TIMEOUTS);
	assert(!o->omci_loss && sl[1].regs == 1U);
}

static void test_due(void)
{
	const struct fttr_onu due = {
		.state = ONU_STATE_O5_OPERATION, .omci_loss = FTTR_REREG_LOSS,
		.omci_timeouts = FTTR_REREG_TIMEOUTS
	};
	struct fttr_onu o = due;

	assert(fttr_rereg_due(&o, 1000));
	o.state = ONU_STATE_OMCI_SYNCED;
	assert(!fttr_rereg_due(&o, 1000));
	o = due;
	o.prov_phase = 1;
	assert(!fttr_rereg_due(&o, 1000));
	/* No answer lost, or too few runs timed out: not this case */
	o = due;
	o.omci_loss--;
	assert(!fttr_rereg_due(&o, 1000));
	o = due;
	o.omci_timeouts--;
	assert(!fttr_rereg_due(&o, 1000));
	o = due;
	o.rate = FTTR_RATE_SYM;
	assert(!fttr_rereg_due(&o, 1000));
	/* 60, 120, 240, 480 s apart, then no more */
	o = due;
	o.rereg_mono = 1000;
	for (o.reregs = 1; o.reregs < FTTR_REREG_MAX; o.reregs++) {
		assert(!fttr_rereg_due(&o, 1000 + (60LL << (o.reregs - 1)) - 1));
		assert(fttr_rereg_due(&o, 1000 + (60LL << (o.reregs - 1))));
	}
	assert(!fttr_rereg_due(&o, 1000000));
}

/* The daemon start, the laser on; slaves come afterwards */
static void hw_start(bool native, uint8_t urx_profile, uint8_t dba_mode)
{
	const struct fttr_loid_opts lo = { .auth = NULL };

	memset(&ctx, 0, sizeof(ctx));
	memset(sl, 0, sizeof(sl));
	memset(regs, 0, sizeof(regs));
	memset(bwm, 0, sizeof(bwm));
	memset(&win, 0, sizeof(win));
	memset(windows, 0, sizeof(windows));
	memset(tcont, 0, sizeof(tcont));
	memset(ebl, 0, sizeof(ebl));
	unlink(ZX201_DBA_SAVE);
	unlink(ZX201_DBA_GUARD);
	unlink(ZX201_URX_SAVE);
	rxn = 0;
	laser_restarts = 0;
	frames_us = sop = bip = drift = 0;
	now_us = 1000000000;
	rnd = 1;
	for (int i = 0; i < 2; i++) {
		sl[i].st = 3;
		memcpy(sl[i].sn, "TEST\0\0\0", 8);
		sl[i].sn[7] = (uint8_t)(i + 1);
		sl[i].sync = 1U;
	}
	regs[ZX201_REG_PON_SERDES_RATE] = native ? 0x62002200U : 0x60002200U;
	regs[ZX201_REG_GREG_XGPON_SEL] = 0x02000254U;
	regs[ZX201_REG_URX_PON_201] = 0x07f907ffU;
	regs[ZX201_REG_DBA_SYM_GPON_CFG] = 3U;
	regs[0x0600d0] = 0x00010203U;	/* a probe register of the read path check */
	ctx.periph_fd = -1;
	ctx.omci_sock = 5;
	ctx.rogue_slot = -1;
	assert(!fttr_loid_parse_cfg(&ctx.cfg, &lo));
	ctx.cfg.enabled = true;
	ctx.cfg.auto_auth = true;
	ctx.cfg.urx_profile = urx_profile;
	ctx.cfg.dba_mode = dba_mode;
	ctx.cfg.drift_mode = FTTR_DRIFT_AUTO;
	ctx.cfg.drift_limit = FTTR_DRIFT_LIMIT;
	ctx.cfg.drift_interval_ms = FTTR_DRIFT_INTERVAL_MS;
	ctx.bosa.calibrated = true;
	ctx.cfg.gpon_sym = want_sym;
	ctx.cfg.t3_ranged = want_t3;
	assert(zx201_olt_hw_init(&ctx) == 0);
	assert(ctx.urx_2x == !native && ctx.urx_ind_ok);
	assert(ctx.dba_hw == (dba_mode == FTTR_DBA_HW || (dba_mode == FTTR_DBA_AUTO && !native)));
	assert(zx201_olt_set_laser(&ctx, true) == 0);
}

/* The daemon start with a 2x or a native SerDes, then one slave up to O5 */
static uint16_t up_one(bool native, uint8_t urx_profile, uint8_t dba_mode, uint8_t t3_ranged)
{
	want_t3 = t3_ranged;
	hw_start(native, urx_profile, dba_mode);
	want_t3 = 0;
	sl[0].here = true;
	run(100, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && !laser_restarts);
	return ebl[ctx.onus[0].onu_id];
}

static void test_receiver(void)
{
	/* Native: the values tested on a G7615V2, static map, 0x77 throughout */
	assert(up_one(true, FTTR_URX_AUTO, FTTR_DBA_AUTO, 0) == 0x7777U);
	assert(regs[ZX201_REG_URX_RXCFG] == 0x000010eeU);
	assert(regs[ZX201_REG_GREG_XGPON_SEL] == 0x02000e54U);
	assert(regs[ZX201_REG_URX_WIN_CFG] == 0x3f173019U);
	assert(regs[ZX201_REG_URX_OPT_RSTCFG] == 0x000d0034U);
	assert(regs[ZX201_REG_URX_BCDR_RSTCFG] == 0x0000142fU);
	assert(regs[ZX201_REG_URX_PONRST] == 0x142ca637U);
	assert(regs[ZX201_REG_URX_PON_201] == 0x07fd07ffU);
	assert(regs[ZX201_REG_OPT_CTRL_CFG] == 0x08U);
	assert(ctx.dba_reason == FTTR_DBA_R_NATIVE && ctx.onus[0].t3_ranged == FTTR_T3_NATIVE);
	assert(up_one(true, FTTR_URX_AUTO, FTTR_DBA_AUTO, 0x20U) == 0x7720U);
	/* 'legacy' changes nothing else for the native receiver */
	assert(up_one(true, FTTR_URX_LEGACY, FTTR_DBA_AUTO, 0) == 0x7777U);
	assert(regs[ZX201_REG_OPT_CTRL_CFG] == 0x0bU && regs[ZX201_REG_URX_PONRST] == 0x142ca637U);
	/* Hardware DBA when asked for: its gap is smaller */
	assert(up_one(true, FTTR_URX_AUTO, FTTR_DBA_HW, 0) == (0x7700U | FTTR_T3_RANGED_MAX_HW));

	/* 2x, legacy receiver setup: DBA auto is the hardware one, the
	 * preamble override does not count
	 */
	assert(up_one(false, FTTR_URX_LEGACY, FTTR_DBA_AUTO, 0x20U) == 0x2820U);
	assert(ctx.urx_prof == FTTR_URX_LEGACY && regs[ZX201_REG_URX_RXCFG] == 0x000010eeU);
	assert(regs[ZX201_REG_OPT_CTRL_CFG] == 0x0bU);
	assert(up_one(false, FTTR_URX_LEGACY, FTTR_DBA_STATIC, 0) == 0x2820U);
	assert(ctx.dba_reason == FTTR_DBA_R_CONFIG);
	assert(up_one(false, FTTR_URX_STOCK, FTTR_DBA_HW, 0) == 0x7711U);
	assert(ctx.urx_prof == FTTR_URX_STOCK && regs[ZX201_REG_URX_RXCFG] == 0x0000010cU);
	assert(regs[ZX201_REG_OPT_CTRL_CFG] == 0x08U);
}

/* A restart of the daemon on a mini-OLT that keeps its registers */
static void hw_again(uint8_t urx_profile)
{
	ctx.cfg.urx_profile = urx_profile;
	memset(ctx.onus, 0, sizeof(ctx.onus));
	nwlog = 0;
	wlog_on = true;
	assert(zx201_olt_hw_init(&ctx) == 0);
	wlog_on = false;
}

/* Position of the only write of reg, its value checked */
static unsigned int wrote(uint32_t reg, uint32_t val)
{
	unsigned int at = nwlog, n = 0;

	for (unsigned int i = 0; i < nwlog; i++) {
		if (wlog[i].reg != reg)
			continue;
		at = i;
		n++;
	}
	assert(n == 1U && wlog[at].val == val);
	return at;
}

/* What the receiver of a native board has after the start */
static const uint32_t urx_regs[] = {
	ZX201_REG_OPT_CTRL_CFG, ZX201_REG_GREG_XGPON_SEL, ZX201_REG_URX_HUNT_TIME,
	ZX201_REG_URX_TRDIS, ZX201_REG_URX_RXCFG, ZX201_REG_URX_ALARMCFG,
	ZX201_REG_URX_DEL_CFG0, ZX201_REG_URX_WIN_CFG, ZX201_REG_URX_PONRST,
	ZX201_REG_URX_PLM_CRC_FIL_EN, ZX201_REG_URX_PON_201, ZX201_REG_URX_NBCDR,
	ZX201_REG_URX_OPT_RSTCFG, ZX201_REG_URX_BCDR_RSTCFG, ZX201_REG_URX_BCDR_SETCFG,
	ZX201_REG_URX_AES_SM4, ZX201_REG_URX_DEL_CFG1, ZX201_REG_DBA_PLO_BYTE_G,
	ZX201_REG_DBA_PLO_BYTE_G2, ZX201_REG_RSSI_TRIG,
};
#define N_URX	(sizeof(urx_regs) / sizeof(urx_regs[0]))

static void urx_dump(uint32_t v[N_URX])
{
	for (size_t i = 0; i < N_URX; i++)
		v[i] = regs[urx_regs[i]];
}

/* After a reset, with the reset values of the stock register table */
static void chip_reset(void)
{
	memset(regs, 0, 0x60000U * sizeof(regs[0]));
	regs[ZX201_REG_GREG_XGPON_SEL] = 0x02000254U;
	regs[ZX201_REG_URX_WIN_CFG] = kept(ZX201_REG_URX_WIN_CFG, 0x1f0f1f0fU);
	regs[ZX201_REG_URX_PONRST] = 0x9622a327U;
}

/* urx_profile stock on the native receiver of a chip with ID 0xffffffff */
static void test_native_stock(void)
{
	/* Drv_G_LinkCfgSet, miniolt-pontype '0', chip type 0xffff */
	static const struct { uint32_t reg, val; } order[] = {
		{ ZX201_REG_URX_TRDIS, 2U }, { ZX201_REG_URX_DEL_CFG0, 0x2fab5983U },
		{ ZX201_REG_URX_ALARMCFG, 0x344U }, { ZX201_REG_URX_PLM_CRC_FIL_EN, 1U },
		{ ZX201_REG_URX_RXCFG, 0x10cU }, { ZX201_REG_URX_NBCDR, 0x10400U },
		{ ZX201_REG_URX_WIN_CFG, 0x00041f1bU }, { ZX201_REG_URX_PONRST, 0xa62c9937U },
		{ ZX201_REG_RSSI_TRIG, 1U << 30 }, { ZX201_REG_URX_HUNT_TIME, 0x7f80U },
		{ ZX201_REG_GREG_XGPON_SEL, 0x02000354U },
		{ ZX201_REG_DBA_PLO_BYTE_G, 0x31013100U },
	};
	static const uint32_t untouched[] = {
		ZX201_REG_URX_OPT_RSTCFG, ZX201_REG_URX_BCDR_RSTCFG, ZX201_REG_URX_BCDR_SETCFG,
		ZX201_REG_URX_PON_201, ZX201_REG_URX_AES_SM4, ZX201_REG_URX_DEL_CFG1,
		ZX201_REG_DBA_PLO_BYTE_G2,
	};
	uint32_t auto_v[N_URX], v[N_URX];
	unsigned int last = 0;

	/* auto on such a chip: as on any other native one */
	assert(up_one(true, FTTR_URX_AUTO, FTTR_DBA_STATIC, 0) == 0x7777U);
	urx_dump(auto_v);
	sim_chip = 0xffffffffU;
	for (size_t i = 0; i < N_URX; i++)
		auto_v[i] = kept(urx_regs[i], auto_v[i]);
	assert(up_one(true, FTTR_URX_AUTO, FTTR_DBA_STATIC, 0) == 0x7777U);
	urx_dump(v);
	assert(!memcmp(v, auto_v, sizeof(v)) && ctx.urx_prof == FTTR_URX_AUTO);
	assert(access(ZX201_URX_SAVE, F_OK) != 0);

	assert(up_one(true, FTTR_URX_STOCK, FTTR_DBA_STATIC, 0) == 0x7711U);
	assert(ebl[0xff] == 0x7711U && ctx.urx_prof == FTTR_URX_STOCK);
	/* Set by hand it stays what was asked for */
	assert(up_one(true, FTTR_URX_STOCK, FTTR_DBA_STATIC, 0x77U) == 0x7777U);
	assert(up_one(true, FTTR_URX_STOCK, FTTR_DBA_HW, 0) == 0x7711U);

	/* The writes of a start on a clean chip */
	hw_start(true, FTTR_URX_AUTO, FTTR_DBA_STATIC);
	chip_reset();
	hw_again(FTTR_URX_STOCK);
	for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
		const unsigned int at = wrote(order[i].reg, order[i].val);

		assert(at > last);
		last = at;
	}
	(void)wrote(ZX201_REG_OPT_CTRL_CFG, 0x08U);
	for (size_t i = 0; i < sizeof(untouched) / sizeof(untouched[0]); i++)
		for (unsigned int k = 0; k < nwlog; k++)
			assert(wlog[k].reg != untouched[i]);
	/* Upstream_Overhead with the delimiter and byte 7, sent before the
	 * burst lengths 119 and 17
	 */
	last = 0;
	for (unsigned int k = 0; k + 2U < nwlog; k++) {
		if (wlog[k].reg != ZX201_REG_PLOAMD_DATA0)
			continue;
		if (++last == 1U)
			assert(wlog[k].val == 0xff012000U && wlog[k + 1U].val == 0x00aaab59U &&
			       wlog[k + 2U].val == 0x83200000U);
		else
			assert(wlog[k].val == 0xff147711U);
	}
	assert(last == 2U && access(ZX201_URX_SAVE, F_OK) == 0);
	assert(!strcmp(zx201_native_profile(&ctx), "stock"));

	/* Back to auto without a reset: as if stock had never been there */
	hw_again(FTTR_URX_STOCK);
	hw_again(FTTR_URX_AUTO);
	assert(access(ZX201_URX_SAVE, F_OK) != 0);
	urx_dump(v);
	hw_start(true, FTTR_URX_AUTO, FTTR_DBA_STATIC);
	chip_reset();
	hw_again(FTTR_URX_AUTO);
	urx_dump(auto_v);
	assert(!memcmp(v, auto_v, sizeof(v)));
	/* Stock after auto without a reset is not all stock, and says so */
	for (int i = 0; i < 2; i++) {
		hw_again(FTTR_URX_STOCK);
		assert(ctx.urx_mixed && strcmp(zx201_native_profile(&ctx), "stock"));
	}
	/* One of the two registers is enough, and legacy counts as well */
	for (int i = 0; i < 2; i++) {
		hw_again(FTTR_URX_LEGACY);
		assert(regs[ZX201_REG_URX_WIN_CFG] == 0x00173019U);
		regs[i ? ZX201_REG_URX_WIN_CFG : ZX201_REG_URX_PONRST] = 0U;
		hw_again(FTTR_URX_STOCK);
		assert(ctx.urx_mixed);
	}
	/* A reboot that leaves the chip alone: still told */
	hw_again(FTTR_URX_AUTO);
	unlink(ZX201_URX_SAVE);
	hw_again(FTTR_URX_STOCK);
	assert(ctx.urx_mixed);
	/* A power cycle: clean stock again */
	unlink(ZX201_URX_SAVE);
	chip_reset();
	for (int i = 0; i < 2; i++) {
		hw_again(FTTR_URX_STOCK);
		assert(!ctx.urx_mixed && !strcmp(zx201_native_profile(&ctx), "stock"));
	}
	hw_again(FTTR_URX_LEGACY);
	assert(!strcmp(zx201_native_profile(&ctx), "legacy"));
	assert(regs[ZX201_REG_OPT_CTRL_CFG] == 0x0bU && regs[ZX201_REG_URX_NBCDR] == 0U);

	/* PLOAMu with a CRC error stay out of the FIFO: taken from the counter */
	hw_start(true, FTTR_URX_STOCK, FTTR_DBA_STATIC);
	run(20, false);
	assert(!laser_restarts);

	/* Another chip ID, or a 2x receiver: not this setup */
	sim_chip = 0x201d0000U;
	assert(up_one(true, FTTR_URX_STOCK, FTTR_DBA_STATIC, 0) == 0x7777U);
	assert(ctx.urx_prof == FTTR_URX_AUTO && regs[ZX201_REG_URX_PONRST] == 0x142ca637U);
	sim_chip = 0xffffffffU;
	hw_start(false, FTTR_URX_STOCK, FTTR_DBA_STATIC);
	assert(ctx.urx_prof == FTTR_URX_STOCK && regs[ZX201_REG_URX_WIN_CFG] == 0x001d211dU);
	assert(access(ZX201_URX_SAVE, F_OK) != 0);
	sim_chip = 0x201d0000U;
	printf("native stock receiver setup: passed\n");
}

/* From now on slave i has a bad lock, for so many laser restarts */
static void bad_lock(int i, unsigned int locks, unsigned int err, unsigned int lose)
{
	sl[i].locks = laser_restarts + locks;
	sl[i].err = err;
	sl[i].lose = lose;
}

static void native_up(int n, uint8_t dba_mode, bool relock)
{
	hw_start(true, FTTR_URX_AUTO, dba_mode);
	ctx.cfg.native_relock = relock;
	for (int i = 0; i < n; i++) {
		sl[i].here = true;
		run(60, false);
		assert(ctx.onus[i].state == ONU_STATE_OMCI_SYNCED);
	}
	assert(!laser_restarts);
}

/* Restarts within a time for one kind of errors on the last of n slaves */
static uint32_t relocks(int n, unsigned int err, unsigned int lose, int sec)
{
	native_up(n, FTTR_DBA_STATIC, true);
	bad_lock(n - 1, 1000, err, lose);
	run(sec, false);
	for (int i = 0; i < n; i++)
		assert(ctx.onus[i].state == ONU_STATE_OMCI_SYNCED);
	assert(ctx.native_relock_total == laser_restarts && !ctx.relocks);
	return laser_restarts;
}

static void test_native_relock(void)
{
	struct zx201_onu_stats st;

	/* Off, and with the hardware DBA: every burst bad, nothing happens */
	native_up(2, FTTR_DBA_STATIC, false);
	bad_lock(1, 1000, 1, 0);
	run(600, false);
	assert(!laser_restarts && sl[0].regs == 1U && sl[1].regs == 1U);
	assert(!zx201_native_relock_active(&ctx));
	native_up(2, FTTR_DBA_HW, true);
	bad_lock(1, 1000, 1, 0);
	run(600, false);
	assert(!laser_restarts && !zx201_native_relock_active(&ctx));

	/* The same error rate by bytes: a slave alone has bursts twice as long */
	native_up(2, FTTR_DBA_STATIC, true);
	assert(ctx.onus[0].grant_bytes == 9474U && ctx.onus[1].grant_bytes == 9474U);
	assert(relocks(2, 17, 0, 600) == 0U);
	assert(relocks(2, 16, 0, 300) == FTTR_NATIVE_RELOCKS);
	assert(relocks(1, 9, 0, 600) == 0U);
	assert(ctx.onus[0].grant_bytes == 19092U);
	assert(relocks(1, 7, 0, 300) == FTTR_NATIVE_RELOCKS);
	/* Lost bursts do not depend on the length */
	assert(relocks(2, 0, 18, 600) == 0U && relocks(1, 0, 18, 600) == 0U);
	assert(relocks(2, 0, 12, 300) == FTTR_NATIVE_RELOCKS);
	assert(relocks(1, 0, 12, 300) == FTTR_NATIVE_RELOCKS);

	/* One that would be bad for two slaves and is not for one: nor while
	 * the other one leaves
	 */
	native_up(2, FTTR_DBA_STATIC, true);
	bad_lock(1, 1000, 17, 0);
	run(21, false);
	sl[0].here = false;
	sl[0].st = 0;
	for (int i = 0; i < 300 && ctx.onus[0].online; i++)
		run(1, false);
	sl[1].err = 9;
	run(300, false);
	assert(!ctx.onus[0].online && !laser_restarts && ctx.onus[1].grant_bytes == 19092U);

	/* Cured by the first one; the count is renewed after an hour */
	native_up(2, FTTR_DBA_STATIC, true);
	bad_lock(1, 1, 4, 0);
	run(60, false);
	assert(laser_restarts == 1U && ctx.native_relocks == 1U);
	assert(sl[0].regs == 2U && sl[1].regs == 2U);
	run(3500, false);
	assert(ctx.native_relocks == 1U);
	run(200, false);
	assert(!ctx.native_relocks && ctx.native_relock_total == 1U && laser_restarts == 1U);

	/* Never good: three, then no more, but again after a fresh laser start */
	assert(relocks(2, 5, 0, 8000) == FTTR_NATIVE_RELOCKS);
	assert(sl[0].regs == 1U + FTTR_NATIVE_RELOCKS);
	zx201_olt_relock_reset(&ctx);
	run(100, false);
	assert(laser_restarts > FTTR_NATIVE_RELOCKS);

	/* onu_stats still has everything the watch read */
	native_up(2, FTTR_DBA_STATIC, true);
	assert(!zx201_olt_onu_stats(&ctx, 1, &st));
	bad_lock(1, 1, 32, 0);
	run(1000, false);
	assert(!zx201_olt_onu_stats(&ctx, 1, &st));
	assert(st.up_bip_errors >= 240000U && st.up_bip_errors <= 260000U && !laser_restarts);

	/* Never on a 2x receiver */
	hw_start(false, FTTR_URX_AUTO, FTTR_DBA_STATIC);
	ctx.cfg.native_relock = true;
	assert(!zx201_native_relock_active(&ctx));
	printf("native_relock: passed\n");
}

/* One slave provisioned with omci_veip_only and its requests kept in sl[0] */
static void veip_run(uint8_t mode, bool mgmt, uint16_t refuse, uint8_t act, uint8_t res,
		     uint16_t mute, bool zwrt)
{
	hw_start(true, FTTR_URX_AUTO, FTTR_DBA_STATIC);
	ctx.cfg.omci_veip_only = mode;
	ctx.cfg.mgmt_enabled = mgmt;
	ctx.cfg.mgmt_vid = FTTR_MGMT_VID_DEF;
	sl[0].mib = true;
	sl[0].zwrt = zwrt;
	sl[0].refuse_me = refuse;
	sl[0].refuse_act = act;
	sl[0].refuse_res = res;
	sl[0].mute_me = mute;
	sl[0].here = true;
	run(100, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && sl[0].resets == 1U);
	assert(ctx.onus[0].omci_uni_cnt == 2U && ctx.onus[0].omci_has_veip);
	assert(!ctx.onus[0].omci_timeouts);
}

static bool is_req(const struct zx201_omci_frame *f, uint8_t act, uint16_t me, uint16_t inst,
		   const char *content, size_t n)
{
	uint8_t c[32] = { 0 };

	memcpy(c, content, n);
	return (f->msg_type & 0x1fU) == act && ntohs(f->me_class_be) == me &&
	       ntohs(f->me_inst_be) == inst && !memcmp(f->content, c, 32);
}
#define REQ(f, act, me, inst, c)	is_req(f, act, me, inst, c, sizeof(c) - 1U)

static bool same_req(const struct zx201_omci_frame *a, const struct zx201_omci_frame *b)
{
	return a->msg_type == b->msg_type && a->me_class_be == b->me_class_be &&
	       a->me_inst_be == b->me_inst_be && !memcmp(a->content, b->content, 32);
}

/* The requests that differ from those of omci_veip_only 0: LAN bridge ports
 * left out, ME 171 and ME 84 put in; returns how many of the latter
 */
static unsigned int veip_diff(const struct zx201_omci_frame *def, unsigned int ndef, bool lan)
{
	unsigned int d = 0, extra = 0;

	for (unsigned int i = 0; i < sl[0].ngot; i++) {
		const struct zx201_omci_frame *f = &sl[0].got[i];
		const uint16_t me = ntohs(f->me_class_be);

		if (me == 171U || me == 84U) {
			extra++;
			continue;
		}
		while (!lan && d < ndef && ntohs(def[d].me_class_be) == 47U &&
		       (ntohs(def[d].me_inst_be) == 0x2101U || ntohs(def[d].me_inst_be) == 0x2102U))
			d++;
		assert(d < ndef && same_req(f, &def[d]));
		d++;
	}
	assert(d == ndef);
	return extra;
}

static void test_veip_modes(void)
{
	static struct zx201_omci_frame def[96];
	const struct fttr_onu *o = &ctx.onus[0];
	unsigned int ndef, at = 0;

	veip_run(FTTR_VEIP_OFF, false, 0, 0, 0, 0, false);
	assert(omci_olt_veip_mode(o) == FTTR_VEIP_OFF && !o->omci_zwrt_done);
	ndef = sl[0].ngot;
	memcpy(def, sl[0].got, sizeof(def));

	veip_run(FTTR_VEIP_ONLY, false, 0, 0, 0, 0, false);
	assert(omci_olt_veip_mode(o) == FTTR_VEIP_ONLY && veip_diff(def, ndef, false) == 0U);
	assert(o->omci_mgmt_state == FTTR_MGMT_OFF && o->omci_me171 == FTTR_OMCI_NOT_SENT);

	veip_run(FTTR_VEIP_STOCK, true, 0, 0, 0, 0, false);
	assert(omci_olt_veip_mode(o) == FTTR_VEIP_STOCK && veip_diff(def, ndef, false) == 6U);
	assert(!o->omci_me171 && !o->omci_me84 && o->omci_mgmt_state == FTTR_MGMT_STOCK);
	/* As createOntMeAttr / setOntMeAttr of the stock driver have them: right
	 * behind the VEIP bridge port, and behind the ANI one
	 */
	while (!(ntohs(sl[0].got[at].me_class_be) == 47U &&
		 ntohs(sl[0].got[at].me_inst_be) == 0xa101U))
		assert(++at < sl[0].ngot);
	assert(REQ(&sl[0].got[at + 1], 4, 171, 0xf001, "\x00\xa1\x01"));
	assert(REQ(&sl[0].got[at + 2], 8, 171, 0xf001, "\x38\x00\x81\x00\x81\x00\x00"));
	assert(REQ(&sl[0].got[at + 3], 8, 171, 0xf001,
		   "\x04\x00\xf8\x00\x00\x00\xf8\x00\x00\x00\x00\x0f\x00\x00\x00\x0f\x00\x00"));
	assert(REQ(&sl[0].got[at + 4], 8, 171, 0xf001,
		   "\x04\x00\xf8\x00\x00\x00\xe8\x00\x00\x00\x00\x0f\x00\x00\x00\x0f\x00\x00"));
	assert(REQ(&sl[0].got[at + 5], 8, 171, 0xf001,
		   "\x04\x00\xe8\x00\x00\x00\xe8\x00\x00\x00\x00\x0f\x00\x00\x00\x0f\x00\x00"));
	while (!(ntohs(sl[0].got[at].me_class_be) == 47U &&
		 ntohs(sl[0].got[at].me_inst_be) == 0x0101U))
		assert(++at < sl[0].ngot);
	assert(REQ(&sl[0].got[at + 1], 4, 84, 0x0101, ""));

	/* Refused or unanswered: the run goes on, without what depends on it */
	veip_run(FTTR_VEIP_STOCK, false, 171, 4, 4, 0, false);
	assert(veip_diff(def, ndef, false) == 2U && o->omci_me171 == 4U && !o->omci_me84);
	veip_run(FTTR_VEIP_STOCK, false, 171, 8, 3, 0, false);
	assert(veip_diff(def, ndef, false) == 6U && o->omci_me171 == 3U && !o->omci_me84);
	veip_run(FTTR_VEIP_STOCK, false, 171, 4, 7, 0, false);
	assert(veip_diff(def, ndef, false) == 6U && !o->omci_me171);
	veip_run(FTTR_VEIP_STOCK, false, 84, 4, 6, 0, false);
	assert(veip_diff(def, ndef, false) == 6U && !o->omci_me171 && o->omci_me84 == 6U);
	veip_run(FTTR_VEIP_STOCK, false, 0, 0, 0, 171, false);
	assert(veip_diff(def, ndef, false) == 1U && o->omci_me171 == FTTR_OMCI_NO_ANSWER);
	veip_run(FTTR_VEIP_STOCK, true, 0, 0, 0, 84, false);
	assert(veip_diff(def, ndef, false) == 5U && o->omci_me84 == FTTR_OMCI_NO_ANSWER);
	/* A stock slave that ignores the probe */
	veip_run(FTTR_VEIP_STOCK, true, 0, 0, 0, FTTR_ZWRT_ME, false);
	assert(veip_diff(def, ndef, false) == 6U && o->omci_mgmt_state == FTTR_MGMT_STOCK);

	/* A ZWRT slave keeps its model, also when it misses a later probe */
	veip_run(FTTR_VEIP_STOCK, false, 0, 0, 0, 0, true);
	assert(omci_olt_veip_mode(o) == FTTR_VEIP_OFF && veip_diff(def, ndef, true) == 0U);
	sl[0].mute_me = FTTR_ZWRT_ME;
	sl[0].ngot = 0;
	assert(!omci_olt_provision_onu(&ctx, &ctx.onus[0]));
	run(60, false);
	assert(o->state == ONU_STATE_OMCI_SYNCED && !o->omci_is_zwrt);
	assert(omci_olt_veip_mode(o) == FTTR_VEIP_OFF && veip_diff(def, ndef, true) == 0U);

	/* Without a VEIP the LAN ports are all the slave has */
	hw_start(true, FTTR_URX_AUTO, FTTR_DBA_STATIC);
	ctx.cfg.omci_veip_only = FTTR_VEIP_STOCK;
	sl[0].here = true;
	run(100, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && !ctx.onus[0].omci_has_veip);
	assert(omci_olt_veip_mode(o) == FTTR_VEIP_OFF && !o->omci_zwrt_done);

	/* Changed at run time: a new MIB, the laser stays on */
	veip_run(FTTR_VEIP_OFF, true, 0, 0, 0, 0, false);
	sl[0].ngot = 0;
	omci_olt_veip_changed(&ctx);
	run(10, false);
	assert(sl[0].resets == 1U);
	ctx.cfg.omci_veip_only = FTTR_VEIP_ONLY;
	omci_olt_veip_changed(&ctx);
	run(30, false);
	assert(o->state == ONU_STATE_OMCI_SYNCED && sl[0].resets == 2U && sl[0].regs == 1U);
	assert(!laser_restarts && omci_olt_veip_mode(o) == FTTR_VEIP_ONLY);
	printf("omci_veip_only: passed\n");
}

/* The receiver setup that goes with gpon_sym */
static void test_sym_setup(void)
{
	want_sym = true;
	hw_start(false, FTTR_URX_LEGACY, FTTR_DBA_STATIC);
	assert(ctx.sym && ctx.urx_prof == FTTR_URX_STOCK);
	assert(regs[ZX201_REG_OPT_CTRL_CFG] == 0x08U);
	assert(regs[ZX201_REG_GREG_XGPON_SEL] == 0x00000f54U);
	assert(regs[ZX201_REG_URX_RXCFG] == 0x0000010cU);
	assert(regs[ZX201_REG_DBA_PLO_BYTE_G] == 0x31013100U);
	assert(regs[ZX201_REG_DBA_PLO_BYTE_G2] == 0x51014200U);
	run(20, false);
	assert(windows[0] && windows[1]);
	hw_start(true, FTTR_URX_AUTO, FTTR_DBA_STATIC);
	assert(!ctx.sym);
	run(20, false);
	assert(windows[0] && !windows[1]);
	want_sym = false;
	hw_start(false, FTTR_URX_AUTO, FTTR_DBA_STATIC);
	assert(!ctx.sym && ctx.urx_prof == FTTR_URX_STOCK);
	run(20, false);
	assert(windows[0] && !windows[1]);
}

/* The entries of the T-CONT table by rate, without the mini-OLT */
static uint32_t field(const uint32_t *w, unsigned int hi, unsigned int lo)
{
	uint32_t v = 0;

	for (unsigned int b = hi + 1U; b-- > lo;)
		v = v << 1 | (w[b / 32U] >> b % 32U & 1U);
	return v;
}

static void check_tcont(const uint32_t *w, bool data, bool sym, uint32_t ass, uint32_t bmax)
{
	assert(field(w, 68, 68) == sym);			/* rate_mode */
	/* OMCC: 44 units at both rates; 100000 B/s is 50 or 25 units, at least 44 */
	assert(field(w, 19, 0) == (data && !sym ? 50U : 44U));	/* fix */
	assert(field(w, 39, 20) == (data ? ass : 0U));
	assert(field(w, 59, 40) == (data ? bmax : 44U));
}

static void test_dba_rates(void)
{
	/* gpon only, sym only, mixed both ways */
	static const uint8_t rate[4][2] = { { 0, 0 }, { 1, 1 }, { 0, 1 }, { 1, 0 } };

	for (int c = 0; c < 4; c++) {
		const struct fttr_dba_in in[2] = {
			{ .onu_id = 0, .rate = rate[c][0], .data = true },
			{ .onu_id = 1, .rate = rate[c][1], .data = true },
		};
		struct fttr_dba_table t;

		fttr_dba_build(in, 2, 0, 0, &t);
		assert(t.n == 4U && t.gap_head == 0U && t.new_head == 0x100U && !t.ass_scaled);
		for (int i = 0; i < 2; i++) {
			const bool sym = rate[c][i];

			assert(t.e[2 * i].alloc == i && t.e[2 * i + 1].alloc == 0x100 + i);
			check_tcont(t.e[2 * i].w, false, sym, 0, 0);
			/* 200000 B/s and 1230 Mb/s in 2000 B/s, or 2460 Mb/s in 4000 B/s */
			check_tcont(t.e[2 * i + 1].w, true, sym, sym ? 50U : 100U, 76875U);
			/* The same share of the time */
			assert(t.e[2 * i + 1].weight >= 1022U);
		}
		/* 100 Mb/s assured, 1000 Mb/s at most for each: half the units at 2.488G */
		fttr_dba_build(in, 2, 100, 1000, &t);
		for (int i = 0; i < 2; i++)
			check_tcont(t.e[2 * i + 1].w, true, rate[c][i], rate[c][i] ? 3125U : 6250U,
				    rate[c][i] ? 31250U : 62500U);
		/* 2 x 700 Mb/s assured: too much for two at 1.244G only */
		fttr_dba_build(in, 2, 700, 0, &t);
		assert(t.ass_scaled == (c == 0));
		assert(t.e[0].fix + t.e[1].fix + t.e[2].fix + t.e[3].fix +
		       t.e[1].ass + t.e[3].ass <= FTTR_DBA_ASS_BUDGET);
	}
}

/* Two slaves up to service, each at its own rate */
static void test_rates(uint8_t dba_mode, bool sym0, bool sym1)
{
	const bool sym[2] = { sym0, sym1 };
	const uint32_t eqd = (19440U + 14201U - 1475U) * 8U - 2U;
	uint32_t eqd0[2];

	want_sym = true;
	hw_start(false, FTTR_URX_AUTO, dba_mode);
	for (int i = 0; i < 2; i++) {
		sl[i].sym = sym[i];
		sl[i].here = true;
		run(60, false);
	}
	assert(regs[ZX201_REG_DBA_SYM_GPON_CFG] == (dba_mode == FTTR_DBA_HW ? 0U : 3U));
	for (int i = 0; i < 2; i++) {
		const struct fttr_onu *o = &ctx.onus[i];
		const uint8_t id = o->onu_id;

		assert(o->state == ONU_STATE_OMCI_SYNCED && sl[i].regs == 1U);
		assert(o->rate == (sym[i] ? FTTR_RATE_SYM : FTTR_RATE_GPON));
		/* The same fibre: the same EqD, without the 2x step at 2.488G */
		assert(o->eqd_bits == eqd && o->eqd_adj == (sym[i] ? 0U : FTTR_EQD_ADJ_2X));
		assert(ebl[id] == (sym[i] ? 0x774eU : 0x7711U));
		eqd0[i] = o->eqd_bits;
		if (dba_mode == FTTR_DBA_HW) {
			check_tcont(tcont[id], false, sym[i], 0, 0);
			check_tcont(tcont[0x100 + id], true, sym[i], sym[i] ? 50U : 100U, 76875U);
		}
	}
	assert(ebl[0xff] == 0x7711U && ebl[0xfe] == 0x774eU);
	assert(ctx.sym_sn == (unsigned int)sym0 + sym1 && !laser_restarts && !ctx.sym_garbled);
	if (dba_mode == FTTR_DBA_STATIC) {
		for (int k = 0; k < 4; k++) {	/* OMCC, data, OMCC, data */
			const struct zx201_bwm_entry *e = &bwm[1][k];

			assert((e->hi >> 12 & 0xfffU) == (uint32_t)(k / 2 + k % 2 * 0x100));
			assert(!!(e->hi & ZX201_BWM_RATEMODE) == sym[k / 2]);
			assert(!!(e->hi & ZX201_BWM_END_OF_MAP) == (k == 3));
		}
		/* Even in time, whatever the rates */
		assert((bwm[1][1].lo & 0xffffU) - (bwm[1][0].lo >> 16) ==
		       (bwm[1][3].lo & 0xffffU) - (bwm[1][2].lo >> 16));
	}
	/* 10 bits early on average: followed at 1.244G, only measured at 2.488G */
	drift = 1000U << 16 | 10000U;
	for (int n = 0; n < 3; n++) {
		sim_usleep(100000);
		zx201_olt_drift_tick(&ctx);
	}
	drift = 0;
	for (int i = 0; i < 2; i++) {
		assert(ctx.onus[i].drift_avg_pos == 10U);
		assert(sym[i] ? ctx.onus[i].eqd_bits == eqd0[i] : ctx.onus[i].eqd_bits < eqd0[i]);
	}
	/* Errors with a 2.488G slave online: no sweep, no laser restart */
	if (sym0 || sym1) {
		sl[1].noisy = true;
		run(600, false);
		assert(!laser_restarts && sl[0].regs == 1U && sl[1].regs == 1U);
		assert(ctx.onus[0].t3_ranged == (sym0 ? 0x4eU : 0x11U));
		assert(ctx.onus[1].t3_ranged == (sym1 ? 0x4eU : 0x11U));
		sl[1].noisy = false;
	}
	/* The same slave back at the other rate */
	sl[1].st = 3;
	sl[1].sym = !sym1;
	run(100, false);
	assert(ctx.onus[1].state == ONU_STATE_OMCI_SYNCED && sl[1].regs == 2U);
	assert(ctx.onus[1].rate == (sym1 ? FTTR_RATE_GPON : FTTR_RATE_SYM));
	if (dba_mode == FTTR_DBA_HW)
		check_tcont(tcont[0x101], true, !sym1, !sym1 ? 50U : 100U, 76875U);
	else
		assert(!!(bwm[1][3].hi & ZX201_BWM_RATEMODE) == !sym1);
	assert(ctx.dba_hw == (dba_mode == FTTR_DBA_HW) && !ctx.dba_fallbacks);
	want_sym = false;
	printf("%s DBA, slaves at %s and %s: passed\n", dba_mode == FTTR_DBA_HW ? "hardware" : "static",
	       sym0 ? "2.488G" : "1.244G", sym1 ? "2.488G" : "1.244G");
}

/* The static map stalls with a slave of each rate in service: the maps are
 * set up again, the grants come back with their rates and both stay online
 */
static void test_dba_stall(void)
{
	int64_t t0;

	want_sym = true;
	hw_start(false, FTTR_URX_AUTO, FTTR_DBA_STATIC);
	for (int i = 0; i < 2; i++) {
		sl[i].sym = i;
		sl[i].here = true;
		run(60, false);
	}
	assert(ctx.dba_active && !ctx.dba_fail_streak && !ctx.dba_recover_mono);
	stalled = true;
	t0 = now_us;
	while (!ctx.dba_recover_mono && now_us < t0 + 60000000)
		run(1, false);
	assert(ctx.dba_recover_mono && !stalled);
	while (!ctx.dba_active && now_us < t0 + 60000000)
		run(1, false);
	printf("static map stalled: granted again %lld s later\n", (long long)(now_us - t0) / 1000000);
	assert(ctx.dba_active && !ctx.dba_fail_streak);
	run(60, false);
	assert(regs[ZX201_REG_DBA_SYM_GPON_CFG] == 3U && !ctx.dba_hw);
	for (int k = 0; k < 4; k++) {
		assert((bwm[1][k].hi >> 12 & 0xfffU) == (uint32_t)(k / 2 + k % 2 * 0x100));
		assert(!!(bwm[1][k].hi & ZX201_BWM_RATEMODE) == (k > 1));
	}
	assert(sl[0].regs == 1U && sl[1].regs == 1U && !laser_restarts);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && ctx.onus[1].state == ONU_STATE_OMCI_SYNCED);
	/* hw DBA writes no map: a commit that is refused is not a stall */
	hw_start(false, FTTR_URX_AUTO, FTTR_DBA_HW);
	assert(zx201_dba_commit_bwmap(&ctx, &bwm[1][0], 1, 0) == -EBUSY);
	assert(ctx.dba_active && !ctx.dba_fail_streak);
	want_sym = false;
}

int main(void)
{
	test_receiver();
	test_dba_rates();
	test_sym_setup();
	for (int i = 0; i < 4; i++) {
		test_rates(FTTR_DBA_STATIC, i & 1, i & 2);
		test_rates(FTTR_DBA_HW, i & 1, i & 2);
	}
	test_dba_stall();
	test_native_stock();
	test_native_relock();
	test_veip_modes();
	unlink(ZX201_URX_SAVE);
	unlink(ZX201_DBA_SAVE);
	unlink(ZX201_DBA_GUARD);
	test_due();
	test_onu_stats();
	test_cured(FTTR_LOID_LEGACY, false, 120);
	test_cured(FTTR_LOID_LEGACY, true, 120);
	test_cured(FTTR_LOID_ONLY, false, 180);
	test_cured(FTTR_LOID_ONLY, true, 180);
	test_cap();
	test_mute_me(12);
	test_mute_me(3000);
	test_loss_over();
	test_no_sync_count();
	test_auth_timeouts();
	printf("test_rereg: all passed\n");
	return 0;
}
