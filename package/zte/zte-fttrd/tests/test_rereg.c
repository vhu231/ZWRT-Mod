/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host test: a slave whose upstream hardly gets through while another one is
 * in service. Runs zx201_olt.c and omci_olt.c against a small model of the
 * mini-OLT and two slaves, with its own clock. Also the start of the daemon
 * (zx201_olt_hw_init) and slaves with 1.244G and 2.488G upstream (gpon_sym),
 * with the static map and with the hardware DBA:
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
#define open sim_open
#define ioctl sim_ioctl
#define usleep sim_usleep
#define clock_gettime sim_clock
#define send sim_send
#define recv sim_recv
#include "../src/zx201_olt.c"
#include "../src/omci_olt.c"

/* One reply of a MIB upload: class, instance, mask, values */
struct mib_row {
	uint16_t me, inst, mask;
	uint8_t v[26];
};

static struct slave {
	bool here;
	uint8_t st;		/* 3, 4, 5: O3, O4, O5 */
	uint8_t id;
	uint8_t sn[8];
	unsigned int bad;	/* registrations from now on that come out bad */
	bool quiet;		/* bad, but without BIP errors */
	bool noisy;		/* BIP errors, but every answer gets through */
	bool cut;		/* its light does not arrive */
	bool gasp;		/* sends a dying gasp */
	bool hung;		/* sends bursts, but answers no OMCI */
	bool uncounted;		/* its bursts are not counted */
	uint32_t alm;		/* its alarm word while it is lit */
	bool sym;		/* 2.488G upstream: answers symmetric windows only */
	uint16_t mute_me;	/* never answers requests for this ME */
	bool mute_get;		/* only its Get requests */
	uint8_t sync;		/* MIB data sync it reports */
	const struct mib_row *mib;	/* its MIB upload, none without */
	unsigned int mib_n;
	bool zwrt;		/* answers the ZWRT marker probe; else ME 65450 is unknown */
	bool counts;		/* counts its MIB data sync, instead of a fixed one */
	bool acks;		/* acknowledges Encrypted_Port-ID and Assign_Alloc-ID */
	uint8_t ackq[8][10];	/* Acknowledge messages on their way */
	unsigned int ackn;
	bool alloc;		/* has its data Alloc-ID */
	uint8_t again_res;	/* result of a Create of its data GEM in the second pass */
	/* Instances of ME 268, 47, 341 and 296 with the port or the TP pointer */
	struct sim_obj {
		uint16_t me, inst, val;
	} obj[32];
	unsigned int objn;
	uint8_t gem_res;	/* result of a Get on its GEM port, instead of the right one */
	bool no_attr;		/* result 0 without attributes for its GEM and bridge ports */
	bool echo;		/* result 0, the mask and zeros for its bridge ports */
	bool all_attr;		/* bridge ports with all attributes, asked for or not */
	unsigned int resets;	/* MIB resets */
	unsigned int regs;
	int64_t said_us;	/* last PLOAMu */
	uint32_t det;		/* bursts counted since the last read */
} sl[2];

static struct fttr_ctx ctx;
static int64_t now_us;
static uint32_t regs[0xc0000];
/* What the chip ID reads: 0xffffffff on the mini-OLT with a native receiver */
static uint32_t sim_chip = 0x201d0000U;
static bool sim_av5 = true;			/* board that has the stock setup by default */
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
static uint32_t cnt_tcont[0x120 * 2];		/* payload and idle by Alloc-ID */
static uint32_t frames_us, sop, bip, rnd, laser_restarts;
static struct zx201_omci_frame rxq[64];
static unsigned int rxn;

/* What went down the fibre: every PLOAMd and OMCI message, as a running hash,
 * the PLOAMd messages and the OMCI of provisioning runs without transaction
 * IDs, and all those to one slave in clear while tlog is on
 */
#define TRACE_START 14695981039346656037ULL
static uint64_t trace = TRACE_START;
static uint64_t trace_prov = TRACE_START;
static struct tmsg {
	bool ploam;
	uint8_t type;		/* PLOAMd message ID or OMCI message type */
	uint16_t me, inst;
	uint8_t c[32];
} tlog[512];
static unsigned int tn;
static int tslave = -1;

static void trace_add(uint64_t *t, const void *p, size_t n)
{
	const uint8_t *b = p;

	while (n--)
		*t = (*t ^ *b++) * 1099511628211ULL;
}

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
			if (sl[i].st != 5U || sl[i].cut)
				continue;
			sop++;
			sl[i].det += !sl[i].uncounted;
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

	const uint32_t w[3] = { htonl(d0), htonl(d1), htonl(d2) };

	trace_add(&trace, "P", 1);
	trace_add(&trace, w, sizeof(w));
	trace_add(&trace_prov, "P", 1);
	trace_add(&trace_prov, w, sizeof(w));
	if ((d0 >> 16 & 0xffU) == 0x14U)
		ebl[d0 >> 24] = (uint16_t)d0;
	for (int i = 0; i < 2; i++) {
		struct slave *s = &sl[i];
		const uint8_t id = (uint8_t)(d0 >> 16);

		if (i == tslave && s->st == 5U && d0 >> 24 == s->id) {
			assert(tn < sizeof(tlog) / sizeof(tlog[0]));
			memset(&tlog[tn], 0, sizeof(tlog[0]));
			tlog[tn].ploam = true;
			tlog[tn].type = id;
			memcpy(tlog[tn++].c, (const uint8_t *)w + 2, 10);
		}
		if (id == 0x0aU && s->st == 5U && d0 >> 24 == s->id)
			s->alloc = true;
		/* The copies the hardware makes of a message are answered one by one */
		for (int k = 0; k < 3 && s->acks && s->st == 5U && d0 >> 24 == s->id &&
		     (id == 0x08U || id == 0x0aU) && s->ackn < 8U; k++) {
			s->ackq[s->ackn][0] = id;
			memcpy(&s->ackq[s->ackn++][1], w, 9);
		}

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

		if (s->gasp && s->st == 5U && !(regs[ZX201_REG_URX_RXCFG] & 1U << 8)) {
			s->gasp = false;
			regs[ZX201_REG_UPPPFDT0] = (uint32_t)s->id << 24 | 0x030000U;
			regs[ZX201_REG_UPPPFDT3] = 0x4010U;
			return 1U;
		}
		if (s->cut)
			continue;
		if (s->ackn && s->st == 5U) {
			const uint8_t *a = s->ackq[0];

			regs[ZX201_REG_UPPPFDT0] = (uint32_t)s->id << 24 | 0x090000U |
						   (uint32_t)a[0] << 8 | a[1];
			regs[ZX201_REG_UPPPFDT1] = (uint32_t)a[2] << 24 | (uint32_t)a[3] << 16 |
						   (uint32_t)a[4] << 8 | a[5];
			regs[ZX201_REG_UPPPFDT2] = 0;
			regs[ZX201_REG_UPPPFDT3] = 0x4010U;
			memmove(s->ackq[0], s->ackq[1], sizeof(s->ackq) - sizeof(s->ackq[0]));
			s->ackn--;
			return 1U;
		}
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
			s->alloc = false;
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
	if (mem == ZX201_URX_MEM_ONU_ALARM) {
		for (int i = 0; i < 2; i++) {
			if (sl[i].st == 5U && a == sl[i].id)
				return sl[i].cut ? ZX201_URX_ALARM_LOSI | ZX201_URX_ALARM_LOFI :
				       sl[i].alm | ZX201_URX_ALARM_DOWI;
		}
		return ZX201_URX_ALARM_LOSI;
	}
	if (mem != ZX201_URX_MEM_ONU_INFO)
		return 0;
	if (a % ZX201_URX_ONU_INFO_WORDS == ZX201_URX_INFO_DRIFT_POS)
		return drift;
	for (int i = 0; i < 2; i++) {
		if (sl[i].st == 5U && a == sl[i].id * ZX201_URX_ONU_INFO_WORDS + ZX201_URX_INFO_BURST) {
			v = sl[i].det & 0xffffU;
			sl[i].det = 0;
			return v << 16;
		}
	}
	return 0;
}

static void count_read(uint32_t *word, uint32_t data0)
{
	assert((word >= cnt_up && word < &cnt_up[FTTR_MAX_ONUS * 24]) ||
	       (word >= cnt_down && word < &cnt_down[FTTR_MAX_ONUS * 2]) ||
	       (word >= cnt_tcont && word < &cnt_tcont[0x120 * 2]));
	if (++cnt_reads == cnt_stuck)
		return;
	regs[data0] = *word;
	*word = 0;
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
		if (reg == ZX201_REG_PLOAMD_CTRL)
			ploamd();
		else if (reg == ZX201_REG_URX_GASP)
			regs[reg] &= ~val;
		else
			regs[reg] = val;
		if (reg == ZX201_REG_DBA_BWMDAT0)
			dba_mem(val);
		if (reg == ZX201_REG_DBA_CBAC && !val)
			stalled = false;
		if (reg == ZX201_REG_URX_IND_DATA0 &&
		    regs[ZX201_REG_URX_IND_CMD] >> 20 == ZX201_URX_MEM_TCONT)
			urx_tcont[regs[ZX201_REG_URX_IND_CMD] & 0xfffU] = val;
		if (counters && reg == ZX201_REG_URX_IND_CMD && val >> 20 == 0x100U)
			count_read(&cnt_up[val & 0xfffffU], ZX201_REG_URX_IND_DATA0);
		else if (counters && reg == ZX201_REG_URX_IND_CMD && val >> 20 == 0x101U)
			count_read(&cnt_tcont[val & 0xfffffU], ZX201_REG_URX_IND_DATA0);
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

/* Whether slave i has a data grant */
static bool granted(int i)
{
	if (ctx.dba_hw)
		return ctx.dba_en[FTTR_MAX_ONUS + i];
	for (unsigned int k = 0; k < 64U; k++) {
		if ((bwm[1][k].hi >> 12 & 0xfffU) == 0x100U + (unsigned int)i)
			return true;
		if (bwm[1][k].hi & ZX201_BWM_END_OF_MAP)
			break;
	}
	return false;
}

/* MIB upload, data sync and marker of a slave that has a MIB */
static void sim_mib(struct slave *s, struct zx201_omci_frame *f, const uint8_t *req)
{
	const uint16_t me = ntohs(f->me_class_be);
	const uint8_t act = f->msg_type & 0x1fU;
	unsigned int k;

	if (!s->mib)
		return;
	f->content[3] = act == 9U && me == 2U ? s->sync : f->content[3];
	switch (act) {
	case 4U:
	case 6U:
	case 8U:
		if (act == 8U && me == 2U)
			s->sync = s->counts ? req[2] : s->sync;
		else if (s->counts && !++s->sync)
			s->sync = 1U;
		break;
	case 9U:
		if (me != FTTR_ZWRT_ME)
			break;
		if (!s->zwrt) {
			f->content[0] = 4U;
			break;
		}
		memcpy(f->content, (const uint8_t[]){ 0, 0xe0, 0, 'Z', 'W', 'R', 'T', 0, 1, 2 }, 10);
		break;
	case 13U:
		put16(&f->content[0], (uint16_t)s->mib_n);
		break;
	case 14U:
		k = get16(&req[0]);
		assert(k < s->mib_n);
		put16(&f->content[0], s->mib[k].me);
		put16(&f->content[2], s->mib[k].inst);
		put16(&f->content[4], s->mib[k].mask);
		memcpy(&f->content[6], s->mib[k].v, 26);
		break;
	case 15U:
		s->sync = s->counts ? 0U : s->sync;
		break;
	default:
		break;
	}
}

static struct sim_obj *sim_find(struct slave *s, uint16_t me, uint16_t inst)
{
	for (unsigned int i = 0; i < s->objn; i++)
		if (s->obj[i].me == me && s->obj[i].inst == inst)
			return &s->obj[i];
	return NULL;
}

/* It loses all it was told, as when its OMCI process starts again */
static void lose_mib(struct slave *s)
{
	s->objn = 0;
	s->sync = 0;
}

/* The objects the MIB audit and omci_pm deal with */
static void sim_objects(struct slave *s, struct zx201_omci_frame *f, const uint8_t *req)
{
	const uint16_t me = ntohs(f->me_class_be), inst = ntohs(f->me_inst_be);
	const uint8_t act = f->msg_type & 0x1fU;
	const bool pm = me == 341U || me == 296U;
	struct sim_obj *o = sim_find(s, me, inst);

	if (act == 15U)
		s->objn = 0;
	if (me != 268U && me != 47U && !pm)
		return;
	if (act == 4U) {
		if (o && pm)
			f->content[0] = 7U;
		if (!o) {
			assert(s->objn < sizeof(s->obj) / sizeof(s->obj[0]));
			o = &s->obj[s->objn++];
		}
		*o = (struct sim_obj){ me, inst, get16(&req[me == 47U ? 4 : 0]) };
	} else if (act == 6U) {
		if (o)
			*o = s->obj[--s->objn];
		else
			f->content[0] = 5U;
	} else if (act == 9U || act == 28U) {
		memset(f->content, 0, sizeof(f->content));
		if (!pm && s->no_attr)
			return;
		if (me == 268U && s->gem_res) {
			f->content[0] = s->gem_res;
			return;
		}
		if (!o) {
			f->content[0] = 5U;
			return;
		}
		memcpy(&f->content[1], req, 2);
		if (me == 47U && s->echo)
			return;
		if (!pm)
			put16(&f->content[3], o->val);
		if (me == 47U && s->all_attr)
			memcpy(&f->content[1], (const uint8_t[]){ 0xf0, 0, 0, 1, 1, 5, 1, 0 }, 8);
		for (unsigned int i = 0; act == 28U && i < 24U; i++)
			f->content[3U + i] = (uint8_t)(i + 1U);
	}
}

/* The slave's answer; one in four gets through from a bad one */
static ssize_t sim_send(int fd, const void *buf, size_t n, int flags)
{
	struct zx201_omci_frame f;

	(void)fd;
	(void)flags;
	assert(n == sizeof(f));
	memcpy(&f, buf, n);
	trace_add(&trace, "O", 1);
	trace_add(&trace, buf, n);
	if (ntohs(f.gem_be) < FTTR_MAX_ONUS && ctx.onus[ntohs(f.gem_be)].prov_phase) {
		struct zx201_omci_frame q = f;

		q.tc_id_be = 0;
		trace_add(&trace_prov, "O", 1);
		trace_add(&trace_prov, &q, sizeof(q));
	}
	for (int i = 0; i < 2; i++) {
		if (sl[i].st != 5U || sl[i].cut || ntohs(f.gem_be) != sl[i].id)
			continue;
		if (i == tslave) {
			assert(tn < sizeof(tlog) / sizeof(tlog[0]));
			tlog[tn] = (struct tmsg){ .type = f.msg_type, .me = ntohs(f.me_class_be),
						  .inst = ntohs(f.me_inst_be) };
			memcpy(tlog[tn++].c, f.content, 32);
		}
		/* No data grant without an Alloc-ID, however long that is held back */
		if (ctx.cfg.omci_stock)
			assert(granted(i) == sl[i].alloc);
		if (sl[i].hung)
			break;
		if (sl[i].mute_me && ntohs(f.me_class_be) == sl[i].mute_me &&
		    (!sl[i].mute_get || (f.msg_type & 0x1fU) == 9U))
			break;
		rnd ^= rnd << 13;
		rnd ^= rnd >> 17;
		rnd ^= rnd << 5;
		if (is_bad(&sl[i]) && rnd % 4U)
			break;
		assert(rxn < 64U);
		memset(f.content, 0, sizeof(f.content));
		if ((f.msg_type & 0x1fU) == 9U && ntohs(f.me_class_be) == 65530U) {
			f.content[1] = 0x40U;
			memcpy(&f.content[3], FTTR_CT_FTTR_LOID, sizeof(FTTR_CT_FTTR_LOID));
		} else {
			f.content[3] = sl[i].sync;
		}
		sim_mib(&sl[i], &f, ((const struct zx201_omci_frame *)buf)->content);
		if ((f.msg_type & 0x1fU) == 15U)
			sl[i].resets++;
		sim_objects(&sl[i], &f, ((const struct zx201_omci_frame *)buf)->content);
		if ((f.msg_type & 0x1fU) == 4U && ntohs(f.me_inst_be) == 0x100U &&
		    ctx.onus[i].omci_second)
			f.content[0] = sl[i].again_res;
		f.msg_type = 0x20U | (f.msg_type & 0x1fU);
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
static bool cure_mute_on_relight;
void fttr_schedule_relight(struct fttr_ctx *c, int ms)
{
	(void)c;
	(void)ms;
	laser_restarts++;
	if (cure_mute_on_relight) {
		cure_mute_on_relight = false;
		sl[0].mute_me = 0U;
		sl[0].sync = 1U;
	}
}
static int diag_rc;		/* of the last ubus OMCI request */
static unsigned int diag_n;	/* how many are finished */
void fttr_omci_diag_done(struct fttr_ctx *c, int rc) { assert(!c->diag.busy); diag_rc = rc; diag_n++; }
double ux3326_sample_burst_rssi_dbm(struct fttr_ctx *c) { (void)c; return -20.0; }
enum fttr_bob_chip ux3326_detect_chip(void) { return 0; }
bool fttr_dt_read_str(const char *p, char *v, size_t l) { (void)p; (void)v; (void)l; return false; }

/* The timers of zte_fttrd.c; true once slave 1 is provisioned */
static bool run(int sec, bool stop)
{
	const int64_t end = now_us + sec * 1000000LL;
	int64_t poll = now_us, prov = now_us;
	static int64_t los;

	while (now_us < end) {
		sim_usleep(10000);
		omci_olt_handle_rx(&ctx);
		if (now_us >= los || now_us < los - 1000000) {
			zx201_olt_los_tick(&ctx);
			los = now_us + FTTR_LOS_SCAN_MS * 1000;
		}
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
		ctx.onus[id].alloc_id = (uint16_t)(0x100U + id);
		for (uint32_t i = 0; i < 2U; i++) {
			cnt_tcont[id * 2U + i] = 3000U + id * 10U + i;
			cnt_tcont[(0x100U + id) * 2U + i] = 4000U + id * 10U + i;
		}
		assert(!zx201_olt_onu_stats(&ctx, id, &s));
		assert(s.up_ploam_valid == (id + 1U) << 16 && s.up_ploam_errors % 65536U == 1U);
		assert(s.up_ploam_fifo_full % 65536U == 2U && s.up_fec_error_blocks % 65536U == 5U);
		assert(s.up_fec_error_bits % 65536U == 6U && s.up_fec_corrected_blocks % 65536U == 7U);
		assert(s.up_fec_code_blocks % 65536U == 8U && s.up_gem_bytes % 65536U == 16U);
		assert(s.up_burst_detected == id + 1U && s.up_burst_lost == 12U);
		assert(s.up_bip_errors == ((id + 1U) << 16 | 13U));
		assert(s.up_gem_ogsl == id + 1U && s.up_gem_ocg == 15U);
		assert(s.down_gem_frames == 1000U + id && s.down_payload_bytes == 2000U + id);
		assert(s.tcont_valid && !s.tcont_polled);
		assert(s.tcont_payload[0] == 3000U + id * 10U && s.tcont_idle[0] == 3001U + id * 10U);
		assert(s.tcont_payload[1] == 4000U + id * 10U && s.tcont_idle[1] == 4001U + id * 10U);
		assert(!zx201_olt_onu_stats(&ctx, id, &s) && !s.up_gem_bytes && !s.up_burst_lost);
	}
	/* The hardware DBA's own poll is the only reader there */
	cnt_tcont[0] = 1U;
	o->dba_pl[1] = 77U;
	ctx.dba_hw = true;
	assert(!zx201_olt_onu_stats(&ctx, 0, &s) && !s.tcont_valid && s.tcont_polled);
	o->dba_ctr_valid = true;
	assert(!zx201_olt_onu_stats(&ctx, 0, &s) && s.tcont_valid && s.tcont_payload[1] == 77U);
	assert(cnt_tcont[0] == 1U);
	o->dba_ctr_valid = false;
	ctx.dba_hw = false;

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
	/* The T-CONT words come last: without them the rest is still good */
	for (unsigned int n = 14; n <= 17U; n++) {
		cnt_reads = 0;
		cnt_stuck = n;
		cnt_up[16] = 5U;
		assert(!zx201_olt_onu_stats(&ctx, 0, &s) && cnt_reads == n);
		assert(!s.tcont_valid && s.up_gem_bytes == 5U);
	}
	cnt_stuck = 0;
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
	lose_mib(&sl[1]);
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
	assert(ctx.onus[1].audit_logged == OMCI_AUDIT_THERE && !ctx.onus[1].prov_tries);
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
	lose_mib(&sl[1]);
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
	regs[0x0600d0] = 0x00010203U;	/* a probe register of the read path check */
	regs[ZX201_REG_URX_PON_201] = 0x07f907ffU;
	regs[ZX201_REG_DBA_SYM_GPON_CFG] = 3U;
	ctx.periph_fd = -1;
	ctx.omci_sock = 5;
	assert(!fttr_loid_parse_cfg(&ctx.cfg, &lo));
	ctx.cfg.enabled = true;
	ctx.cfg.auto_auth = true;
	ctx.cfg.urx_profile = urx_profile;
	ctx.native_stock = sim_av5;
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
	assert(ctx.dba_reason == FTTR_DBA_R_NATIVE && ctx.onus[0].t3_ranged == FTTR_T3_NATIVE);
	assert(up_one(true, FTTR_URX_AUTO, FTTR_DBA_AUTO, 0x20U) == 0x7720U);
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

/* A native receiver whose chip ID reads 0xffffffff: the stock setup */
static void test_native_stock(void)
{
	static const struct { uint32_t reg, val; } want[] = {
		{ ZX201_REG_OPT_CTRL_CFG, 0x08U },
		{ ZX201_REG_URX_TRDIS, 2U },
		{ ZX201_REG_URX_DEL_CFG0, 0x2fab5983U },
		{ ZX201_REG_URX_ALARMCFG, 0x344U },
		{ ZX201_REG_URX_PLM_CRC_FIL_EN, 1U },
		{ ZX201_REG_URX_RXCFG, 0x10cU },
		{ ZX201_REG_URX_NBCDR, 0x10400U },
		{ ZX201_REG_URX_WIN_CFG, 0x00041f1bU },
		{ ZX201_REG_URX_PONRST, 0xa62c9937U },
		{ ZX201_REG_URX_HUNT_TIME, 0x7f80U },
		{ ZX201_REG_GREG_XGPON_SEL, 0x02000354U },
		{ ZX201_REG_DBA_PLO_BYTE_G, 0x31013100U },
		{ ZX201_REG_URX_OPT_RSTCFG, 0U },
		{ ZX201_REG_URX_BCDR_RSTCFG, 0U },
		{ ZX201_REG_URX_PON_201, 0x07f907ffU },
	};

	sim_chip = 0xffffffffU;
	/* auto is stock, also on top of what an older version has left */
	for (int k = 0; k < 3; k++) {
		if (k < 2) {
			assert(up_one(true, k ? FTTR_URX_STOCK : FTTR_URX_AUTO,
				      FTTR_DBA_AUTO, 0) == 0x7711U);
			assert(ebl[0xff] == 0x7711U && !ctx.dba_hw);
		} else {
			hw_start(true, FTTR_URX_LEGACY, FTTR_DBA_AUTO);
			assert(regs[ZX201_REG_URX_OPT_RSTCFG] == 0x000d0034U);
			ctx.cfg.urx_profile = FTTR_URX_AUTO;
			assert(zx201_olt_hw_init(&ctx) == 0);
		}
		assert(!strcmp(zx201_native_profile(&ctx), "stock"));
		for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++)
			assert(regs[want[i].reg] == want[i].val);
		/* The rest of it is the RSSI trigger */
		assert(regs[ZX201_REG_RSSI_TRIG] & 1U << 30);
	}
	/* Back to the older values: the bit order is reversed once only */
	ctx.cfg.urx_profile = FTTR_URX_LEGACY;
	assert(zx201_olt_hw_init(&ctx) == 0);
	assert(!strcmp(zx201_native_profile(&ctx), "legacy"));
	assert(regs[ZX201_REG_GREG_XGPON_SEL] == 0x02000e54U);
	assert(regs[ZX201_REG_URX_RXCFG] == 0x000010eeU && !regs[ZX201_REG_URX_PLM_CRC_FIL_EN]);
	assert(regs[ZX201_REG_URX_PONRST] == 0x142ca637U && regs[ZX201_REG_OPT_CTRL_CFG] == 0x0bU);
	assert(up_one(true, FTTR_URX_LEGACY, FTTR_DBA_AUTO, 0) == 0x7777U);
	/* Another board with that chip ID (G7615V2): only when asked for */
	sim_av5 = false;
	assert(up_one(true, FTTR_URX_AUTO, FTTR_DBA_AUTO, 0) == 0x7777U);
	assert(regs[ZX201_REG_URX_PONRST] == 0x142ca637U);
	assert(up_one(true, FTTR_URX_STOCK, FTTR_DBA_AUTO, 0) == 0x7711U);
	sim_av5 = true;
	/* Set by hand, and with the hardware DBA */
	assert(up_one(true, FTTR_URX_AUTO, FTTR_DBA_AUTO, 0x77U) == 0x7777U);
	assert(up_one(true, FTTR_URX_AUTO, FTTR_DBA_HW, 0) == 0x7711U);
	/* The 2x receiver goes by its SerDes, not by the chip ID */
	hw_start(false, FTTR_URX_AUTO, FTTR_DBA_STATIC);
	assert(regs[ZX201_REG_URX_WIN_CFG] == 0x301d211dU);
	sim_chip = 0x201d0000U;
	/* A native one with the usual ID keeps the older values */
	assert(up_one(true, FTTR_URX_STOCK, FTTR_DBA_AUTO, 0) == 0x7777U);
	assert(regs[ZX201_REG_URX_PONRST] == 0x142ca637U);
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

/* Two slaves in service at 1.244G */
static void two_up(bool native, uint8_t dba_mode)
{
	hw_start(native, FTTR_URX_AUTO, dba_mode);
	for (int i = 0; i < 2; i++) {
		sl[i].here = true;
		run(60, false);
		assert(ctx.onus[i].state == ONU_STATE_OMCI_SYNCED && sl[i].regs == 1U);
	}
}

/* Seconds until a slave is taken offline */
static int offline_after(int i, int max)
{
	const int64_t t0 = now_us;

	while (ctx.onus[i].online && now_us < t0 + max * 1000000LL)
		run(1, false);
	return (int)((now_us - t0) / 1000000);
}

/* What matters of the MIB upload of a stock G1612: two LAN ports, a VEIP, queues
 * 0..7 of the first T-CONT and of the first LAN port, a private ME
 */
#define USQ(i, t, p) { 277, 0x8000U + (i), 0xffe0, \
	{ 1, 0x20, 0, 0xe0, 0, 0, 0, 0, 0, (t) >> 8, (t) & 0xff, 0, p, 0, 0, 1 } }
#define DSQ(i, u, p) { 277, i, 0xffe0, \
	{ 1, 0x20, 0, 0xe0, 0, 0, 0, 0, 0, (u) >> 8, (u) & 0xff, 0, p, 0, 0, 1 } }
static const struct mib_row mib_stock[] = {
	{ 2, 0, 0x8000, { 0 } }, { 256, 0, 0xc000, "ZTEGV1.0" }, { 257, 0, 0x8000, "G1612" },
	{ 11, 0x0101, 0xfffe, { 0x2f } }, { 11, 0x0102, 0xfffe, { 0x2f } },
	{ 131, 0, 0x8000, { 0 } }, { 134, 0, 0x8000, { 0 } }, { 134, 1, 0x8000, { 0 } },
	{ 262, 0x8001, 0xe000, { 0, 0xff } }, { 262, 0x8002, 0xe000, { 0, 0xff } },
	USQ(0, 0x8001, 0), USQ(1, 0x8001, 1), USQ(2, 0x8001, 2), USQ(3, 0x8001, 3),
	USQ(4, 0x8001, 4), USQ(5, 0x8001, 5), USQ(6, 0x8001, 6), USQ(7, 0x8001, 7),
	USQ(8, 0x8002, 0), USQ(15, 0x8002, 7),
	DSQ(0, 0x0101, 0), DSQ(1, 0x0101, 1), DSQ(2, 0x0101, 2), DSQ(3, 0x0101, 3),
	DSQ(4, 0x0101, 4), DSQ(5, 0x0101, 5), DSQ(6, 0x0101, 6), DSQ(7, 0x0101, 7),
	DSQ(8, 0x0102, 0), DSQ(15, 0x0102, 7), DSQ(16, 0x0501, 0), DSQ(23, 0x0501, 7),
	{ 329, 0x0501, 0xc000, { 0 } }, { 65320, 0x8001, 0x8000, { 0 } },
	{ 65530, 0, 0xffe0, { 0 } },
};
/* And of a ZWRT slave (zte-pon-tools, omci_mib.c) */
static const struct mib_row mib_zwrt[] = {
	{ 2, 0, 0x8000, { 0 } }, { 257, 0, 0x8000, "G7615AV5" },
	{ 329, 0x0101, 0xc000, { 0 } }, { 11, 0x0101, 0xfffe, { 0x2f } },
	{ 262, 0x8001, 0xe000, { 0, 0xff } }, USQ(0, 0x8001, 0), USQ(1, 0x8001, 1),
	DSQ(0, 0x0101, 0), DSQ(1, 0x0101, 1), { 134, 1, 0x8000, { 0 } },
	{ 131, 0, 0x8000, { 0 } }, { 65529, 0, 0xffe0, { 0 } }, { 65530, 0, 0xffe0, { 0 } },
};

static void set_mib(struct slave *s, bool zwrt)
{
	s->zwrt = zwrt;
	s->mib = zwrt ? mib_zwrt : mib_stock;
	s->mib_n = zwrt ? sizeof(mib_zwrt) / sizeof(mib_zwrt[0]) :
			  sizeof(mib_stock) / sizeof(mib_stock[0]);
}

/* Without omci_model 'stock' every PLOAMd message and every OMCI message of the
 * provisioning runs is the one of zte-fttrd 1.0.0-r60, whose sources gave these
 * numbers in this same test: a stock and a ZWRT slave come up, the ZWRT slave
 * registers a second time. With a stock slave that counts its MIB data sync the
 * polls in service and all transaction IDs are the same, too; one that does not
 * is asked for its service objects.
 */
static void test_messages(void)
{
	static const uint64_t want[2][2][2] = {	/* counts, LOID, management VLAN */
		{ { 0xba0bafb1a94c3633ULL, 0xf5031051a6cd758bULL },
		  { 0xc134a774fad51334ULL, 0x3f68c0726c2aae1aULL } },
		{ { 0xef5cb64029d1df8eULL, 0xf82b759819ee8cd8ULL },
		  { 0x4a5bf4cc8551e5fbULL, 0x1b0998391cc74b99ULL } },
	};
	const struct fttr_loid_opts lo = { .auth = "loid" };

	for (int n = 0; n < 32; n++) {
		const int hw = n >> 3 & 1, loid = n >> 2 & 1, mgmt = n >> 1 & 1, acks = n & 1;
		const int counts = n >> 4 & 1;

		hw_start(false, FTTR_URX_AUTO, hw ? FTTR_DBA_HW : FTTR_DBA_STATIC);
		trace = TRACE_START;
		trace_prov = TRACE_START;
		if (loid)
			assert(!fttr_loid_parse_cfg(&ctx.cfg, &lo));
		ctx.cfg.mgmt_enabled = mgmt;
		ctx.cfg.mgmt_vid = 4000;
		for (int i = 0; i < 2; i++) {
			set_mib(&sl[i], i);
			sl[i].counts = i || counts;
			sl[i].sync = 0;
			sl[i].acks = acks;
			sl[i].here = true;
			run(100, false);
			assert(ctx.onus[i].state == ONU_STATE_OMCI_SYNCED && sl[i].resets == 1U);
		}
		sl[1].st = 3;
		run(100, false);
		assert(ctx.onus[1].state == ONU_STATE_OMCI_SYNCED && sl[1].regs == 2U);
		assert((counts ? trace : trace_prov) == want[counts][loid][mgmt]);
	}
	printf("messages without omci_model 'stock': as in r60\n");
}

/* The daemon's log of what fn does, with needle in it */
static unsigned int logged(void (*fn)(void), const char *needle)
{
	FILE *f = tmpfile();
	char line[512];
	unsigned int n = 0;
	int old;

	assert(f);
	fflush(stderr);
	old = dup(2);
	assert(old >= 0 && dup2(fileno(f), 2) == 2);
	fn();
	fflush(stderr);
	assert(dup2(old, 2) == 2);
	assert(!close(old));
	rewind(f);
	while (fgets(line, sizeof(line), f))
		n += strstr(line, needle) != NULL;
	assert(!fclose(f));
	return n;
}

static void do_run(void)
{
	run(20, false);
}

static void do_poll_sync(void)
{
	sl[0].sync++;
	run(10, false);
}

/* Acknowledge of Assign_Alloc-ID, and changes of the MIB data sync */
static void test_diag(void)
{
	static const char ack[] = "acknowledged Assign_Alloc-ID (0x0a) 0x100 (echo 10 00 01)\n";
	static const char none[] = "Assign_Alloc-ID (0x0a) 0x100 not acknowledged";
	static const char sync[] = "MIB data sync changed";

	for (int i = 0; i < 2; i++) {
		hw_start(false, FTTR_URX_AUTO, FTTR_DBA_STATIC);
		sl[0].acks = i;
		sl[0].here = true;
		assert(logged(do_run, i ? ack : none) == 1U);
		assert(sl[0].st == 5U && ctx.onus[0].alloc_ack == (i ? FTTR_ALLOC_ACK_NONE :
								  FTTR_ALLOC_ACK_LATE));
		/* Later than that is logged as well */
		if (!i) {
			memcpy(sl[0].ackq[0], (const uint8_t[]){ 0x0a, 0, 0x0a, 0x10, 0, 1 }, 6);
			sl[0].ackn = 1;
			assert(logged(do_run, ", late") == 1U);
			assert(ctx.onus[0].alloc_ack == FTTR_ALLOC_ACK_NONE);
		}
	}
	assert(ctx.onus[0].sync_have && ctx.onus[0].sync_last == 1U);
	assert(logged(do_poll_sync, sync) == 1U && ctx.onus[0].sync_last == 2U);
	assert(!logged(do_run, sync));
	assert(!logged(do_poll_sync, sync));	/* too soon after the last line */
	run(60, false);
	assert(ctx.onus[0].sync_last == 3U && sl[0].resets == 1U);
	printf("Acknowledge and MIB data sync log: passed\n");
}

static unsigned int tcount(bool ploam, unsigned int type, unsigned int me)
{
	unsigned int n = 0;

	for (unsigned int i = 0; i < tn; i++)
		n += tlog[i].ploam == ploam && (tlog[i].type & 0x1fU) == type &&
		     (ploam || tlog[i].me == me);
	return n;
}

/* Slave 0 comes up with a MIB; its messages are in tlog */
static void model_up(bool stock, uint8_t dba_mode, bool zwrt, bool counts, bool acks)
{
	hw_start(false, FTTR_URX_AUTO, dba_mode);
	ctx.cfg.omci_stock = stock;
	set_mib(&sl[0], zwrt);
	sl[0].counts = counts;
	sl[0].sync = 0;
	sl[0].acks = acks;
	tslave = 0;
	tn = 0;
	sl[0].here = true;
	run(30, false);
	tslave = -1;
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && sl[0].resets == 1U);
}

/* The next n messages from *i on */
struct want {
	uint8_t type;		/* action; 0x80: PLOAMd message ID */
	uint16_t me, inst;
	uint8_t c[17];
};

static void expect(unsigned int *i, const struct want *w, unsigned int n)
{
	for (unsigned int k = 0; k < n; k++, w++, (*i)++) {
		const struct tmsg *t = &tlog[*i];
		uint8_t c[32] = { 0 };

		memcpy(c, w->c, sizeof(w->c));
		assert(*i < tn);
		if (t->ploam != !!(w->type & 0x80U) || memcmp(t->c, c, 32) ||
		    (t->ploam ? t->type != (w->type & 0x7fU) :
		     ((t->type & 0x1fU) != w->type || t->me != w->me || t->inst != w->inst))) {
			fprintf(stderr, "message %u: type 0x%x ME %u inst 0x%x, step %u\n",
				*i, t->type, t->me, t->inst, k);
			assert(false);
		}
	}
}

/* What a stock master sends slave 0 (GEM and Alloc-ID 0x100, queues 0x8007, 7) */
static const struct want stock_list[] = {
	{ 8, 131, 0, { 0x80, 0, 'Z', 'T', 'E', 'G' } },
	{ 4, 272, 0x0fff, { 0x06, 0x40 } },
	{ 8, 262, 0x8001, { 0x80, 0, 0x01, 0x00 } },
	{ 4, 268, 0x0100, { 0x01, 0x00, 0x80, 0x01, 3, 0x80, 0x07, 0, 0, 0, 7 } },
	{ 4, 268, 0x0fff, { 0x0f, 0xff, 0x80, 0x01, 2, 0x80, 0x07 } },
	{ 4, 45, 1, { 1, 1, 1, 0xff, 0xff, 0x0f, 0, 0x05, 0, 0x0f, 0, 0, 0, 0, 0, 0x01, 0x2c } },
	{ 4, 266, 0x0100, { 0x01, 0x00, 1, 0, 1, 0, 0, 0x0f, 0xff } },
	{ 4, 281, 0x0fff, { 0x0f, 0xff, 1, 0, 1, 0, 0, 0x0f, 0xff } },
	{ 4, 47, 0x0101, { 0, 1, 1, 5, 0x01, 0x00, 0, 0, 0, 1, 1, 1 } },
	{ 4, 47, 0x01ff, { 0, 1, 0x1f, 6, 0x0f, 0xff, 0, 0, 0, 1, 1, 1 } },
	{ 4, 47, 0xa101, { 0, 1, 0xa1, 11, 0x05, 0x01, 0, 0, 0, 1, 1, 1 } },
	{ 4, 171, 0xf001, { 0, 0xa1, 0x01 } },
	{ 8, 171, 0xf001, { 0x04, 0, 0xf8, 0, 0, 0, 0xf8, 0, 0, 0, 0, 0x0f, 0, 0, 0, 0x0f } },
	{ 8, 171, 0xf001, { 0x04, 0, 0xf8, 0, 0, 0, 0xe8, 0, 0, 0, 0, 0x0f, 0, 0, 0, 0x0f } },
	{ 8, 171, 0xf001, { 0x04, 0, 0xe8, 0, 0, 0, 0xe8, 0, 0, 0, 0, 0x0f, 0, 0, 0, 0x0f } },
	{ 8, 171, 0xf001, { 0x38, 0, 0x81, 0, 0x81, 0 } },
	{ 4, 84, 0x0101, { 0 } },
	{ 9, 2, 0, { 0x80 } },
};
static const struct want stock_ploam[] = {
	{ 0x88, 0, 0, { 0x02, 0x10, 0 } }, { 0x8a, 0, 0, { 0x10, 0, 1 } },
};
static const struct want stock_sync[] = { { 8, 2, 0, { 0x80, 0, 17 } } };
/* and the two GEMs of this kernel */
static const struct want stock_ours[] = {
	{ 4, 268, 0x0ffd, { 0x0f, 0xfd, 0x80, 0x01, 2, 0x80, 0x07 } },
	{ 4, 268, 0x0ffe, { 0x0f, 0xfe, 0x80, 0x01, 2, 0x80, 0x07 } },
	{ 4, 281, 0x0ffd, { 0x0f, 0xfd, 1, 0, 1, 0, 0, 0x0f, 0xff } },
	{ 4, 281, 0x0ffe, { 0x0f, 0xfe, 1, 0, 1, 0, 0, 0x0f, 0xff } },
	{ 4, 47, 0x01fd, { 0, 1, 0x1d, 6, 0x0f, 0xfd, 0, 0, 0, 1, 1, 1 } },
	{ 4, 47, 0x01fe, { 0, 1, 0x1e, 6, 0x0f, 0xfe, 0, 0, 0, 1, 1, 1 } },
};
#define EXPECT(i, w)	expect(i, w, sizeof(w) / sizeof((w)[0]))

/* From the first message after the MIB upload */
static void expect_stock(bool twice, bool ploam)
{
	unsigned int i = tn;

	while (i && !(tlog[i - 1].type == 0x4eU && !tlog[i - 1].ploam))
		i--;
	assert(i);
	if (ploam)
		EXPECT(&i, stock_ploam);
	EXPECT(&i, stock_list);
	if (twice) {
		EXPECT(&i, stock_sync);
		EXPECT(&i, stock_list);
	}
	EXPECT(&i, stock_ours);
	for (; i < tn; i++)
		assert(!tlog[i].ploam && (tlog[i].type & 0x1fU) == 9U);
	assert(!tcount(false, 9, FTTR_ZWRT_ME) && !tcount(false, 8, 11) && !tcount(false, 8, 329));
}

static void do_reload(void)
{
	omci_olt_model_changed(&ctx);
	run(40, false);
}

static struct tmsg tlog_auto[sizeof(tlog) / sizeof(tlog[0])];
static void test_omci_stock(void)
{
	const struct fttr_loid_opts lo = { .auth = "loid" };
	unsigned int n;

	/* A slave that does not count: the list twice. One that does: once */
	for (int k = 0; k < 4; k++) {
		model_up(true, k & 2 ? FTTR_DBA_HW : FTTR_DBA_STATIC, false, k & 1, true);
		assert(ctx.onus[0].omci_stock && ctx.onus[0].omci_mcgem == FTTR_MCGEM_OK);
		assert(ctx.onus[0].omci_accepted == 17U && ctx.onus[0].omci_second == !(k & 1));
		expect_stock(!(k & 1), true);
		assert(tcount(true, 0x08, 0) == 1U && tcount(true, 0x0a, 0) == 1U);
		assert(!ctx.onus[0].ptid_ack && ctx.onus[0].alloc_ack == FTTR_ALLOC_ACK_NONE);

		/* Known now: both PLOAMd messages come before the OMCI, as with stock */
		tslave = 0;
		tn = 0;
		sl[0].st = 3;
		run(30, false);
		tslave = -1;
		assert(sl[0].regs == 2U && ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);
		for (n = 0; !tlog[n].ploam || (tlog[n].type != 0x08U && tlog[n].type != 0x0aU); n++)
			assert(tlog[n].ploam);
		EXPECT(&n, stock_ploam);
		expect_stock(!(k & 1), false);
		assert(tcount(true, 0x08, 0) == 1U && tcount(true, 0x0a, 0) == 1U);

		/* The MIB audit: a data sync of 0 alone is no reason to provision
		 * again, a lost MIB is found by its missing GEM
		 */
		n = sl[0].resets;
		run(300, false);
		assert(sl[0].resets == n);
		sl[0].sync = 0;
		run(300, false);
		assert(sl[0].resets == n);
		lose_mib(&sl[0]);
		run(300, false);
		assert(sl[0].resets == n + 1U);
		sl[0].gem_res = 4;
		n = sl[0].resets;
		sl[0].sync = 0;
		run(300, false);
		assert(sl[0].resets > n);
	}

	/* Without an answer to an optional ME it goes on, and stock ends as well */
	hw_start(false, FTTR_URX_AUTO, FTTR_DBA_STATIC);
	ctx.cfg.omci_stock = true;
	set_mib(&sl[0], false);
	sl[0].mute_me = 171;
	sl[0].here = true;
	run(60, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && ctx.onus[0].omci_stock);
	assert(sl[0].resets == 1U && ctx.onus[0].omci_accepted == 12U);

	/* The list again, the data GEM refused as it is there: no new run for that */
	hw_start(false, FTTR_URX_AUTO, FTTR_DBA_STATIC);
	ctx.cfg.omci_stock = true;
	set_mib(&sl[0], false);
	sl[0].again_res = 3;
	sl[0].here = true;
	run(600, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && ctx.onus[0].omci_second);
	assert(sl[0].resets == 1U && ctx.onus[0].omci_mcgem == FTTR_MCGEM_OK);

	/* A slave in service keeps its grant while another one comes, goes and
	 * comes back, and the option is switched
	 */
	for (int hw = 0; hw < 2; hw++) {
		hw_start(false, FTTR_URX_AUTO, hw ? FTTR_DBA_HW : FTTR_DBA_STATIC);
		ctx.cfg.omci_stock = true;
		for (int i = 0; i < 2; i++) {
			set_mib(&sl[i], !i);
			sl[i].counts = true;
			sl[i].sync = 0;
			sl[i].acks = true;
			sl[i].here = true;
			run(30, false);
		}
		sl[1].st = 3;
		run(30, false);
		for (int k = 0; k < 3; k++) {
			assert(ctx.onus[1].omci_stock == ctx.cfg.omci_stock && !ctx.onus[0].omci_stock);
			for (int i = 0; i < 2; i++)
				assert(ctx.onus[i].state == ONU_STATE_OMCI_SYNCED && granted(i) &&
				       ctx.onus[i].omci_mcgem == FTTR_MCGEM_OK);
			assert(sl[0].regs == 1U && sl[0].resets == 1U && sl[1].regs == 2U);
			ctx.cfg.omci_stock = !ctx.cfg.omci_stock;
			do_reload();
		}
	}

	/* A silent ME 2: not counted on */
	hw_start(false, FTTR_URX_AUTO, FTTR_DBA_STATIC);
	ctx.cfg.omci_stock = true;
	set_mib(&sl[0], false);
	sl[0].mute_me = 2;
	sl[0].mute_get = true;
	sl[0].here = true;
	run(30, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && !ctx.onus[0].omci_second);
	assert(ctx.onus[0].omci_accepted == 17U && ctx.onus[0].omci_sync_rd[0] == -1);

	/* Any other slave: the OMCI of the usual model */
	for (int k = 0; k < 2; k++) {
		static struct mib_row plain[sizeof(mib_stock) / sizeof(mib_stock[0])];

		memcpy(plain, mib_stock, sizeof(plain));
		plain[sizeof(plain) / sizeof(plain[0]) - 2U].me = 65529;
		for (int stock = 0; stock < 2; stock++) {
			hw_start(false, FTTR_URX_AUTO, FTTR_DBA_STATIC);
			ctx.cfg.omci_stock = stock;
			set_mib(&sl[0], k);
			sl[0].mib = k ? mib_zwrt : plain;
			sl[0].acks = true;
			tslave = 0;
			tn = 0;
			sl[0].here = true;
			run(30, false);
			tslave = -1;
			assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);
			assert(!ctx.onus[0].omci_stock && !ctx.onus[0].omci_stock_slave);
			assert(!tcount(true, 0x08, 0) && tcount(true, 0x0a, 0) == 1U);
			unsigned int m = 0;
			for (unsigned int i = 0; i < tn; i++)
				if (!tlog[i].ploam && ((tlog[i].type & 0x1fU) != 9U ||
						       tlog[i].me == FTTR_ZWRT_ME))
					tlog[m++] = tlog[i];
			if (!stock) {
				n = m;
				memcpy(tlog_auto, tlog, sizeof(tlog));
			} else {
				assert(m == n && !memcmp(tlog_auto, tlog, m * sizeof(tlog[0])));
			}
		}
	}

	/* No Acknowledge: two more copies of the Alloc-ID, only with 'stock' */
	model_up(true, FTTR_DBA_STATIC, false, true, false);
	assert(tcount(true, 0x0a, 0) == 1U + FTTR_ACK_RESENDS && tcount(true, 0x08, 0) == 1U);
	model_up(false, FTTR_DBA_STATIC, false, true, false);
	assert(tcount(true, 0x0a, 0) == 1U && !tcount(true, 0x08, 0));
	assert(ctx.onus[0].omci_stock_slave && !ctx.onus[0].omci_stock);

	/* Reload: both ways without a new registration */
	sl[0].acks = true;
	ctx.cfg.omci_stock = true;
	tslave = 0;
	tn = 0;
	assert(logged(do_reload, "omci_model=stock in effect") == 1U);
	expect_stock(false, true);
	assert(sl[0].resets == 2U && sl[0].regs == 1U && ctx.onus[0].omci_stock);
	ctx.cfg.omci_stock = false;
	tn = 0;
	assert(!logged(do_reload, "omci_model=stock"));
	assert(sl[0].resets == 3U && sl[0].regs == 1U && !ctx.onus[0].omci_stock);
	assert(!tcount(true, 0x08, 0) && !tcount(true, 0x0a, 0) && tcount(false, 8, 11));
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);
	model_up(false, FTTR_DBA_STATIC, true, true, true);
	ctx.cfg.omci_stock = true;
	assert(logged(do_reload, "left as it is") == 1U && sl[0].resets == 1U);

	/* LOID check and management VLAN: no marker probe, no management steps */
	hw_start(false, FTTR_URX_AUTO, FTTR_DBA_STATIC);
	assert(!fttr_loid_parse_cfg(&ctx.cfg, &lo));
	ctx.cfg.omci_stock = true;
	ctx.cfg.mgmt_enabled = true;
	ctx.cfg.mgmt_vid = 4000;
	set_mib(&sl[0], false);
	sl[0].acks = true;
	tslave = 0;
	tn = 0;
	sl[0].here = true;
	run(60, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && ctx.onus[0].omci_stock);
	assert(ctx.onus[0].omci_mgmt_state == FTTR_MGMT_STOCK && !tcount(false, 9, FTTR_ZWRT_ME));
	assert(ctx.onus[0].omci_accepted == 17U && tcount(true, 0x0a, 0) == 1U);
	tslave = -1;
	printf("omci_model 'stock': passed\n");
}

static void do_wait(void)
{
	run(60, false);
}

/* MIB data sync 0 in service, with either model and a slave that counts */
static void test_audit(void)
{
	static const char there[] = "is 0, service still there, left alone (ME 268 result 0 mask 0x8000 "
				    "value 0x0100; ME 47 result 0 mask 0x1000 value 0x0100)";
	struct slave *s = &sl[0];

	for (int k = 0; k < 2; k++) {
		model_up(k, FTTR_DBA_STATIC, false, true, true);
		run(10, false);
		assert(ctx.onus[0].mib_counts && ctx.onus[0].audit_bp && !ctx.onus[0].audit_logged);

		/* Everything is there: said once, never provisioned again */
		s->sync = 0;
		assert(logged(do_wait, there) == 1U);
		s->sync = 3;
		run(60, false);
		s->sync = 0;
		assert(!logged(do_wait, there) && s->resets == 1U);

		/* Nothing is: once, and at the next poll of the counter */
		lose_mib(s);
		run(6, false);
		assert(s->resets == 2U);
		run(60, false);
		assert(s->resets == 2U && ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);

		/* One object missing or another one */
		*sim_find(s, 47, 0x0101) = s->obj[--s->objn];
		s->sync = 0;
		assert(logged(do_wait, "lost its MIB (ME 47 result 5 ") == 1U && s->resets == 3U);
		sim_find(s, 268, 0x0100)->val = 0x0101;
		s->sync = 0;
		assert(logged(do_wait, "lost its MIB (ME 268 result 0 mask 0x8000 value 0x0101,") == 1U);
		assert(s->resets == 4U && ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);

		/* Result 0 without the attribute says nothing */
		s->no_attr = true;
		s->sync = 0;
		assert(logged(do_wait, "no usable answer about its service, left alone (ME 268 result 0 mask 0x0000") == 1U);
		run(600, false);
		assert(s->resets == 4U && !logged(do_wait, "MIB"));
		s->no_attr = false;
		s->all_attr = true;
		run(60, false);
		assert(s->resets == 4U);
		s->all_attr = false;

		/* No answer at all neither */
		s->mute_me = 268;
		s->mute_get = true;
		assert(logged(do_wait, "without an answer") == 1U && s->resets == 4U);
		s->mute_me = 0;

		/* A value that is wrong however often it is provisioned: not for ever */
		s->echo = true;
		for (int i = 0; i < 3600; i++) {
			s->sync = 0;
			run(1, false);
		}
		assert(s->resets > 4U && s->resets <= 4U + 7U * FTTR_OMCI_MAX_TRIES);
		assert(ctx.onus[0].audit_logged & OMCI_AUDIT_GIVEN_UP);
		s->echo = false;
	}

	/* Hard to provision at first: a lost MIB still gets all tries, at once */
	model_up(false, FTTR_DBA_STATIC, false, true, true);
	run(10, false);
	ctx.onus[0].prov_tries = FTTR_OMCI_MAX_TRIES;
	lose_mib(s);
	run(6, false);
	assert(s->resets == 2U && ctx.onus[0].prov_tries == 1U);
	/* Lost again and again: five runs, then one more after ten minutes */
	for (int i = 0; i < 8; i++) {
		run(30, false);
		lose_mib(s);
	}
	run(30, false);
	assert(s->resets == 1U + FTTR_AUDIT_MAX_RUNS);
	run(FTTR_AUDIT_FRESH_SEC, false);
	assert(s->resets == 2U + FTTR_AUDIT_MAX_RUNS && ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);

	/* The bridge port was refused when it was provisioned: not asked for */
	model_up(false, FTTR_DBA_STATIC, false, true, true);
	ctx.onus[0].audit_bp = false;
	*sim_find(s, 47, 0x0101) = s->obj[--s->objn];
	s->sync = 0;
	run(60, false);
	assert(s->resets == 1U && ctx.onus[0].audit_logged == OMCI_AUDIT_THERE);
	printf("MIB audit: passed\n");
}

static bool diag_wait(int sec)
{
	const unsigned int n = diag_n;

	for (int i = 0; i < sec && diag_n == n; i++)
		run(1, false);
	return diag_n == n + 1U;
}

/* ubus omci_get */
static void test_omci_get(void)
{
	struct fttr_onu *o = &ctx.onus[0];
	const struct fttr_diag_step *a = &ctx.diag.step[0];
	unsigned int n;

	hw_start(false, FTTR_URX_AUTO, FTTR_DBA_STATIC);
	assert(omci_olt_diag_get(&ctx, 0, 0x49, 268, 0x100, 0x8000) == -ENOENT);
	model_up(false, FTTR_DBA_STATIC, false, true, true);
	assert(omci_olt_diag_get(&ctx, FTTR_MAX_ONUS, 0x49, 268, 0x100, 0x8000) == -EINVAL);
	assert(omci_olt_diag_get(&ctx, UINT32_MAX, 0x49, 268, 0x100, 0x8000) == -EINVAL);
	assert(omci_olt_diag_get(&ctx, 1, 0x49, 268, 0x100, 0x8000) == -ENOENT);
	for (uint32_t act = 0; act <= 0x200U; act++)
		if (act != 0x49U && act != 0x5cU)
			assert(omci_olt_diag_get(&ctx, 0, act, 268, 0x100, 0x8000) == -EINVAL);
	assert(omci_olt_diag_get(&ctx, 0, 0x49, 0, 0x100, 0x8000) == -EINVAL);
	assert(omci_olt_diag_get(&ctx, 0, 0x49, 0x10000, 0x100, 0x8000) == -EINVAL);
	assert(omci_olt_diag_get(&ctx, 0, 0x49, 268, 0x10000, 0x8000) == -EINVAL);
	assert(omci_olt_diag_get(&ctx, 0, 0x49, 268, 0x100, 0) == -EINVAL);
	assert(omci_olt_diag_get(&ctx, 0, 0x49, 268, 0x100, 0x10000) == -EINVAL);
	assert(!ctx.diag.busy);

	tslave = 0;
	tn = 0;
	diag_n = 0;
	run(2, false);
	n = sl[0].resets;
	assert(!omci_olt_diag_get(&ctx, 0, 0x49, 268, 0x100, 0x8000));
	assert(omci_olt_diag_get(&ctx, 0, 0x49, 268, 0x100, 0x8000) == -EBUSY);
	assert(diag_wait(2) && !diag_rc && a->answered && !a->c[0]);
	assert(get16(&a->c[1]) == 0x8000U && get16(&a->c[3]) == 0x0100U);
	assert(!omci_olt_diag_get(&ctx, 0, 0x49, 268, 0x123, 0x8000));
	assert(diag_wait(2) && !diag_rc && a->c[0] == 5U);
	assert(!omci_olt_diag_get(&ctx, 0, 0x5c, 341, 0x100, 0x3c00));
	assert(diag_wait(2) && !diag_rc && a->c[0] == 5U && tcount(false, 28, 341) == 1U);

	/* It waits for the poll in flight, and the next poll for it */
	run(1, false);
	while (rxn)
		omci_olt_handle_rx(&ctx);
	o->poll_due = false;
	assert(!omci_olt_poll_onu_telemetry(&ctx, o) && rxn == 1U);
	assert(!omci_olt_diag_get(&ctx, 0, 0x49, 47, 0x101, 0x1000) && rxn == 1U && !ctx.diag.sent);
	omci_olt_handle_rx(&ctx);
	assert(!ctx.diag.busy && !diag_rc && get16(&a->c[3]) == 0x0100U);
	assert(!omci_olt_diag_get(&ctx, 0, 0x49, 47, 0x101, 0x1000) && rxn == 1U);
	assert(omci_olt_poll_onu_telemetry(&ctx, o) == -EAGAIN && rxn == 1U && o->poll_due);
	omci_olt_handle_rx(&ctx);
	assert(!ctx.diag.busy);
	/* That poll goes ahead of another request */
	assert(!omci_olt_diag_get(&ctx, 0, 0x49, 47, 0x101, 0x1000) && !rxn && ctx.diag.busy);
	assert(!omci_olt_poll_onu_telemetry(&ctx, o) && rxn == 1U);
	omci_olt_handle_rx(&ctx);
	assert(!ctx.diag.busy && !diag_rc);

	/* No answer: sent twice */
	sl[0].mute_me = 45;
	tn = 0;
	assert(!omci_olt_diag_get(&ctx, 0, 0x49, 45, 1, 0x8000));
	assert(diag_wait(5) && diag_rc == -ETIMEDOUT && !a->answered && tcount(false, 9, 45) == 2U);
	sl[0].mute_me = 0;

	/* Asked without a pause: the telemetry goes on, a lost MIB is found */
	n = sl[0].resets;
	o->poll_due = false;
	run(4, false);
	lose_mib(&sl[0]);
	for (unsigned int i = 0; i < 800U && sl[0].resets == n; i++) {
		if (!ctx.diag.busy)
			(void)omci_olt_diag_get(&ctx, 0, 0x49, 45, 1, 0x8000);
		sim_usleep(10000);
		omci_olt_handle_rx(&ctx);
		if (i % 25U == 0)
			(void)omci_olt_provision_tick(&ctx);
		if (i % 200U == 0)
			(void)zx201_olt_poll_ploam_and_ranging(&ctx);
	}
	assert(sl[0].resets == n + 1U && !ctx.diag.busy);
	run(20, false);

	/* Not the answer: another instance, another action, an old transaction */
	assert(o->state == ONU_STATE_OMCI_SYNCED && !rxn);
	o->poll_due = false;
	run(1, false);
	assert(!omci_olt_diag_get(&ctx, 0, 0x49, 45, 1, 0x8000) && rxn == 1U);
	for (int i = 0; i < 3; i++) {
		struct zx201_omci_frame *f = &rxq[0], good = rxq[0];

		if (i == 0)
			f->me_inst_be ^= htons(1);
		else if (i == 1)
			f->msg_type ^= 1U;
		else
			f->tc_id_be ^= htons(1);
		omci_olt_handle_rx(&ctx);
		assert(ctx.diag.busy && !a->answered && !rxn);
		rxq[rxn++] = good;
	}
	omci_olt_handle_rx(&ctx);
	assert(!ctx.diag.busy && a->answered);
	n = sl[0].resets;

	/* A new provisioning run does not wait, and nothing is asked during it */
	assert(!omci_olt_diag_get(&ctx, 0, 0x49, 45, 1, 0x8000) && ctx.diag.busy);
	diag_n = 0;
	assert(!omci_olt_provision_onu(&ctx, o));
	assert(diag_n == 1U && diag_rc == -EAGAIN);
	assert(omci_olt_diag_get(&ctx, 0, 0x49, 268, 0x100, 0x8000) == -EBUSY);
	assert(omci_olt_diag_pm(&ctx, 0, 1) == -EBUSY);
	run(20, false);
	/* Nor is one left open when the slave goes */
	sl[0].mute_me = 45;
	o->poll_due = false;
	run(1, false);
	assert(!omci_olt_diag_get(&ctx, 0, 0x49, 45, 1, 0x8000));
	diag_n = 0;
	assert(!zx201_olt_isolate_onu(&ctx, 0, true));
	assert(diag_n == 1U && diag_rc == -EAGAIN && !ctx.diag.busy);
	tslave = -1;
	assert(sl[0].resets == n + 1U);

	/* The fibre goes dark, or FTTR is switched off by a reload */
	for (int k = 0; k < 2; k++) {
		model_up(false, FTTR_DBA_STATIC, false, true, true);
		run(1, false);
		o->poll_due = false;
		sl[0].mute_me = 45;
		assert(!omci_olt_diag_pm(&ctx, 0, 1) && diag_wait(5) && o->pm_have == 3U);
		diag_n = 0;
		assert(!omci_olt_diag_get(&ctx, 0, 0x49, 45, 1, 0x8000));
		if (k)
			o->online = false;
		else
			zx201_onu_silent(&ctx, o);
		(void)omci_olt_provision_tick(&ctx);
		assert(diag_n == 1U && diag_rc == -EAGAIN && !ctx.diag.busy);
		assert(omci_olt_diag_get(&ctx, 0, 0x49, 45, 1, 0x8000) == -ENOENT);
		if (!k)
			assert(!o->pm_have && o->pm_gone);
	}
	printf("omci_get: passed\n");
}

/* ubus omci_pm: only ME 341 and ME 296 change, and that is no lost MIB */
static void test_omci_pm(void)
{
	struct fttr_onu *o = &ctx.onus[0];
	uint64_t v[4];

	for (int k = 0; k < 4; k++) {
		const bool counts = k & 2;
		uint8_t sync;

		model_up(k & 1, FTTR_DBA_STATIC, false, counts, true);
		run(10, false);
		assert(omci_olt_diag_pm(&ctx, FTTR_MAX_ONUS, 1) == -EINVAL);
		assert(omci_olt_diag_pm(&ctx, 1, 1) == -ENOENT);
		assert(omci_olt_diag_pm(&ctx, 0, -1) == 1 && !o->pm_gone);
		sync = sl[0].sync;
		tslave = 0;
		tn = 0;
		assert(!omci_olt_diag_pm(&ctx, 0, 1));
		assert(diag_wait(5) && !diag_rc && o->pm_have == 3U && ctx.diag.n == 4U);
		assert(sl[0].sync == (uint8_t)(sync + (counts ? 2 : 0)));
		assert(tcount(false, 4, 341) == 1U && tcount(false, 4, 296) == 1U);
		for (unsigned int i = 0; i < tn; i++) {
			const struct tmsg *t = &tlog[i];
			const uint8_t act = t->type & 0x1fU;

			assert(!t->ploam && (act == 9U || t->me == 341U || t->me == 296U));
			assert(act != 4U || !memcmp(t->c, (const uint8_t[32]){ 0 }, 32));
			assert(t->me != 341U || t->inst == 0x0100U);
			assert(t->me != 296U || t->inst == 0x0101U);
		}
		assert(ctx.diag.step[2].me == 341U && ctx.diag.step[3].me == 296U);
		assert(omci_olt_pm_decode(341, ctx.diag.step[2].c, v) == 15U);
		assert(v[0] == 0x01020304U && v[1] == 0x05060708U);
		assert(v[2] == 0x090a0b0c0d0e0f10ULL && v[3] == 0x1112131415161718ULL);
		assert(omci_olt_pm_decode(296, ctx.diag.step[3].c, v) == 15U);
		assert(v[0] == 0x01020304U && v[3] == 0x0d0e0f10U);

		/* Created already: read only. The counter falls back to 0 */
		run(20, false);
		sl[0].sync = 0;
		run(60, false);
		tn = 0;
		assert(!omci_olt_diag_pm(&ctx, 0, 1) && diag_wait(5) && !diag_rc && ctx.diag.n == 2U);
		assert(!omci_olt_diag_pm(&ctx, 0, -1) && diag_wait(5) && !diag_rc && ctx.diag.n == 2U);
		assert(!tcount(false, 4, 341) && !tcount(false, 4, 296) && tcount(false, 28, 341) == 2U);
		run(120, false);
		assert(sl[0].resets == 1U && o->pm_have == 3U);

		/* It lost its MIB just before our Create or Delete made it count */
		for (int en = 0; en < 2; en++) {
			const unsigned int n = sl[0].resets;

			lose_mib(&sl[0]);
			o->pm_have = 0;
			sl[0].sync = 1;
			assert(!omci_olt_diag_pm(&ctx, 0, en) && diag_wait(5));
			run(8, false);
			assert(sl[0].resets == n + 1U);
			run(20, false);
			assert(o->state == ONU_STATE_OMCI_SYNCED && !o->audit_pm && sl[0].resets == n + 1U);
		}
		sl[0].resets = 1;
		assert(!omci_olt_diag_pm(&ctx, 0, 1) && diag_wait(5) && o->pm_have == 3U);

		/* The next run takes them away */
		o->state = ONU_STATE_O5_OPERATION;
		assert(!omci_olt_provision_onu(&ctx, o));
		run(20, false);
		assert(!o->pm_have && o->pm_gone && omci_olt_diag_pm(&ctx, 0, -1) == 1 && o->pm_gone);
		assert(!omci_olt_diag_pm(&ctx, 0, 1) && diag_wait(5) && !diag_rc && o->pm_have == 3U);
		assert(!o->pm_gone);

		/* Gone behind our back: the read says so, enable brings it back */
		*sim_find(&sl[0], 341, 0x0100) = sl[0].obj[--sl[0].objn];
		assert(!omci_olt_diag_pm(&ctx, 0, -1) && diag_wait(5) && ctx.diag.step[0].c[0] == 5U);
		assert(o->pm_have == 2U && !omci_olt_pm_decode(341, ctx.diag.step[0].c, v));
		assert(!omci_olt_diag_pm(&ctx, 0, 1) && diag_wait(5) && ctx.diag.n == 3U && o->pm_have == 3U);

		assert(!omci_olt_diag_pm(&ctx, 0, 0) && diag_wait(5) && !diag_rc && !o->pm_have);
		assert(!sim_find(&sl[0], 341, 0x0100) && !sim_find(&sl[0], 296, 0x0101));
		assert(omci_olt_diag_pm(&ctx, 0, -1) == 1);
		run(120, false);
		assert(sl[0].resets == 2U && o->state == ONU_STATE_OMCI_SYNCED);
		tslave = -1;
	}

	/* Only what the answer has, and never past its 25 bytes */
	assert(omci_olt_pm_decode(341, (const uint8_t[32]){ 0, 0x20, 0, 0, 0, 1, 0 }, v) == 1U && v[0] == 256U);
	assert(!omci_olt_pm_decode(341, (const uint8_t[32]){ 0 }, v));
	assert(!omci_olt_pm_decode(341, (const uint8_t[32]){ 5, 0x3c, 0 }, v));
	assert(!omci_olt_pm_decode(268, (const uint8_t[32]){ 0, 0x3c, 0 }, v));
	assert(omci_olt_pm_decode(341, (const uint8_t[32]){ 0, 0xfc, 0 }, v) == 7U);
	assert(omci_olt_pm_decode(341, (const uint8_t[32]){ 0, 0xff, 0xff }, v) == 7U);
	assert(omci_olt_pm_decode(296, (const uint8_t[32]){ 0, 0xff, 0xff }, v) == 15U);
	printf("omci_pm: passed\n");
}

static void gasp(int i)
{
	if (regs[ZX201_REG_URX_RXCFG] & 1U << 8)
		regs[ZX201_REG_URX_GASP] |= 1U << sl[i].id;
	else
		sl[i].gasp = true;
	run(2, false);
	assert(!sl[i].gasp && !regs[ZX201_REG_URX_GASP]);
}

static void test_no_light(bool native, uint8_t dba_mode)
{
	const bool hw = dba_mode == FTTR_DBA_HW;
	int t, t2;

	/* One of two: gone in seconds, the other one stays, back on its own */
	two_up(native, dba_mode);
	sl[1].cut = true;
	t = offline_after(1, 60);
	assert(t >= 5 && t <= 9 && ctx.onus[1].offline_why == FTTR_OFFLINE_SILENT);
	run(60, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && sl[0].regs == 1U);
	sl[1].cut = false;
	sl[1].st = 3;
	run(60, false);
	assert(ctx.onus[1].state == ONU_STATE_OMCI_SYNCED && sl[1].regs == 2U);
	assert(ctx.onus[1].offline_why == FTTR_OFFLINE_OTHER && !laser_restarts);

	/* Light away for up to 3 s at a time, or the alarm bits while bursts or
	 * only answers still arrive: it stays
	 */
	for (int n = 0; n < 40; n++) {
		sl[1].cut = true;
		run(1 + n % 3, false);
		sl[1].cut = false;
		run(1, false);
	}
	sl[1].alm = ZX201_URX_ALARM_LOSI | ZX201_URX_ALARM_LOFI;
	run(120, false);
	assert(ctx.onus[1].online && sl[1].regs == 2U);
	sl[1].alm = 0;
	run(5, false);

	/* A dying gasp alone changes nothing; followed by silence it is the reason */
	gasp(1);
	run(60, false);
	assert(ctx.onus[1].online && ctx.onus[1].gasp_mono);
	sl[1].cut = true;
	(void)offline_after(1, 60);
	assert(!ctx.onus[1].online && ctx.onus[1].offline_why == FTTR_OFFLINE_SILENT);
	sl[1].cut = false;
	sl[1].st = 3;
	run(60, false);
	assert(ctx.onus[1].online && !ctx.onus[1].gasp_mono);
	sl[1].cut = true;
	gasp(1);
	(void)offline_after(1, 60);
	assert(!ctx.onus[1].online && ctx.onus[1].offline_why == FTTR_OFFLINE_POWER);
	assert(ctx.onus[0].online && sl[0].regs == 1U && !laser_restarts && !ctx.dba_fallbacks);

	/* The last one */
	sl[0].cut = true;
	t2 = offline_after(0, 60);
	assert(t2 >= 5 && t2 <= 9);

	/* Both together: with the hardware DBA the watchdog judges first */
	two_up(native, dba_mode);
	sl[0].cut = sl[1].cut = true;
	t2 = offline_after(0, 60);
	assert(t2 >= 5 && t2 <= 20 && ctx.dba_fallbacks == hw);
	run(3, false);
	assert(!ctx.onus[1].online);

	/* Never seen without the alarm (a word that does not work), and the
	 * laser off for a moment: as before
	 */
	two_up(native, dba_mode);
	ctx.onus[1].los_armed = false;
	sl[1].cut = true;
	run(8, false);
	assert(ctx.onus[1].online);
	assert(ctx.onus[0].los_armed);
	assert(!zx201_olt_set_laser(&ctx, false) && !ctx.onus[0].los_armed);
	printf("no light, %s receiver, %s DBA: offline after %d s\n",
	       native ? "native" : "2x", hw ? "hardware" : "static", t);
}

/* Its software hangs, or its bursts are never counted: offline as before, but
 * the reason is not "no light"
 */
static void test_hung(bool native, uint8_t dba_mode)
{
	int t, tk;

	two_up(native, dba_mode);
	sl[1].hung = true;
	t = offline_after(1, 60);
	assert(t >= 29 && t <= 35 && ctx.onus[1].offline_why == FTTR_OFFLINE_OTHER);

	/* A dying gasp, but it keeps sending: not the power either */
	two_up(native, dba_mode);
	gasp(1);
	sl[1].hung = true;
	(void)offline_after(1, 60);
	assert(!ctx.onus[1].online && ctx.onus[1].offline_why == FTTR_OFFLINE_OTHER);

	/* Held by its bursts first */
	two_up(native, dba_mode);
	ctx.cfg.keepalive_by_burst = true;
	sl[1].hung = true;
	tk = offline_after(1, 200);
	assert(tk >= 119 && tk <= 125 && ctx.onus[1].offline_why == FTTR_OFFLINE_OTHER);

	/* No light, without the alarm word: the counter tells */
	two_up(native, dba_mode);
	ctx.onus[1].los_armed = false;
	sl[1].cut = true;
	(void)offline_after(1, 60);
	assert(!ctx.onus[1].online && ctx.onus[1].offline_why == FTTR_OFFLINE_SILENT);

	/* Not one burst counted since it registered. Alone, so the laser would
	 * restart for it, see test_solo_omci_relock()
	 */
	hw_start(native, FTTR_URX_AUTO, dba_mode);
	sl[1].here = sl[1].hung = sl[1].uncounted = true;
	for (int i = 0; i < 60 && !ctx.onus[0].online; i++)
		run(1, false);
	assert(ctx.onus[0].online);
	ctx.onus[0].omci_relocks = FTTR_MAX_RELOCKS;
	(void)offline_after(0, 60);
	assert(!ctx.onus[0].online && ctx.onus[0].offline_why == FTTR_OFFLINE_OTHER);
	assert(!laser_restarts);
	printf("hung slave, %s receiver, %s DBA: offline after %d s, %d s with keepalive_by_burst\n",
	       native ? "native" : "2x", dba_mode == FTTR_DBA_HW ? "hardware" : "static", t, tk);
}

/* A lone slave whose OMCI stack wedges in O5: the laser is bounced and it
 * provisions again, without needing another slave in service.
 */
static void test_solo_omci_relock(void)
{
	start(FTTR_LOID_LEGACY, 0);
	sl[1].here = false;
	lose_mib(&sl[0]);
	sl[0].mute_me = 266U;
	cure_mute_on_relight = true;
	run(120, false);
	printf("solo OMCI wedge: %u laser restart(s), state %u, timeouts %u\n",
	       laser_restarts, ctx.onus[0].state, ctx.onus[0].omci_timeouts);
	assert(laser_restarts == 1U);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);
	assert(ctx.onus[0].omci_relocks == 0U);
}

/* A lone slave that loses its light before it is provisioned: its OMCI runs time
 * out too, but the laser stays on and the reason is kept
 */
static void test_solo_dark(void)
{
	hw_start(false, FTTR_URX_AUTO, FTTR_DBA_STATIC);
	sl[0].here = true;
	sl[0].mute_me = 266U;
	for (int i = 0; i < 60 && !ctx.onus[0].online; i++)
		run(1, false);
	run(5, false);
	assert(ctx.onus[0].online && ctx.onus[0].state == ONU_STATE_O5_OPERATION);
	assert(ctx.onus[0].omci_timeouts < FTTR_REREG_TIMEOUTS);
	sl[0].cut = true;
	(void)offline_after(0, 60);
	assert(!ctx.onus[0].online && ctx.onus[0].offline_why == FTTR_OFFLINE_SILENT);
	assert(!laser_restarts);
	unlink(ZX201_DBA_SAVE);
	unlink(ZX201_DBA_GUARD);
}

/* Permanently wedged lone slave must stop bouncing the laser after cap,
 * and a second synced slave must prevent laser relock altogether.
 */
static void test_solo_omci_relock_bounds(void)
{
	start(FTTR_LOID_LEGACY, 0);
	sl[1].here = false;
	lose_mib(&sl[0]);
	sl[0].mute_me = 266U;
	cure_mute_on_relight = false;
	run(3600, false);
	printf("solo OMCI permanent wedge: %u laser restart(s), omci_relocks %u\n",
	       laser_restarts, ctx.onus[0].omci_relocks);
	assert(laser_restarts <= FTTR_MAX_RELOCKS);
	assert(ctx.onus[0].omci_relocks == FTTR_MAX_RELOCKS);

	/* Second slave in service: wedged slave must not bounce the laser */
	start(FTTR_LOID_LEGACY, 0);
	lose_mib(&sl[0]);
	sl[0].mute_me = 266U;
	cure_mute_on_relight = false;
	run(600, false);
	printf("dual ONU (one synced, one wedged): %u laser restart(s)\n",
	       laser_restarts);
	assert(laser_restarts == 0U);
	assert(ctx.onus[1].state == ONU_STATE_OMCI_SYNCED);
}

int main(void)
{
	test_receiver();
	test_native_stock();
	test_dba_rates();
	test_sym_setup();
	for (int i = 0; i < 4; i++) {
		test_rates(FTTR_DBA_STATIC, i & 1, i & 2);
		test_rates(FTTR_DBA_HW, i & 1, i & 2);
	}
	test_dba_stall();
	test_no_light(false, FTTR_DBA_HW);
	test_no_light(false, FTTR_DBA_STATIC);
	test_no_light(true, FTTR_DBA_STATIC);
	sim_chip = 0xffffffffU;
	test_no_light(true, FTTR_DBA_STATIC);
	sim_chip = 0x201d0000U;
	test_hung(false, FTTR_DBA_HW);
	test_hung(false, FTTR_DBA_STATIC);
	test_hung(true, FTTR_DBA_STATIC);
	sim_chip = 0xffffffffU;
	test_hung(true, FTTR_DBA_STATIC);
	sim_chip = 0x201d0000U;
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
	test_messages();
	test_diag();
	test_omci_stock();
	test_audit();
	test_omci_get();
	test_omci_pm();
	test_auth_timeouts();
	test_solo_omci_relock();
	test_solo_omci_relock_bounds();
	test_solo_dark();
	printf("test_rereg: all passed\n");
	return 0;
}
