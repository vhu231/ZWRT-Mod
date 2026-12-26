/* SPDX-License-Identifier: GPL-2.0-only */
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <uci.h>
#include <libubox/blobmsg_json.h>
#include <libubox/uloop.h>
#include <libubus.h>

#include "zte_fttrd.h"

static struct fttr_ctx g_ctx;
static struct ubus_context *g_ubus;
static struct uloop_fd g_omci_ufd;
static struct uloop_timeout g_poll_timer;

/* Repeats OMCI requests that went unanswered while a slave is provisioned */
static void prov_timer_cb(struct uloop_timeout *t)
{
	if (omci_olt_provision_tick(&g_ctx))
		uloop_timeout_set(t, 250);
}

static struct uloop_timeout g_prov_timer = { .cb = prov_timer_cb };

static bool write_sysfs_str(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	size_t len;
	ssize_t n;

	if (fd < 0)
		return false;
	len = strlen(val);
	n = write(fd, val, len);
	close(fd);
	return n == (ssize_t)len;
}

/*
 * Hardware upstream changes how the NPU takes every frame from the slave
 * ONUs. Should the unit go down right after it is switched on, a marker that
 * outlives the reboot records it, so that the unit cannot end up in a reboot
 * loop:
 *  - the first bad start is retried at once on the next boot;
 *  - after FTTR_UP_HW_HOLD_TRIPS bad starts in a row the feature is held off;
 *  - a held unit tries again once per boot, after the boot has been up for
 *    FTTR_UP_HW_RETRY_UPTIME_S, until FTTR_UP_HW_MAX_TRIPS bad starts in a
 *    row; then it stays off until the FTTR configuration is loaded again.
 * The marker goes away once the unit has run with the feature for
 * FTTR_UP_HW_SETTLE_MS (that also clears the count), on a clean stop of an
 * armed daemon, and when the configuration is loaded again (any zte.fttr
 * reload, as before: a held unit is released and tries at once). A clean
 * reboot inside FTTR_UP_HW_SETTLE_MS of a try is a clean stop, so it clears
 * the count too; only a start that never stops cleanly counts. The count of all
 * bad starts and the time of the last one are kept in FTTR_UP_HW_HISTORY,
 * which is written only when a bad start is found.
 */
#define FTTR_UP_HW_MARKER	"/etc/zte_fttr.hw_upstream.arming"
#define FTTR_UP_HW_HISTORY	"/etc/zte_fttr.hw_upstream.trips"
#define FTTR_UP_HW_SETTLE_MS	(180 * 1000)
#define FTTR_UP_HW_HOLD_TRIPS	2U
#define FTTR_UP_HW_MAX_TRIPS	4U
#define FTTR_UP_HW_RETRY_UPTIME_S	600

static struct uloop_timeout g_up_hw_timer;
static struct uloop_timeout g_up_hw_retry_timer;
static struct fttr_ctx *g_up_hw_ctx;

static bool read_boot_id(char *buf, size_t len)
{
	int fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return false;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = '\0';
	buf[strcspn(buf, "\r\n")] = '\0';
	return buf[0] != '\0';
}

static int64_t fttr_boot_sec(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0)
		return 0;
	return (int64_t)ts.tv_sec;
}

static ssize_t read_small_file(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	buf[0] = '\0';
	if (fd < 0)
		return -1;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = '\0';
	return n;
}

/* Value of "key=" at the start of a line, or NULL */
static const char *kv_find(const char *text, const char *key, size_t *vlen)
{
	size_t klen = strlen(key);
	const char *p = text;

	while (p && *p) {
		if (!strncmp(p, key, klen) && p[klen] == '=') {
			p += klen + 1;
			*vlen = strcspn(p, "\r\n");
			return p;
		}
		p = strchr(p, '\n');
		if (p)
			p++;
	}
	return NULL;
}

static unsigned long long kv_ull(const char *text, const char *key)
{
	size_t vlen;
	const char *v = kv_find(text, key, &vlen);

	return v ? strtoull(v, NULL, 10) : 0ULL;
}

/* Written and synced as a whole, so that a cut mid-write leaves the old file */
static bool write_file_synced(const char *path, const char *text)
{
	char tmp[96];
	size_t len = strlen(text);
	int fd;

	snprintf(tmp, sizeof(tmp), "%s.new", path);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return false;
	if (write(fd, text, len) != (ssize_t)len || fsync(fd) != 0) {
		close(fd);
		unlink(tmp);
		return false;
	}
	close(fd);
	if (rename(tmp, path) != 0) {
		unlink(tmp);
		return false;
	}
	return true;
}

static bool up_hw_write_marker(const struct fttr_ctx *ctx, const char *boot,
			       const char *state)
{
	char text[192];

	snprintf(text, sizeof(text), "boot=%s\nstate=%s\ntrips=%u\n",
		 boot, state, ctx->up_hw_trips);
	return write_file_synced(FTTR_UP_HW_MARKER, text);
}

static void up_hw_load_history(struct fttr_ctx *ctx)
{
	char text[128];

	if (read_small_file(FTTR_UP_HW_HISTORY, text, sizeof(text)) <= 0)
		return;
	ctx->up_hw_trips_total = (uint32_t)kv_ull(text, "total");
	ctx->up_hw_last_trip = (int64_t)kv_ull(text, "last");
}

static void up_hw_record_trip(struct fttr_ctx *ctx)
{
	char text[128];

	ctx->up_hw_trips++;
	ctx->up_hw_trips_total++;
	ctx->up_hw_last_trip = (int64_t)time(NULL);
	snprintf(text, sizeof(text), "total=%u\nlast=%lld\n",
		 ctx->up_hw_trips_total, (long long)ctx->up_hw_last_trip);
	(void)write_file_synced(FTTR_UP_HW_HISTORY, text);
}

static void up_hw_settled_cb(struct uloop_timeout *t)
{
	(void)t;
	unlink(FTTR_UP_HW_MARKER);
	if (g_up_hw_ctx)
		g_up_hw_ctx->up_hw_trips = 0;
}

static void up_hw_retry_cb(struct uloop_timeout *t)
{
	struct fttr_ctx *ctx = g_up_hw_ctx;

	(void)t;
	if (!ctx || !ctx->up_hw_tripped)
		return;
	ctx->up_hw_retry_due = true;
	fprintf(stderr,
		"zte-fttrd: hardware upstream held after %u bad starts; the unit has been up for %ds, trying once more\n",
		ctx->up_hw_trips, FTTR_UP_HW_RETRY_UPTIME_S);
	fttr_sync_datapath_sysfs(ctx, true);
}

/* Held: one more try in this boot once it has been up long enough */
static void up_hw_hold(struct fttr_ctx *ctx, bool may_retry)
{
	int64_t now = fttr_boot_sec(), wait_s;

	ctx->up_hw_tripped = true;
	ctx->up_hw_retry_due = false;
	uloop_timeout_cancel(&g_up_hw_retry_timer);
	if (!may_retry || ctx->up_hw_trips >= FTTR_UP_HW_MAX_TRIPS) {
		ctx->up_hw_retry_at = -1;
		return;
	}
	ctx->up_hw_retry_at = now < FTTR_UP_HW_RETRY_UPTIME_S ?
			      FTTR_UP_HW_RETRY_UPTIME_S : now;
	wait_s = ctx->up_hw_retry_at - now;
	g_up_hw_retry_timer.cb = up_hw_retry_cb;
	uloop_timeout_set(&g_up_hw_retry_timer, (int)(wait_s * 1000 + 1000));
}

static void fttr_up_hw_guard_reset(struct fttr_ctx *ctx)
{
	uloop_timeout_cancel(&g_up_hw_timer);
	uloop_timeout_cancel(&g_up_hw_retry_timer);
	unlink(FTTR_UP_HW_MARKER);
	ctx->up_hw_armed = false;
	ctx->up_hw_tripped = false;
	ctx->up_hw_retry_due = false;
	ctx->up_hw_trips = 0;
	ctx->up_hw_retry_at = -1;
	/* The marker is gone: nothing left to read from the last boot */
	ctx->up_hw_checked = true;
}

/* First look at the marker since the daemon started: was the last boot bad? */
static void up_hw_check_marker(struct fttr_ctx *ctx, const char *now)
{
	char text[192], boot[64] = "", state[16] = "armed";
	const char *v;
	size_t vlen;

	ctx->up_hw_checked = true;
	if (read_small_file(FTTR_UP_HW_MARKER, text, sizeof(text)) < 0)
		return;

	v = kv_find(text, "boot", &vlen);
	if (v) {
		snprintf(boot, sizeof(boot), "%.*s", (int)vlen, v);
		v = kv_find(text, "state", &vlen);
		if (v)
			snprintf(state, sizeof(state), "%.*s", (int)vlen, v);
		ctx->up_hw_trips = (uint32_t)kv_ull(text, "trips");
	} else {
		/* Marker of an older zte-fttrd: the boot id alone, armed */
		vlen = strcspn(text, "\r\n");
		if (vlen >= sizeof(boot))
			vlen = sizeof(boot) - 1;
		memcpy(boot, text, vlen);
		boot[vlen] = '\0';
		ctx->up_hw_trips = 0;
	}

	if (!strcmp(state, "held")) {
		fprintf(stderr,
			"zte-fttrd: hardware upstream is held after %u bad starts in a row\n",
			ctx->up_hw_trips);
		up_hw_hold(ctx, true);
		return;
	}
	/* Armed in this boot: only this daemon was started again */
	if (now[0] && !strcmp(now, boot))
		return;

	up_hw_record_trip(ctx);
	if (ctx->up_hw_trips < FTTR_UP_HW_HOLD_TRIPS) {
		fprintf(stderr,
			"zte-fttrd: the unit went down right after hardware upstream was switched on (%u in a row); trying again\n",
			ctx->up_hw_trips);
		return;
	}
	if (!up_hw_write_marker(ctx, now[0] ? now : "unknown", "held"))
		fprintf(stderr, "zte-fttrd: cannot write %s\n", FTTR_UP_HW_MARKER);
	up_hw_hold(ctx, true);
	if (ctx->up_hw_retry_at >= 0)
		fprintf(stderr,
			"zte-fttrd: the unit went down right after hardware upstream was switched on (%u in a row); it stays off and is tried again once the unit has been up for %ds\n",
			ctx->up_hw_trips, FTTR_UP_HW_RETRY_UPTIME_S);
	else
		fprintf(stderr,
			"zte-fttrd: the unit went down right after hardware upstream was switched on (%u in a row); it stays off until the FTTR configuration is saved again\n",
			ctx->up_hw_trips);
}

static bool fttr_up_hw_allowed(struct fttr_ctx *ctx)
{
	char now[64] = "";

	if (!ctx->cfg.hw_upstream)
		return false;
	if (ctx->up_hw_armed)
		return true;

	g_up_hw_ctx = ctx;
	(void)read_boot_id(now, sizeof(now));
	if (!ctx->up_hw_checked)
		up_hw_check_marker(ctx, now);
	if (ctx->up_hw_tripped && !ctx->up_hw_retry_due)
		return false;

	if (!now[0] || !up_hw_write_marker(ctx, now, "armed")) {
		/* Nothing would keep it off after a bad start: leave it off */
		unlink(FTTR_UP_HW_MARKER);
		up_hw_hold(ctx, false);
		fprintf(stderr,
			"zte-fttrd: cannot write %s; hardware upstream stays off until the FTTR configuration is saved again\n",
			FTTR_UP_HW_MARKER);
		return false;
	}
	ctx->up_hw_tripped = false;
	ctx->up_hw_retry_due = false;
	ctx->up_hw_retry_at = -1;
	g_up_hw_timer.cb = up_hw_settled_cb;
	uloop_timeout_set(&g_up_hw_timer, FTTR_UP_HW_SETTLE_MS);
	ctx->up_hw_armed = true;
	return true;
}

#define FTTR_UP_HW		"/sys/class/net/fttr0/device/fttr_up_hw"
#define FTTR_UP_HW_ACTIVE	"/sys/class/net/fttr0/device/fttr_up_hw_active"
#define FTTR_UP_HW_CHECK_S	60

static int fttr_up_hw_write(bool on)
{
	int fd = open(FTTR_UP_HW, O_WRONLY | O_CLOEXEC);
	int err = 0;

	if (fd < 0)
		return errno;
	if (write(fd, on ? "1\n" : "0\n", 2) < 0)
		err = errno;
	close(fd);
	return err;
}

/* Is upstream from the slave ONUs on the NPU right now? */
static bool fttr_up_hw_active(void)
{
	int fd = open(FTTR_UP_HW_ACTIVE, O_RDONLY | O_CLOEXEC);
	char c = '0';

	if (fd < 0)
		return false;
	if (read(fd, &c, 1) != 1)
		c = '0';
	close(fd);
	return c == '1';
}

static const char *fttr_up_hw_error(int err)
{
	switch (err) {
	case 0:
		return "inactive";
	case EOPNOTSUPP:
		return "unsupported";
	case ENETDOWN:
		return "fttr0_down";
	case EBUSY:
		return "client_isolate";
	case ENOENT:
		return "no_driver";
	default:
		return strerror(err);
	}
}

/*
 * Known unicast from the slave ONUs is forwarded by the NPU, not the CPU. The
 * driver takes 1 without an error only when that is really so; it keeps the
 * request, and while it is not so the write is repeated to learn why. The
 * reboot guard above may hold the request back.
 */
static void fttr_sync_hw_upstream(struct fttr_ctx *ctx, bool force)
{
	bool on = fttr_up_hw_allowed(ctx);
	int64_t now = fttr_mono_sec();
	int err;

	if (!force && ctx->sysfs_synced && on == ctx->last_hw_upstream) {
		if (!on || now < ctx->hw_upstream_next)
			return;
		if (fttr_up_hw_active()) {
			ctx->hw_upstream_err = 0;
			ctx->hw_upstream_next = now + FTTR_UP_HW_CHECK_S;
			return;
		}
	}
	err = fttr_up_hw_write(on);
	if (on && err && err != ctx->hw_upstream_err)
		fprintf(stderr, "zte-fttrd: hw_upstream is on but not active (%s); upstream stays on the CPU\n",
			fttr_up_hw_error(err));
	ctx->hw_upstream_err = err;
	ctx->last_hw_upstream = on;
	ctx->hw_upstream_next = now + FTTR_UP_HW_CHECK_S;
}

/* Copies of a multicast group for the slaves follow the upstream path */
static void fttr_sync_mcast_fttr(struct fttr_ctx *ctx, bool force)
{
	bool active = ctx->last_hw_upstream && fttr_up_hw_active() &&
		      !ctx->mcast_uc;

	if (!force && ctx->sysfs_synced && active == ctx->up_hw_active)
		return;
	(void)write_sysfs_str("/sys/module/npu/parameters/mcast_fttr",
			      active ? "1\n" : "0\n");
	ctx->up_hw_active = active;
}

#define FTTR_MC_GEM_SYSFS	"/sys/class/net/fttr0/device/fttr_mc_gem"
#define FTTR_MC_GEM_MARKER	"/var/run/zte-fttrd.mc_gem_fallback"

/* fttr_mc_gem as the kernel has it, or -1 */
static long fttr_mc_gem_read(void)
{
	char buf[32];

	if (read_small_file(FTTR_MC_GEM_SYSFS, buf, sizeof(buf)) <= 0)
		return -1;
	return strtol(buf, NULL, 0);
}

/* Undo a fallback: 0x0ffd back to 0x0fff, unless changed by hand since */
static bool fttr_mc_gem_restore(void)
{
	long cur = fttr_mc_gem_read();

	/* Not written (fttr0 down, zfp-fttr off): the caller tries again */
	if (cur == 0x0ffdL && !write_sysfs_str(FTTR_MC_GEM_SYSFS, "0x0fff\n"))
		return false;
	unlink(FTTR_MC_GEM_MARKER);
	return true;
}

/*
 * The kernel sends every hardware multicast copy for the slaves on one GEM
 * (fttr_mc_gem, 0x0fff like stock); a GPON downstream copy reaches all of
 * them, and each drops a GEM it lacks. A slave without 0x0fff (refused or
 * unanswered in omci_olt.c) would lose those copies, so while one is in
 * service the copies go on 0x0ffd, which every slave in service has (a
 * must step), and back on 0x0fff once none is left. Stock keeps 0x0fff
 * whatever the slave answered; this fallback is ours and changes nothing
 * while every slave takes 0x0fff. Only 0x0fff is lowered: 0 (copies on
 * 0x0ffe) or 0x0ffd set by hand stay. The marker keeps "lowered by us"
 * across a daemon restart.
 */
static void fttr_sync_mc_gem(struct fttr_ctx *ctx, bool lack)
{
	int fd;

	if (!lack) {
		if (ctx->mcgem_fallback && fttr_mc_gem_restore()) {
			ctx->mcgem_fallback = false;
			fprintf(stderr, "zte-fttrd: every slave has multicast GEM 0x0fff: hardware multicast copies on 0x0fff\n");
		}
		return;
	}
	/* Checked every time: a driver reload brings back the boot value */
	if (fttr_mc_gem_read() != 0x0fffL ||
	    !write_sysfs_str(FTTR_MC_GEM_SYSFS, "0x0ffd\n"))
		return;
	fd = open(FTTR_MC_GEM_MARKER, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd >= 0)
		close(fd);
	if (!ctx->mcgem_fallback)
		fprintf(stderr, "zte-fttrd: a slave lacks multicast GEM 0x0fff: hardware multicast copies on 0x0ffd\n");
	ctx->mcgem_fallback = true;
}

#define FTTR_MC_UC_SYSFS	"/sys/class/net/fttr0/brport/multicast_to_unicast"

/*
 * The stock G1615 bridge learns a multicast group only while its own
 * configuration has a bridged WAN (cspd set_brige_wan_exist() sets the flag
 * sub_handle_report() in its kernel checks). As an FTTR slave it has none: it
 * forwards the report but learns nothing, and br_multicast_ipv4_rcv() then
 * drops every frame to a multicast MAC, except for 224.0.0.x and a few fixed
 * groups. A frame to the client's own MAC passes as plain unicast.
 *
 * The G2715V6 sets the same flag from the same place in its cspd; its kernel
 * could not be read, so that it drops the frames too is assumed. Unicast
 * reaches the clients either way. The equipment ID may carry a prefix or the
 * hardware version.
 */
static bool fttr_onu_drops_mcast(const struct fttr_onu *o)
{
	return strstr(o->model, "G1615") || strstr(o->model, "G2715");
}

/*
 * Send multicast to each listener's MAC on fttr0. The bridge does so for
 * groups in its MDB, that is with snooping on and a querier, which the IPTV
 * proxy brings along. Hardware copies keep the multicast MAC, so mcast_fttr
 * goes off meanwhile (fttr_sync_mcast_fttr); other ports stay in hardware.
 * Compared every time: the flag is lost when fttr0 leaves the bridge.
 */
static void fttr_sync_mcast_uc(struct fttr_ctx *ctx, bool need)
{
	char buf[8];

	if (ctx->cfg.mcast_unicast != FTTR_MC_UC_AUTO)
		need = ctx->cfg.mcast_unicast == FTTR_MC_UC_ON;
	if (need != ctx->mcast_uc)
		fprintf(stderr, "zte-fttrd: multicast to the slaves goes %s\n",
			need ? "to each listener's MAC" : "out as multicast");
	/* Off: only undo what this daemon set */
	if ((need || ctx->mcast_uc) &&
	    read_small_file(FTTR_MC_UC_SYSFS, buf, sizeof(buf)) > 0 &&
	    (buf[0] == '1') != need)
		(void)write_sysfs_str(FTTR_MC_UC_SYSFS, need ? "1\n" : "0\n");
	ctx->mcast_uc = need;
}

void fttr_sync_datapath_sysfs(struct fttr_ctx *ctx, bool force)
{
	uint32_t mask = 0;
	bool mc_lack = false;
	bool mc_uc = false;
	char buf[24];

	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		if (fttr_onu_service_open(ctx, &ctx->onus[i])) {
			mask |= (1U << (ctx->onus[i].onu_id & 0x1fU));
			if (ctx->onus[i].omci_mcgem == FTTR_MCGEM_MISSING)
				mc_lack = true;
			if (fttr_onu_drops_mcast(&ctx->onus[i]))
				mc_uc = true;
		}
	}
	fttr_sync_mc_gem(ctx, mc_lack);
	fttr_sync_mcast_uc(ctx, mc_uc);

	fttr_sync_hw_upstream(ctx, force);
	fttr_sync_mcast_fttr(ctx, force);
	if (!force && ctx->sysfs_synced &&
	    mask == ctx->last_onu_mask &&
	    ctx->cfg.hairpin == ctx->last_hairpin)
		return;

	write_sysfs_str("/sys/class/net/fttr0/device/fttr_hairpin",
			ctx->cfg.hairpin ? "1\n" : "0\n");
	write_sysfs_str("/sys/class/net/fttr0/brport/hairpin_mode",
			ctx->cfg.hairpin ? "1\n" : "0\n");
	snprintf(buf, sizeof(buf), "0x%08x\n", mask);
	write_sysfs_str("/sys/class/net/fttr0/device/fttr_onu_mask", buf);

	ctx->last_onu_mask = mask;
	ctx->last_hairpin = ctx->cfg.hairpin;
	ctx->sysfs_synced = true;
}

void fttr_flush_onu_datapath(uint8_t onu_id)
{
	char buf[16];

	snprintf(buf, sizeof(buf), "%u\n", (unsigned int)onu_id);
	write_sysfs_str("/sys/class/net/fttr0/device/fttr_flush_onu", buf);
}

static int fttr_stop_hw_only(void)
{
	struct fttr_ctx tmp;
	int s;

	memset(&tmp, 0, sizeof(tmp));
	tmp.periph_fd = open("/dev/peripheral", O_RDWR | O_CLOEXEC);
	if (tmp.periph_fd >= 0) {
		(void)zx201_olt_set_laser(&tmp, false);
		(void)zx201_reg_write(&tmp, ZX201_REG_GPIO_OUT, 0U);
		close(tmp.periph_fd);
	} else {
		zx201_led_update(&tmp);
	}
	(void)fttr_up_hw_write(false);
	(void)write_sysfs_str("/sys/module/npu/parameters/mcast_fttr", "0\n");
	(void)write_sysfs_str("/sys/class/net/fttr0/device/fttr_onu_mask", "0x00000000\n");
	/* A daemon that did not stop cleanly may have left its fallback */
	if (access(FTTR_MC_GEM_MARKER, F_OK) == 0)
		(void)fttr_mc_gem_restore();

	s = socket(AF_INET, SOCK_DGRAM | O_CLOEXEC, 0);
	if (s >= 0) {
		struct ifreq ifr;
		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "mini-olt");
		if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP)) {
			ifr.ifr_flags &= (short)~IFF_UP;
			(void)ioctl(s, SIOCSIFFLAGS, &ifr);
		}
		close(s);
	}
	return 0;
}

static const char *onu_state_name(enum fttr_onu_state s)
{
	switch (s) {
	case ONU_STATE_O2_O3_SERIAL: return "O3_SERIAL";
	case ONU_STATE_O4_RANGING: return "O4_RANGING";
	case ONU_STATE_O5_OPERATION: return "O5_OPERATION";
	case ONU_STATE_OMCI_SYNCED: return "OMCI_SYNCED";
	case ONU_STATE_ROGUE_ISOLATED: return "ROGUE_ISOLATED";
	default: return "OFFLINE";
	}
}

/* "0x..." or decimal, the whole string; false leaves *out alone */
static bool parse_u32(const char *v, uint32_t *out)
{
	char *end = NULL;
	unsigned long n;

	if (!v || !v[0])
		return false;
	errno = 0;
	n = strtoul(v, &end, 0);
	if (errno || !end || *end || n > 0xffffffffUL || v[0] == '-')
		return false;
	*out = (uint32_t)n;
	return true;
}

/* Type 3 preamble override: 1..max bytes, anything else is the default */
static uint8_t parse_t3(const char *name, const char *v, uint32_t max)
{
	uint32_t n = 0;

	if (!v || !v[0])
		return 0;
	if (!parse_u32(v, &n) || n < 1U || n > max) {
		fprintf(stderr, "zte-fttrd: uci %s '%s' ignored (1..%u)\n", name, v, max);
		return 0;
	}
	return (uint8_t)n;
}

/* The first name in the device tree is the board itself */
static bool board_is(const char *name)
{
	FILE *f = fopen("/proc/device-tree/compatible", "r");
	char buf[64] = "";

	if (!f)
		return false;
	(void)!fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	return !strcmp(buf, name);
}

static void load_uci_config(struct fttr_ctx *ctx)
{
	struct uci_context *u = uci_alloc_context();
	struct uci_package *pkg = NULL;
	struct fttr_loid_opts lo = { 0 };
	const char *lerr;
	char pt[8];

	ctx->cfg.enabled = false;
	ctx->cfg.auto_auth = true;
	ctx->cfg.hairpin = true;
	ctx->cfg.hw_upstream = true;
	ctx->cfg.mcast_unicast = FTTR_MC_UC_AUTO;
	ctx->cfg.drift_mode = FTTR_DRIFT_AUTO;
	ctx->cfg.drift_limit = FTTR_DRIFT_LIMIT;
	ctx->cfg.drift_interval_ms = FTTR_DRIFT_INTERVAL_MS;
	ctx->cfg.urx_profile = FTTR_URX_AUTO;
	/* The G7615V2 reads the same chip ID, but the setup was never tried there */
	ctx->native_stock = board_is("zte,g7615av5");
	/* Stock tag 40970, '1': also 2.488G slaves (the G100P) */
	ctx->cfg.gpon_sym = fttr_dt_read_str("zte,miniolt-pontype", pt, sizeof(pt)) &&
			    pt[0] == '1';
	/* static DBA by default until live-verified; 0 = stock value (zte_fttr.config, rpcd and LuCI agree) */
	ctx->cfg.dba_mode = FTTR_DBA_STATIC;
	ctx->cfg.guaranteed_mbps = 0;
	ctx->cfg.max_mbps = 0;
	ctx->cfg.iptv_vlan = 0;
	ctx->cfg.omci_stock = false;
	ctx->cfg.debug = false;
	ctx->cfg.t3_preranged = 0;
	ctx->cfg.t3_ranged = 0;
	ctx->cfg.keepalive_by_burst = false;
	ctx->cfg.request_password = false;
	ctx->cfg.o5_burst_watchdog = true;
	/* Not in a config kept from an older release: on */
	ctx->cfg.onu_optical_fix = true;
	/* No 'mgmt' section (a config kept from an older release): off */
	ctx->cfg.mgmt_enabled = false;
	ctx->cfg.mgmt_vid = FTTR_MGMT_VID_DEF;

	if (!u)
		return;
	if (uci_load(u, "zte_fttr", &pkg) == UCI_OK && pkg) {
		struct uci_element *e;
		uci_foreach_element(&pkg->sections, e) {
			struct uci_section *s = uci_to_section(e);
			if (strcmp(s->type, "fttr") == 0) {
				const char *v;
				if ((v = uci_lookup_option_string(u, s, "enabled")))
					ctx->cfg.enabled = atoi(v) != 0;
				if ((v = uci_lookup_option_string(u, s, "auth_mode")))
					ctx->cfg.auto_auth = strcmp(v, "whitelist") != 0;
				if ((v = uci_lookup_option_string(u, s, "hairpin")))
					ctx->cfg.hairpin = atoi(v) != 0;
				if ((v = uci_lookup_option_string(u, s, "hw_upstream")))
					ctx->cfg.hw_upstream = atoi(v) != 0;
				if ((v = uci_lookup_option_string(u, s, "mcast_unicast")))
					ctx->cfg.mcast_unicast =
						!strcmp(v, "1") ? FTTR_MC_UC_ON :
						!strcmp(v, "0") ? FTTR_MC_UC_OFF :
								  FTTR_MC_UC_AUTO;
				/* Stock names; its Verify allows limit <= 16 and
				 * interval >= 100 ms. The step is limit / 2, so >= 2.
				 */
				if ((v = uci_lookup_option_string(u, s, "drift_control")))
					ctx->cfg.drift_mode = strcmp(v, "auto") == 0 ? FTTR_DRIFT_AUTO :
							      strcmp(v, "monitor") == 0 ? FTTR_DRIFT_MONITOR :
							      atoi(v) ? FTTR_DRIFT_ON : FTTR_DRIFT_OFF;
				if ((v = uci_lookup_option_string(u, s, "drift_control_limit"))) {
					int n = atoi(v);

					if (n >= 2 && n <= 16)
						ctx->cfg.drift_limit = (uint8_t)n;
				}
				/* Read at start only: they shape the receiver setup */
				if ((v = uci_lookup_option_string(u, s, "gpon_sym")))
					if (strcmp(v, "auto") != 0)
						ctx->cfg.gpon_sym = strcmp(v, "0") != 0;
				if ((v = uci_lookup_option_string(u, s, "urx_profile")))
					ctx->cfg.urx_profile = strcmp(v, "stock") == 0 ? FTTR_URX_STOCK :
							       strcmp(v, "legacy") == 0 ? FTTR_URX_LEGACY :
							       FTTR_URX_AUTO;
				/* Plain GPON ONUs (#323) */
				if ((v = uci_lookup_option_string(u, s, "debug")))
					ctx->cfg.debug = atoi(v) != 0;
				if ((v = uci_lookup_option_string(u, s, "t3_preranged")))
					ctx->cfg.t3_preranged = parse_t3("t3_preranged", v,
										FTTR_T3_PRERANGED_MAX);
				if ((v = uci_lookup_option_string(u, s, "t3_ranged")))
					ctx->cfg.t3_ranged = parse_t3("t3_ranged", v,
								     FTTR_T3_RANGED_MAX);
				if ((v = uci_lookup_option_string(u, s, "keepalive_by_burst")))
					ctx->cfg.keepalive_by_burst = atoi(v) != 0;
				if ((v = uci_lookup_option_string(u, s, "request_password")))
					ctx->cfg.request_password = atoi(v) != 0;
				if ((v = uci_lookup_option_string(u, s, "o5_burst_watchdog")))
					ctx->cfg.o5_burst_watchdog = atoi(v) != 0;
				if ((v = uci_lookup_option_string(u, s, "onu_optical_fix")))
					ctx->cfg.onu_optical_fix = atoi(v) != 0;
				if ((v = uci_lookup_option_string(u, s, "drift_control_interval"))) {
					int n = atoi(v);

					if (n >= 100 && n <= 10000)
						ctx->cfg.drift_interval_ms = (uint16_t)n;
				}
				if ((v = uci_lookup_option_string(u, s, "omci_model")))
					ctx->cfg.omci_stock = strcmp(v, "stock") == 0;
				if ((v = uci_lookup_option_string(u, s, "dba_mode")))
					ctx->cfg.dba_mode = strcmp(v, "hw") == 0 ? FTTR_DBA_HW :
							    strcmp(v, "auto") == 0 ? FTTR_DBA_AUTO :
							    FTTR_DBA_STATIC;
				if ((v = uci_lookup_option_string(u, s, "guaranteed_mbps")) &&
				    !parse_u32(v, &ctx->cfg.guaranteed_mbps))
					fprintf(stderr, "zte-fttrd: uci guaranteed_mbps '%s' ignored\n", v);
				if ((v = uci_lookup_option_string(u, s, "max_mbps")) &&
				    !parse_u32(v, &ctx->cfg.max_mbps))
					fprintf(stderr, "zte-fttrd: uci max_mbps '%s' ignored\n", v);
				if ((v = uci_lookup_option_string(u, s, "iptv_vlan")))
					ctx->cfg.iptv_vlan = (uint16_t)atoi(v);
				/* Only the global section counts; the strings live
				 * until the context is freed below.
				 */
				if (strcmp(s->e.name, "global") == 0) {
					lo.auth = uci_lookup_option_string(u, s, "loid_auth");
					lo.me = uci_lookup_option_string(u, s, "loid_me");
					lo.profile = uci_lookup_option_string(u, s, "loid_profile");
					lo.loid = uci_lookup_option_string(u, s, "loid");
					lo.password = uci_lookup_option_string(u, s, "loid_password");
					lo.dup_check = uci_lookup_option_string(u, s, "loid_dup_check");
					lo.retry_sec = uci_lookup_option_string(u, s, "loid_retry_sec");
				}
			} else if (strcmp(s->type, "mgmt") == 0 &&
				   strcmp(s->e.name, "mgmt") == 0) {
				const char *v;
				char *end = NULL;
				unsigned long n;

				if ((v = uci_lookup_option_string(u, s, "enabled")))
					ctx->cfg.mgmt_enabled = !strcmp(v, "1");
				/* Decimal, as zte-fttr-mgmt reads it. 59..62 are the
				 * internal DSA VIDs.
				 */
				if ((v = uci_lookup_option_string(u, s, "vid")) && v[0]) {
					errno = 0;
					n = strtoul(v, &end, 10);
					if (v[0] >= '0' && v[0] <= '9' && !errno && end && !*end &&
					    n >= 2UL && n <= 4094UL && (n < 59UL || n > 62UL))
						ctx->cfg.mgmt_vid = (uint16_t)n;
					else
						fprintf(stderr, "zte-fttrd: uci mgmt vid '%s' ignored (2..4094, not 59..62)\n", v);
				}
			} else if (strcmp(s->type, "onu") == 0) {
				const char *sn = uci_lookup_option_string(u, s, "sn");
				if (!sn || strlen(sn) < 8)
					continue;
				for (int i = 0; i < FTTR_MAX_ONUS; i++) {
					if ((ctx->onus[i].present && strcmp(ctx->onus[i].sn, sn) == 0) ||
					    !ctx->onus[i].present) {
						struct fttr_onu *o = &ctx->onus[i];
						if (!o->present) {
							o->present = true;
							o->onu_id = (uint8_t)i;
							o->omci_gem = (uint16_t)i;
							o->data_gem = (uint16_t)(0x0100U + i);
							o->alloc_id = (uint16_t)(0x0100U + i);
							snprintf(o->sn, sizeof(o->sn), "%s", sn);
							zx201_parse_gpon_sn(o->sn, o->raw_sn);
							snprintf(o->model, sizeof(o->model), "ZTE-FTTR-ONU");
						}
						const char *al = uci_lookup_option_string(u, s, "alias");
						if (al && al[0])
							snprintf(o->alias, sizeof(o->alias), "%s", al);
						const char *wl = uci_lookup_option_string(u, s, "whitelisted");
						o->whitelisted = !wl || atoi(wl) != 0;
						break;
					}
				}
			}
		}
	}
	/* The password is never logged */
	lerr = fttr_loid_parse_cfg(&ctx->cfg, &lo);
	if (lerr)
		fprintf(stderr, "zte-fttrd: LOID settings invalid (%s; loid_auth='%s' loid_me='%s' loid_profile='%s' loid='%s' loid_dup_check='%s' loid_retry_sec='%s'): new slaves keep the OMCC only\n",
			lerr, lo.auth ? lo.auth : "", lo.me ? lo.me : "",
			lo.profile ? lo.profile : "", lo.loid ? lo.loid : "",
			lo.dup_check ? lo.dup_check : "",
			lo.retry_sec ? lo.retry_sec : "");
	uci_free_context(u);
}

/* Upstream bandwidth allocation: configured, in effect, why not hw */
static void fttr_status_dba(struct blob_buf *b)
{
	void *t;

	blobmsg_add_string(b, "dba_mode", g_ctx.cfg.dba_mode == FTTR_DBA_STATIC ? "static" :
			   g_ctx.cfg.dba_mode == FTTR_DBA_HW ? "hw" : "auto");
	blobmsg_add_string(b, "dba_mode_active", !g_ctx.hw_ready ? "none" :
			   g_ctx.dba_hw ? "hw" : "static");
	blobmsg_add_string(b, "dba_fallback_reason",
			   g_ctx.dba_hw ? "" : zx201_dba_reason_name(g_ctx.dba_reason));
	t = blobmsg_open_table(b, "dba");
	/* 0 = stock: assured 200000 B/s, max 1230 Mb/s (2460 for a 2.488G slave) */
	blobmsg_add_u32(b, "guaranteed_mbps", g_ctx.cfg.guaranteed_mbps);
	blobmsg_add_u32(b, "max_mbps", g_ctx.cfg.max_mbps);
	blobmsg_add_u32(b, "fallbacks", g_ctx.dba_fallbacks);
	blobmsg_add_u32(b, "table_writes", g_ctx.dba_tbl_writes);
	blobmsg_add_u32(b, "table_timeouts", g_ctx.dba_tbl_timeouts);
	blobmsg_add_u32(b, "sn_windows", g_ctx.dba_sn_windows);
	blobmsg_add_u32(b, "sn_timeouts", g_ctx.dba_sn_timeouts);
	blobmsg_add_u8(b, "test_block", g_ctx.dba_test_block);
	/* hw starts again after a no_grants_provisional fallback; while one
	 * waits, the seconds until it may (0: due, waiting for the slaves to
	 * be offline or registered; the whole window while the laser is off)
	 */
	blobmsg_add_u32(b, "rearms", g_ctx.dba_rearms);
	blobmsg_add_u8(b, "provisional", g_ctx.dba_provisional);
	blobmsg_add_u32(b, "confirm_left",
			(uint32_t)zx201_dba_confirm_left(&g_ctx, fttr_mono_sec()));
	if (g_ctx.dba_hw) {
		/* Registrations in a row never heard, no other slave heard (watchdog) */
		blobmsg_add_u32(b, "fresh_strikes", g_ctx.dba_fresh_strikes);
		char hex[12];

		blobmsg_add_u32(b, "tcont_entries", g_ctx.dba_gap_num);
		snprintf(hex, sizeof(hex), "0x%03x", g_ctx.dba_gap_head);
		blobmsg_add_string(b, "gap_head", hex);
		snprintf(hex, sizeof(hex), "0x%03x", g_ctx.dba_new_head);
		blobmsg_add_string(b, "new_head", hex);
		blobmsg_add_u8(b, "assured_scaled", g_ctx.dba_table.ass_scaled);
		if (g_ctx.dba_regs_valid) {
			void *r = blobmsg_open_table(b, "regs");

			for (unsigned int i = 0; i < 13U; i++) {
				char key[32];

				snprintf(key, sizeof(key), "%s_0x%06x", zx201_dba_reg_name(i),
					 zx201_dba_reg_addr(i));
				snprintf(hex, sizeof(hex), "0x%08x", g_ctx.dba_regs[i]);
				blobmsg_add_string(b, key, hex);
			}
			blobmsg_close_table(b, r);
		}
	}
	blobmsg_close_table(b, t);
}

/* One slave's T-CONTs in the hw DBA table, and their raw counters */
static void fttr_status_onu_dba(struct blob_buf *b, const struct fttr_onu *o)
{
	const struct fttr_dba_table *tb = &g_ctx.dba_table;
	const uint32_t kbps = 16U * (o->rate == FTTR_RATE_SYM ? 2U : 1U);
	void *t = blobmsg_open_table(b, "dba");

	for (unsigned int k = 0; k < 2U; k++) {
		const struct fttr_dba_entry *e = NULL;
		const unsigned int slot = o->onu_id + k * FTTR_MAX_ONUS;
		void *c;

		for (unsigned int i = 0; i < tb->n; i++) {
			if (tb->e[i].slot == slot)
				e = &tb->e[i];
		}
		c = blobmsg_open_table(b, k ? "data" : "omcc");
		blobmsg_add_u32(b, "alloc_id", k ? o->alloc_id : o->onu_id);
		blobmsg_add_u8(b, "alloc_en", slot < FTTR_DBA_SLOTS && g_ctx.dba_en[slot]);
		if (e) {
			blobmsg_add_u32(b, "fix", e->fix);
			blobmsg_add_u32(b, "ass", e->ass);
			blobmsg_add_u32(b, "bmax", e->bmax);
			blobmsg_add_u32(b, "fix_kbps", e->fix * kbps);
			blobmsg_add_u32(b, "ass_kbps", e->ass * kbps);
			blobmsg_add_u32(b, "bmax_kbps", e->bmax * kbps);
			blobmsg_add_u32(b, "weight", e->weight);
			blobmsg_add_u32(b, "rate_mode", o->rate == FTTR_RATE_SYM ? 1U : 0U);
		}
		if (o->dba_ctr_valid) {
			blobmsg_add_u32(b, "payload_raw", o->dba_pl[k]);
			blobmsg_add_u32(b, "idle_raw", o->dba_idle[k]);
			blobmsg_add_u32(b, "dbru_raw", o->dba_dbru[k]);
		}
		if (o->dba_tbl_valid) {
			blobmsg_add_u32(b, "act", o->dba_act[k]);
			blobmsg_add_u32(b, "req", o->dba_req[k]);
		}
		blobmsg_close_table(b, c);
	}
	if (o->dba_ctr_valid) {
		blobmsg_add_u32(b, "dbru_valid_raw", o->dba_vld_dbru);
		blobmsg_add_u32(b, "dbru_error_raw", o->dba_err_dbru);
	}
	blobmsg_close_table(b, t);
}

static const struct blobmsg_policy onu_stats_policy[] = {
	{ .name = "onu_id", .type = BLOBMSG_TYPE_INT32 },
};

static int ubus_fttr_onu_stats(struct ubus_context *ctx, struct ubus_object *obj,
			       struct ubus_request_data *req, const char *method,
			       struct blob_attr *msg)
{
	struct blob_attr *tb[ARRAY_SIZE(onu_stats_policy)];
	struct zx201_onu_stats stats;
	static struct blob_buf b;
	uint32_t id;
	int ret;

	(void)obj;
	(void)method;
	if (!msg || blobmsg_parse(onu_stats_policy, ARRAY_SIZE(tb), tb,
				  blob_data(msg), blob_len(msg)) || !tb[0])
		return UBUS_STATUS_INVALID_ARGUMENT;

	id = blobmsg_get_u32(tb[0]);
	ret = zx201_olt_onu_stats(&g_ctx, id, &stats);
	switch (ret) {
	case 0:
		break;
	case -EINVAL:
		return UBUS_STATUS_INVALID_ARGUMENT;
	case -ENOENT:
		return UBUS_STATUS_NOT_FOUND;
	case -ENETDOWN:
		return UBUS_STATUS_NO_DATA;
	case -EOPNOTSUPP:
		return UBUS_STATUS_NOT_SUPPORTED;
	default:
		return UBUS_STATUS_SYSTEM_ERROR;
	}

	if (blob_buf_init(&b, 0))
		return UBUS_STATUS_NO_MEMORY;
	blobmsg_add_u32(&b, "onu_id", id);
	blobmsg_add_u64(&b, "up_ploam_valid", stats.up_ploam_valid);
	blobmsg_add_u64(&b, "up_ploam_errors", stats.up_ploam_errors);
	blobmsg_add_u64(&b, "up_ploam_fifo_full", stats.up_ploam_fifo_full);
	blobmsg_add_u64(&b, "up_fec_error_blocks", stats.up_fec_error_blocks);
	blobmsg_add_u64(&b, "up_fec_error_bits", stats.up_fec_error_bits);
	blobmsg_add_u64(&b, "up_fec_corrected_blocks", stats.up_fec_corrected_blocks);
	blobmsg_add_u64(&b, "up_fec_code_blocks", stats.up_fec_code_blocks);
	blobmsg_add_u64(&b, "up_burst_detected", stats.up_burst_detected);
	blobmsg_add_u64(&b, "up_burst_lost", stats.up_burst_lost);
	blobmsg_add_u64(&b, "up_bip_errors", stats.up_bip_errors);
	blobmsg_add_u32(&b, "up_gem_ocg", stats.up_gem_ocg);
	blobmsg_add_u32(&b, "up_gem_ogsl", stats.up_gem_ogsl);
	blobmsg_add_u64(&b, "up_gem_bytes", stats.up_gem_bytes);
	blobmsg_add_u64(&b, "down_gem_frames", stats.down_gem_frames);
	blobmsg_add_u64(&b, "down_payload_bytes", stats.down_payload_bytes);
	/* Raw words, not known to clear on read; source "poll": hardware DBA, as
	 * the last poll read them
	 */
	if (stats.tcont_valid) {
		void *t = blobmsg_open_table(&b, "tcont");

		blobmsg_add_string(&b, "source", stats.tcont_polled ? "poll" : "read");
		blobmsg_add_u32(&b, "omcc_payload_raw", stats.tcont_payload[0]);
		blobmsg_add_u32(&b, "omcc_idle_raw", stats.tcont_idle[0]);
		blobmsg_add_u32(&b, "data_payload_raw", stats.tcont_payload[1]);
		blobmsg_add_u32(&b, "data_idle_raw", stats.tcont_idle[1]);
		blobmsg_close_table(&b, t);
	}
	return ubus_send_reply(ctx, req, b.head);
}

static int ubus_fttr_status(struct ubus_context *ctx, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	static struct blob_buf b;
	uint32_t online_cnt = 0;
	int64_t mono_now = fttr_mono_sec();
	bool up_hw = fttr_up_hw_active();

	(void)obj;
	(void)method;
	(void)msg;
	blob_buf_init(&b, 0);

	blobmsg_add_u8(&b, "hw_ready", g_ctx.hw_ready);
	blobmsg_add_u8(&b, "hw_upstream", g_ctx.cfg.hw_upstream);
	blobmsg_add_u8(&b, "hw_upstream_active", up_hw);
	if (g_ctx.cfg.hw_upstream && !up_hw)
		blobmsg_add_string(&b, "hw_upstream_error",
				   g_ctx.up_hw_tripped ? "held" :
				   fttr_up_hw_error(g_ctx.hw_upstream_err));
	blobmsg_add_u8(&b, "hw_upstream_held",
		       g_ctx.cfg.hw_upstream && g_ctx.up_hw_tripped);
	/* Reboot guard: bad starts in a row, all of them, the last one */
	blobmsg_add_u32(&b, "hw_upstream_trips", g_ctx.up_hw_trips);
	blobmsg_add_u32(&b, "hw_upstream_trips_total", g_ctx.up_hw_trips_total);
	blobmsg_add_u64(&b, "hw_upstream_last_trip",
			(uint64_t)(g_ctx.up_hw_last_trip > 0 ? g_ctx.up_hw_last_trip : 0));
	if (g_ctx.cfg.hw_upstream && g_ctx.up_hw_tripped) {
		int64_t left = -1;

		if (g_ctx.up_hw_retry_at >= 0) {
			left = g_ctx.up_hw_retry_at - fttr_boot_sec();
			if (left < 0)
				left = 0;
		}
		/* -1: no automatic retry left, saving the configuration re-arms */
		blobmsg_add_u32(&b, "hw_upstream_retry_in", (uint32_t)(int32_t)left);
	}
	blobmsg_add_u32(&b, "bip_errors", g_ctx.bip_watch_total);
	blobmsg_add_u32(&b, "bip_last_delta", g_ctx.bip_watch_last_delta);
	blobmsg_add_u32(&b, "relocks", g_ctx.relocks);
	blobmsg_add_u32(&b, "garbled_relights", g_ctx.garbled_relight_total);
	blobmsg_add_string(&b, "drift_control",
			   g_ctx.hw_ready && !g_ctx.urx_ind_ok ? "unavailable" :
			   fttr_drift_mode(&g_ctx) == FTTR_DRIFT_ON ? "on" :
			   fttr_drift_mode(&g_ctx) == FTTR_DRIFT_MONITOR ? "monitor" : "off");
	blobmsg_add_string(&b, "urx_profile", !g_ctx.hw_ready ? "none" :
			   !g_ctx.urx_2x ? "native" :
			   g_ctx.urx_prof == FTTR_URX_STOCK ? "stock" : "legacy");
	/* Symmetric slaves (experimental): what runs, not what is configured */
	blobmsg_add_string(&b, "gpon_sym", g_ctx.sym ? "on" :
			   g_ctx.hw_ready && !g_ctx.urx_2x ? "unsupported" : "off");
	if (g_ctx.sym) {
		blobmsg_add_u32(&b, "sym_windows", g_ctx.sym_windows);
		blobmsg_add_u32(&b, "sym_sn", g_ctx.sym_sn);
		blobmsg_add_u32(&b, "sym_garbled", g_ctx.sym_garbled);
	}
	fttr_status_dba(&b);
	/* Plain GPON ONUs (#323): receiver setup in effect and URX counters */
	blobmsg_add_u8(&b, "debug", g_ctx.cfg.debug);
	if (g_ctx.hw_ready) {
		blobmsg_add_string(&b, "urx_rx_mode", g_ctx.urx_2x ? "2x" : "native");
		if (!g_ctx.urx_2x)
			blobmsg_add_string(&b, "urx_native_profile",
					   zx201_native_profile(&g_ctx));
		blobmsg_add_u32(&b, "t3_preranged", zx201_t3_preranged(&g_ctx));
		blobmsg_add_u32(&b, "t3_ranged", zx201_t3_ranged(&g_ctx));
	}
	blobmsg_add_u8(&b, "keepalive_by_burst", g_ctx.cfg.keepalive_by_burst);
	blobmsg_add_u8(&b, "request_password", g_ctx.cfg.request_password);
	blobmsg_add_u8(&b, "o5_burst_watchdog", g_ctx.cfg.o5_burst_watchdog);
	blobmsg_add_string(&b, "omci_model", g_ctx.cfg.omci_stock ? "stock" : "auto");
	{
		void *t = blobmsg_open_table(&b, "urx");
		const int64_t age = g_ctx.urx_ctr_have ?
				    fttr_mono_ms() - g_ctx.urx_ctr_read_ms : 0;
		/* Only read while the poll runs (laser on): with the laser off,
		 * or past the longest idle poll interval (10 s) times three,
		 * the last difference is history, not live
		 */
		const bool live = g_ctx.urx_ctr_valid && g_ctx.hw_ready &&
				  g_ctx.cfg.enabled && g_ctx.laser_on &&
				  age >= 0 && age <= 30000;

		/* Differences over the last poll; raw values beside them, in
		 * case a register turns out to clear on read after all
		 */
		blobmsg_add_u8(&b, "valid", live);
		blobmsg_add_u32(&b, "interval_ms", g_ctx.urx_ctr_ms);
		if (g_ctx.urx_ctr_have)
			blobmsg_add_u32(&b, "age_ms", age > 0 && age < UINT32_MAX ?
					(uint32_t)age : 0U);
		if (live) {
			for (unsigned int i = 0; i < ZX201_URX_CTR_FIELDS; i++)
				blobmsg_add_u32(&b, zx201_urx_ctr_name(i), g_ctx.urx_ctr_delta[i]);
		}
		if (g_ctx.urx_ctr_have) {
			void *r = blobmsg_open_table(&b, "raw");

			for (unsigned int i = 0; i < ZX201_URX_CTR_REGS; i++) {
				char key[12];

				snprintf(key, sizeof(key), "0x%06x", zx201_urx_ctr_reg(i));
				blobmsg_add_u32(&b, key, g_ctx.urx_ctr_raw[i]);
			}
			blobmsg_close_table(&b, r);
		}
		blobmsg_close_table(&b, t);
	}
	blobmsg_add_u8(&b, "laser_on", g_ctx.laser_on);
	blobmsg_add_string(&b, "laser_guard", zx201_laser_lease_name(&g_ctx));
	blobmsg_add_u32(&b, "laser_lease_ms",
			g_ctx.lease_state == FTTR_LEASE_ARMED ? FTTR_LASER_LEASE_MS : 0U);
	blobmsg_add_u32(&b, "laser_forced_off", g_ctx.lease_forced);
	if (g_ctx.lease_state == FTTR_LEASE_ERROR)
		blobmsg_add_string(&b, "laser_guard_error", strerror(-g_ctx.lease_err));
	blobmsg_add_u8(&b, "calibrated", g_ctx.bosa.calibrated);
	blobmsg_add_u32(&b, "cal_crc32", g_ctx.bosa.cal_crc32);
	blobmsg_add_string(&b, "bob_chip", ux3326_chip_name(g_ctx.bosa.chip));
	blobmsg_add_u8(&b, "bob_id_ok", g_ctx.bosa.chip == FTTR_BOB_UX3326S ?
		       g_ctx.bosa.id_ok : g_ctx.bosa.i2c_fd >= 0);
	blobmsg_add_u8(&b, "cal_loaded", g_ctx.bosa.cal_loaded && !g_ctx.bosa.cal_rejected);
	blobmsg_add_string(&b, "cal_file", ux3326_cal_file_name(&g_ctx.bosa));
	if (g_ctx.bosa.chip == FTTR_BOB_UX3326S) {
		blobmsg_add_u32(&b, "cal_verify_errors", g_ctx.bosa.verify_errors);
		blobmsg_add_double(&b, "olt_bosa_rx_dbm", g_ctx.bosa.rx_power_dbm);
	}
	blobmsg_add_double(&b, "olt_tx_dbm", g_ctx.bosa.tx_power_dbm);
	blobmsg_add_double(&b, "olt_bias_ma", g_ctx.bosa.bias_ma);
	blobmsg_add_double(&b, "olt_temp_c", g_ctx.bosa.temp_c);
	blobmsg_add_double(&b, "olt_vcc_v", g_ctx.bosa.vcc_v);
	/* Hardware multicast copies moved from GEM 0x0fff to 0x0ffd */
	blobmsg_add_u8(&b, "mc_gem_fallback", g_ctx.mcgem_fallback);
	/* Multicast goes to each listener's MAC (a G1615 or G2715 is in service) */
	blobmsg_add_u8(&b, "mcast_unicast", g_ctx.mcast_uc);
	/* LOID settings in effect (empty while invalid or legacy); never the password */
	{
		char l[FTTR_LOID_LEN + 1];

		fttr_printable_part(g_ctx.cfg.loid, FTTR_LOID_LEN, l);
		blobmsg_add_string(&b, "loid", l);
	}
	blobmsg_add_string(&b, "loid_auth", fttr_loid_mode_name(g_ctx.cfg.loid_mode));
	blobmsg_add_u8(&b, "loid_invalid", g_ctx.cfg.loid_invalid);
	blobmsg_add_u8(&b, "onu_optical_fix", g_ctx.cfg.onu_optical_fix);

	void *arr = blobmsg_open_array(&b, "onus");
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &g_ctx.onus[i];
		uint32_t up_s = 0;

		if (!o->present)
			continue;
		if (o->online) {
			online_cnt++;
			if (o->online_since_mono > 0 && mono_now >= o->online_since_mono)
				up_s = (uint32_t)(mono_now - o->online_since_mono);
		}
		void *e = blobmsg_open_table(&b, NULL);
		blobmsg_add_u32(&b, "onu_id", o->onu_id);
		blobmsg_add_string(&b, "sn", o->sn);
		blobmsg_add_string(&b, "alias", o->alias[0] ? o->alias : o->sn);
		blobmsg_add_string(&b, "model", o->model);
		blobmsg_add_u8(&b, "online", o->online);
		blobmsg_add_string(&b, "us_rate", o->rate == FTTR_RATE_SYM ? "2.488G" : "1.244G");
		blobmsg_add_u8(&b, "blocked", o->blocked);
		blobmsg_add_u8(&b, "whitelisted", o->whitelisted);
		blobmsg_add_string(&b, "state", onu_state_name(o->state));
		blobmsg_add_string(&b, "offline_reason", o->online ? "" :
				   o->offline_why == FTTR_OFFLINE_POWER ? "power_off" :
				   o->offline_why == FTTR_OFFLINE_SILENT ? "no_signal" : "");
		blobmsg_add_double(&b, "distance_m", o->distance_m);
		blobmsg_add_string(&b, "us_rate", o->rate == FTTR_RATE_SYM ? "2.488G" : "1.244G");
		blobmsg_add_u8(&b, "distance_calibrated", o->rate == FTTR_RATE_GPON);
		blobmsg_add_u32(&b, "eqd_bits", o->eqd_bits + o->eqd_adj);
		blobmsg_add_u32(&b, "eqd_adj", o->eqd_adj);
		blobmsg_add_u32(&b, "drift_net_bits", (uint32_t)o->drift_net);
		blobmsg_add_u32(&b, "drift_steps", o->drift_steps);
		blobmsg_add_u32(&b, "drift_no_dowi", o->drift_no_dowi);
		blobmsg_add_u32(&b, "drift_both", o->drift_both);
		blobmsg_add_u32(&b, "drift_avg_pos", o->drift_avg_pos);
		blobmsg_add_u32(&b, "drift_avg_neg", o->drift_avg_neg);
		blobmsg_add_u8(&b, "dowi", o->drift_dowi);
		blobmsg_add_double(&b, "olt_rx_dbm", o->olt_rx_dbm);
		blobmsg_add_double(&b, "onu_rx_dbm", o->onu_rx_dbm);
		blobmsg_add_double(&b, "onu_tx_dbm", o->onu_tx_dbm);
		/* Levels corrected from dBuW; the raw ones as the ONU sent them */
		blobmsg_add_u8(&b, "onu_optical_fixed", o->onu_optical_fixed);
		if (o->onu_optical_fixed) {
			blobmsg_add_double(&b, "onu_rx_raw_dbm", o->onu_rx_raw_dbm);
			blobmsg_add_double(&b, "onu_tx_raw_dbm", o->onu_tx_raw_dbm);
		}
		blobmsg_add_u32(&b, "data_gem", o->data_gem);
		blobmsg_add_u32(&b, "uptime_s", up_s);
		blobmsg_add_string(&b, "auth_state", fttr_auth_state_name(o->auth_state));
		blobmsg_add_u32(&b, "auth_status", o->auth_status);
		blobmsg_add_string(&b, "auth_me", fttr_loid_me_name(o->auth_me));
		blobmsg_add_string(&b, "loid", o->loid);	/* printable part only */
		blobmsg_add_u32(&b, "auth_attempts", o->auth_attempts);
		blobmsg_add_u32(&b, "auth_rejects", o->auth_rejects);
		blobmsg_add_u32(&b, "auth_retry_s",
				(o->online && o->auth_state == FTTR_AUTH_REJECTED &&
				 o->auth_retry_mono > mono_now) ?
				(uint32_t)(o->auth_retry_mono - mono_now) : 0U);
		blobmsg_add_u8(&b, "service_open", fttr_onu_service_open(&g_ctx, o));
		blobmsg_add_u32(&b, "omci_gem", o->omci_gem);
		/* ZWRT marker probe; the MAC is that of the slave's PON netdev */
		blobmsg_add_u8(&b, "zwrt", o->omci_zwrt_known && o->omci_zwrt_last);
		if (o->omci_zwrt_known && o->omci_zwrt_last) {
			static const uint8_t no_mac[6];
			const uint8_t *m = o->omci_zwrt_last_mac;

			blobmsg_add_u32(&b, "mgmt_caps", o->omci_zwrt_last_caps);
			if (memcmp(m, no_mac, sizeof(no_mac))) {
				char mac[18];

				snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
					 m[0], m[1], m[2], m[3], m[4], m[5]);
				blobmsg_add_string(&b, "mgmt_mac", mac);
			}
		}
		blobmsg_add_string(&b, "mgmt_state", omci_olt_mgmt_state_name(&g_ctx, o));
		/* What its last run sent, and the MIB data sync polled since */
		if (o->state == ONU_STATE_OMCI_SYNCED) {
			blobmsg_add_string(&b, "omci_model", o->omci_stock ? "stock" : "usual");
			blobmsg_add_u8(&b, "stock_slave", o->omci_stock_slave);
			if (o->sync_have)
				blobmsg_add_u32(&b, "mib_data_sync", o->sync_last);
		}
		blobmsg_add_string(&b, "mc_gem_0fff",
				   o->omci_mcgem == FTTR_MCGEM_OK ? "ok" :
				   o->omci_mcgem == FTTR_MCGEM_MISSING ? "missing" : "unknown");
		if (o->online && o->burst_valid) {
			blobmsg_add_u32(&b, "burst_detect_delta", o->burst_det_delta);
			blobmsg_add_u32(&b, "burst_lost_delta", o->burst_lost_delta);
			blobmsg_add_u32(&b, "burst_detect_o5", o->burst_det_o5);
			blobmsg_add_u32(&b, "burst_idle_s",
					mono_now > o->burst_seen_mono ?
					(uint32_t)(mono_now - o->burst_seen_mono) : 0U);
		}
		blobmsg_add_u32(&b, "burst_deacts", o->burst_deacts);
		if (g_ctx.dba_hw && o->online)
			fttr_status_onu_dba(&b, o);
		if (g_ctx.cfg.keepalive_by_burst && o->online)
			blobmsg_add_u8(&b, "kept_by_burst", o->burst_kept);
		if (g_ctx.cfg.request_password || o->pw_replies)
			blobmsg_add_u32(&b, "password_replies", o->pw_replies);
		if (o->pw_got) {
			/* Last Password PLOAMu (Request_Password reply) */
			char text[11], hex[21];

			fttr_printable_part(o->pw, 10U, text);
			fttr_hex(o->pw, 10U, hex);
			blobmsg_add_string(&b, "password", text);
			blobmsg_add_string(&b, "password_hex", hex);
		}
		void *uarr = blobmsg_open_array(&b, "unis");
		for (int p = 0; p < o->uni_count && p < FTTR_MAX_UNIS; p++) {
			void *ut = blobmsg_open_table(&b, NULL);
			blobmsg_add_u32(&b, "port", (uint32_t)(p + 1));
			blobmsg_add_u8(&b, "link", o->unis[p].link_up);
			blobmsg_add_u32(&b, "speed_mbps", o->unis[p].speed_mbps);
			blobmsg_add_u32(&b, "max_speed_mbps", o->unis[p].max_speed_mbps ? o->unis[p].max_speed_mbps : 1000U);
			blobmsg_add_u32(&b, "vlan_id", o->unis[p].vlan_id);
			blobmsg_close_table(&b, ut);
		}
		blobmsg_close_array(&b, uarr);
		blobmsg_close_table(&b, e);
	}
	blobmsg_close_array(&b, arr);
	blobmsg_add_u32(&b, "online_count", online_cnt);

	return ubus_send_reply(ctx, req, b.head);
}

enum {
	ACT_ONU_ID,
	ACT_CMD,
	ACT_VALUE,
	__ACT_MAX,
};

static const struct blobmsg_policy act_policy[__ACT_MAX] = {
	[ACT_ONU_ID] = { .name = "onu_id", .type = BLOBMSG_TYPE_INT32 },
	[ACT_CMD]    = { .name = "cmd",    .type = BLOBMSG_TYPE_STRING },
	[ACT_VALUE]  = { .name = "value",  .type = BLOBMSG_TYPE_INT32 },
};

static struct uloop_timeout g_relight_timer;

static void cancel_pending_relight(void)
{
	g_ctx.relight_pending = false;
	uloop_timeout_cancel(&g_relight_timer);
}

static void relight_timer_cb(struct uloop_timeout *t)
{
	(void)t;
	zx201_olt_relight_complete(&g_ctx);
	/* Discovery at the fast pace again, so the slave is back in seconds */
	g_ctx.idle_ticks = 0;
	fttr_sync_datapath_sysfs(&g_ctx, true);
	uloop_timeout_set(&g_poll_timer, 500);
}

void fttr_schedule_relight(struct fttr_ctx *ctx, int delay_ms)
{
	if (ctx != &g_ctx)
		return;
	g_relight_timer.cb = relight_timer_cb;
	uloop_timeout_set(&g_relight_timer, delay_ms > 0 ? delay_ms : (int)FTTR_RELOCK_MS);
}

/* Renews the kernel laser lease; restarts the laser if the kernel forced it off */
static void lease_timer_cb(struct uloop_timeout *t)
{
	zx201_laser_lease_feed(&g_ctx);
	if (g_ctx.lease_lost) {
		zx201_olt_laser_lease_lost(&g_ctx);
		g_ctx.idle_ticks = 0;
		fttr_sync_datapath_sysfs(&g_ctx, true);
	}
	uloop_timeout_set(t, FTTR_LASER_LEASE_FEED_MS);
}

static struct uloop_timeout g_lease_timer = { .cb = lease_timer_cb };

static int ubus_fttr_action(struct ubus_context *ctx, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	struct blob_attr *tb[__ACT_MAX];
	static struct blob_buf b;
	int rc = 0;

	(void)obj;
	(void)method;
	blobmsg_parse(act_policy, __ACT_MAX, tb, blob_data(msg), blob_len(msg));
	const char *cmd = tb[ACT_CMD] ? blobmsg_get_string(tb[ACT_CMD]) : "";
	int onu_id = tb[ACT_ONU_ID] ? (int)blobmsg_get_u32(tb[ACT_ONU_ID]) : -1;

	g_ctx.idle_ticks = 0;
	if (strcmp(cmd, "laser_on") == 0) {
		bool was_lit = g_ctx.laser_on;

		cancel_pending_relight();
		/* A UX3326S in an I2C fault cannot be lit now: light it when
		 * it comes back instead of dropping the request.
		 */
		if (g_ctx.bosa.i2c_fault)
			g_ctx.bosa.i2c_fault_lit = true;
		rc = zx201_olt_set_laser(&g_ctx, g_ctx.bosa.calibrated);
		/* Lit from dark: a fresh start, as in ubus_fttr_reload() */
		if (!was_lit && g_ctx.laser_on)
			zx201_olt_relock_reset(&g_ctx);
		uloop_timeout_set(&g_poll_timer, 500);
	} else if (strcmp(cmd, "laser_off") == 0) {
		cancel_pending_relight();
		/* Nor may a UX3326S coming back from an I2C fault light it */
		g_ctx.bosa.i2c_fault_lit = false;
		rc = zx201_olt_set_laser(&g_ctx, false);
	} else if (strcmp(cmd, "rescan") == 0) {
		g_ctx.garbled_relights = 0;
		g_ctx.garbled_streak = 0;
		(void)zx201_olt_poll_ploam_and_ranging(&g_ctx);
		uloop_timeout_set(&g_poll_timer, 1000);
	} else if (strcmp(cmd, "reboot_onu") == 0 && onu_id >= 0) {
		rc = zx201_olt_reboot_onu(&g_ctx, (uint8_t)onu_id);
	} else if (strcmp(cmd, "isolate_onu") == 0 && onu_id >= 0) {
		rc = zx201_olt_isolate_onu(&g_ctx, (uint8_t)onu_id, true);
	} else if (strcmp(cmd, "unisolate_onu") == 0 && onu_id >= 0) {
		rc = zx201_olt_isolate_onu(&g_ctx, (uint8_t)onu_id, false);
	} else if (strcmp(cmd, "reauth") == 0) {
		/* No onu_id (or -1): every slave */
		rc = g_ctx.hw_ready ? zx201_olt_reauth(&g_ctx, onu_id) : -ENODEV;
		if (!g_prov_timer.pending)
			uloop_timeout_set(&g_prov_timer, 250);
	} else if (strcmp(cmd, "dba_static") == 0) {
		/* hw DBA off until the next start, the slaves stay online */
		rc = zx201_dba_manual_static(&g_ctx);
	} else if (strcmp(cmd, "dba_test_block") == 0) {
		/* Bench test T7: grants held off until the watchdog falls back */
		rc = zx201_dba_test_block(&g_ctx);
	} else if (strcmp(cmd, "eqd_nudge") == 0 && onu_id >= 0 && tb[ACT_VALUE]) {
		/* Test only: shift one burst by +-32 bits at most */
		rc = g_ctx.hw_ready ?
		     zx201_olt_eqd_nudge(&g_ctx, onu_id, (int)(int32_t)blobmsg_get_u32(tb[ACT_VALUE])) :
		     -ENODEV;
	} else {
		rc = -EINVAL;
	}

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", rc == 0);
	blobmsg_add_u32(&b, "code", (uint32_t)(rc < 0 ? -rc : 0));
	return ubus_send_reply(ctx, req, b.head);
}

static int ubus_fttr_reload(struct ubus_context *ctx, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	static struct blob_buf b;
	struct fttr_cfg old = g_ctx.cfg;
	bool restart;
	bool mgmt_changed, model_changed;

	(void)obj;
	(void)method;
	(void)msg;
	load_uci_config(&g_ctx);
	/* Read at start only: keep the values this process started with */
	restart = g_ctx.cfg.enabled && (g_ctx.cfg.urx_profile != old.urx_profile ||
					g_ctx.cfg.gpon_sym != old.gpon_sym ||
					g_ctx.cfg.dba_mode != old.dba_mode);
	g_ctx.cfg.urx_profile = old.urx_profile;
	g_ctx.cfg.gpon_sym = old.gpon_sym;
	g_ctx.cfg.dba_mode = old.dba_mode;
	/* Saved settings: hw DBA may try again at the next start */
	zx201_dba_guard_reset();
	cancel_pending_relight();
	/* Slaves admitted under other LOID rules register again */
	if (!fttr_loid_policy_equal(&old, &g_ctx.cfg) && g_ctx.hw_ready && g_ctx.cfg.enabled)
		zx201_olt_auth_policy_changed(&g_ctx);
	mgmt_changed = old.mgmt_enabled != g_ctx.cfg.mgmt_enabled ||
		       old.mgmt_vid != g_ctx.cfg.mgmt_vid;
	model_changed = old.omci_stock != g_ctx.cfg.omci_stock;
	fttr_secure_zero(&old, sizeof(old));
	fttr_up_hw_guard_reset(&g_ctx);
	g_ctx.idle_ticks = 0;
	if (!g_ctx.cfg.enabled) {
		for (int i = 0; i < FTTR_MAX_ONUS; i++)
			g_ctx.onus[i].online = false;
	}
	/* onu_optical_fix shows at once, not at the next ANI-G reply */
	for (int i = 0; i < FTTR_MAX_ONUS; i++)
		omci_olt_optical_apply(&g_ctx, &g_ctx.onus[i]);
	fttr_sync_datapath_sysfs(&g_ctx, true);
	/* guaranteed_mbps / max_mbps into the T-CONT table */
	zx201_dba_cfg_changed(&g_ctx);
	/* Provisioned slaves get the new management VLAN MEs (MIB reset) */
	if (mgmt_changed && g_ctx.hw_ready && g_ctx.cfg.enabled)
		omci_olt_mgmt_changed(&g_ctx);
	if (model_changed && g_ctx.hw_ready && g_ctx.cfg.enabled)
		omci_olt_model_changed(&g_ctx);
	/* The new config decides what a UX3326S back from an I2C fault does */
	if (g_ctx.bosa.i2c_fault)
		g_ctx.bosa.i2c_fault_lit = g_ctx.cfg.enabled;
	if (g_ctx.hw_ready) {
		bool was_lit = g_ctx.laser_on;

		(void)zx201_olt_set_laser(&g_ctx, g_ctx.cfg.enabled && g_ctx.bosa.calibrated);
		/* Lit again from dark (or a pending relight cancelled above): a
		 * fresh start, the relock backoff of the old link does not apply.
		 */
		if (!was_lit && g_ctx.laser_on)
			zx201_olt_relock_reset(&g_ctx);
	}
	uloop_timeout_set(&g_poll_timer, 500);
	/* The rest is in effect; the init script restarts on this answer */
	if (restart) {
		fprintf(stderr, "zte-fttrd: receiver setup or DBA mode changed, a restart is needed\n");
		return UBUS_STATUS_NOT_SUPPORTED;
	}

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", true);
	return ubus_send_reply(ctx, req, b.head);
}

/* The one ubus request that waits for a slave's OMCI answers, see ctx->diag */
static struct ubus_request_data g_diag_req;
static bool g_diag_pm;

/* Every argument is known and of the right type: blobmsg_parse() skips others */
static bool fttr_args_ok(struct blob_attr *msg, struct blob_attr *const *tb, unsigned int n)
{
	struct blob_attr *cur;
	size_t rem;

	blob_for_each_attr(cur, msg, rem) {
		unsigned int i = 0;

		while (i < n && tb[i] != cur)
			i++;
		if (i == n)
			return false;
	}
	return true;
}

static void fttr_diag_add_step(struct blob_buf *b, const struct fttr_diag_step *s)
{
	char hex[65];

	blobmsg_add_u32(b, "me", s->me);
	blobmsg_add_u32(b, "inst", s->inst);
	if (!s->answered)
		return;
	blobmsg_add_u32(b, "result", s->c[0]);
	blobmsg_add_u32(b, "mask", (uint32_t)s->c[1] << 8 | s->c[2]);
	/* The whole message contents: result, mask, attributes */
	fttr_hex(s->c, 32U, hex);
	blobmsg_add_string(b, "raw", hex);
}

static void fttr_diag_add_pm(struct blob_buf *b, const struct fttr_diag *d, uint8_t have)
{
	static const char *const name[2][4] = {
		{ "up_frames", "down_frames", "down_bytes", "up_bytes" },
		{ "drops", "bytes", "packets", "broadcast_packets" },
	};
	const struct fttr_onu *o = &g_ctx.onus[d->onu_id];

	blobmsg_add_string(b, "state", have ? "created" : o->pm_gone ?
			   "gone, provisioned again since" : "none");
	for (unsigned int lan = 0; lan < 2U; lan++) {
		const uint16_t me = lan ? 296U : 341U;
		void *t = NULL;

		for (unsigned int i = 0; i < d->n; i++) {
			const struct fttr_diag_step *s = &d->step[i];
			const uint8_t act = s->type & 0x1fU;
			unsigned int got;
			uint64_t v[4];

			if (s->me != me)
				continue;
			if (!t)
				t = blobmsg_open_table(b, lan ? "lan1" : "data_gem");
			if (act != 0x1cU) {
				if (s->answered)
					blobmsg_add_u32(b, act == 4U ? "create_result" : "delete_result",
							s->c[0]);
				continue;
			}
			fttr_diag_add_step(b, s);
			got = s->answered ? omci_olt_pm_decode(me, s->c, v) : 0U;
			for (unsigned int k = 0; k < 4U; k++)
				if (got & 1U << k)
					blobmsg_add_u64(b, name[lan][k], v[k]);
		}
		if (t)
			blobmsg_close_table(b, t);
	}
}

static void fttr_diag_reply(struct ubus_context *ctx, struct ubus_request_data *req, int rc)
{
	const struct fttr_diag *d = &g_ctx.diag;
	static struct blob_buf b;

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", rc == 0);
	if (rc) {
		blobmsg_add_u32(&b, "code", (uint32_t)-rc);
		blobmsg_add_string(&b, "error",
				   rc == -EBUSY ? "busy: the slave is being provisioned or another request is running" :
				   rc == -EAGAIN ? "the slave went offline or is provisioned again" :
				   rc == -ETIMEDOUT ? "no answer" : strerror(-rc));
	}
	/* Refused at once: ctx->diag belongs to another request */
	if (rc != -EBUSY) {
		blobmsg_add_u32(&b, "onu_id", d->onu_id);
		if (g_diag_pm)
			fttr_diag_add_pm(&b, d, g_ctx.onus[d->onu_id].pm_have);
		else
			fttr_diag_add_step(&b, &d->step[0]);
	}
	ubus_send_reply(ctx, req, b.head);
}

void fttr_omci_diag_done(struct fttr_ctx *ctx, int rc)
{
	(void)ctx;
	if (!g_ubus)
		return;
	fttr_diag_reply(g_ubus, &g_diag_req, rc);
	ubus_complete_deferred_request(g_ubus, &g_diag_req, UBUS_STATUS_OK);
}

/* rc of omci_olt_diag_*(): 0 answers later, 1 has nothing to ask */
static int fttr_diag_started(struct ubus_context *ctx, struct ubus_request_data *req,
			     bool pm, int rc)
{
	switch (rc) {
	case 0:
		g_diag_pm = pm;
		ubus_defer_request(ctx, req, &g_diag_req);
		if (!g_prov_timer.pending)
			uloop_timeout_set(&g_prov_timer, 250);
		return UBUS_STATUS_OK;
	case 1:
		g_diag_pm = pm;
		fttr_diag_reply(ctx, req, 0);
		return UBUS_STATUS_OK;
	case -EBUSY:
		fttr_diag_reply(ctx, req, rc);
		return UBUS_STATUS_OK;
	case -EINVAL:
		return UBUS_STATUS_INVALID_ARGUMENT;
	case -ENOENT:
		return UBUS_STATUS_NOT_FOUND;
	default:
		return UBUS_STATUS_SYSTEM_ERROR;
	}
}

enum {
	GET_ONU_ID,
	GET_ME,
	GET_INST,
	GET_MASK,
	GET_ACTION,
	__GET_MAX,
};

static const struct blobmsg_policy omci_get_policy[__GET_MAX] = {
	[GET_ONU_ID] = { .name = "onu_id", .type = BLOBMSG_TYPE_INT32 },
	[GET_ME]     = { .name = "me",     .type = BLOBMSG_TYPE_INT32 },
	[GET_INST]   = { .name = "inst",   .type = BLOBMSG_TYPE_INT32 },
	[GET_MASK]   = { .name = "mask",   .type = BLOBMSG_TYPE_INT32 },
	[GET_ACTION] = { .name = "action", .type = BLOBMSG_TYPE_INT32 },
};

/* One Get (action 73, the default) or Get current data (92) to a slave */
static int ubus_fttr_omci_get(struct ubus_context *ctx, struct ubus_object *obj,
			      struct ubus_request_data *req, const char *method,
			      struct blob_attr *msg)
{
	struct blob_attr *tb[__GET_MAX];

	(void)obj;
	(void)method;
	if (!msg || blobmsg_parse(omci_get_policy, __GET_MAX, tb, blob_data(msg), blob_len(msg)) ||
	    !fttr_args_ok(msg, tb, __GET_MAX) || !tb[GET_ONU_ID] || !tb[GET_ME] ||
	    !tb[GET_INST] || !tb[GET_MASK])
		return UBUS_STATUS_INVALID_ARGUMENT;
	return fttr_diag_started(ctx, req, false,
		omci_olt_diag_get(&g_ctx, blobmsg_get_u32(tb[GET_ONU_ID]),
				  tb[GET_ACTION] ? blobmsg_get_u32(tb[GET_ACTION]) : 0x49U,
				  blobmsg_get_u32(tb[GET_ME]), blobmsg_get_u32(tb[GET_INST]),
				  blobmsg_get_u32(tb[GET_MASK])));
}

enum {
	PM_ONU_ID,
	PM_ENABLE,
	__PM_MAX,
};

static const struct blobmsg_policy omci_pm_policy[__PM_MAX] = {
	[PM_ONU_ID] = { .name = "onu_id", .type = BLOBMSG_TYPE_INT32 },
	[PM_ENABLE] = { .name = "enable", .type = BLOBMSG_TYPE_BOOL },
};

/* The slave's own counters; without "enable" they are only read */
static int ubus_fttr_omci_pm(struct ubus_context *ctx, struct ubus_object *obj,
			     struct ubus_request_data *req, const char *method,
			     struct blob_attr *msg)
{
	struct blob_attr *tb[__PM_MAX];

	(void)obj;
	(void)method;
	if (!msg || blobmsg_parse(omci_pm_policy, __PM_MAX, tb, blob_data(msg), blob_len(msg)) ||
	    !fttr_args_ok(msg, tb, __PM_MAX) || !tb[PM_ONU_ID])
		return UBUS_STATUS_INVALID_ARGUMENT;
	return fttr_diag_started(ctx, req, true,
		omci_olt_diag_pm(&g_ctx, blobmsg_get_u32(tb[PM_ONU_ID]),
				 tb[PM_ENABLE] ? blobmsg_get_bool(tb[PM_ENABLE]) : -1));
}

static const struct ubus_method fttr_methods[] = {
	UBUS_METHOD_NOARG("status", ubus_fttr_status),
	UBUS_METHOD("onu_stats", ubus_fttr_onu_stats, onu_stats_policy),
	UBUS_METHOD("omci_get", ubus_fttr_omci_get, omci_get_policy),
	UBUS_METHOD("omci_pm", ubus_fttr_omci_pm, omci_pm_policy),
	UBUS_METHOD("action", ubus_fttr_action, act_policy),
	UBUS_METHOD_NOARG("reload", ubus_fttr_reload),
};

static struct ubus_object_type fttr_obj_type =
	UBUS_OBJECT_TYPE("zte.fttr", fttr_methods);

static struct ubus_object fttr_obj = {
	.name = "zte.fttr",
	.type = &fttr_obj_type,
	.methods = fttr_methods,
	.n_methods = ARRAY_SIZE(fttr_methods),
};

static void omci_fd_cb(struct uloop_fd *u, unsigned int events)
{
	(void)u;
	if (events & ULOOP_READ)
		omci_olt_handle_rx(&g_ctx);
}


/* Stock restarts its one-shot drift timer at the end of every pass */
static void drift_timer_cb(struct uloop_timeout *t)
{
	bool run = g_ctx.cfg.enabled && g_ctx.laser_on &&
		   fttr_drift_mode(&g_ctx) != FTTR_DRIFT_OFF;
	bool any_online = false;

	if (run) {
		for (int i = 0; i < FTTR_MAX_ONUS; i++) {
			if (g_ctx.onus[i].present && g_ctx.onus[i].online) {
				any_online = true;
				break;
			}
		}
		if (any_online)
			zx201_olt_drift_tick(&g_ctx);
	}
	uloop_timeout_set(t, (run && any_online) ? (int)g_ctx.cfg.drift_interval_ms : 1000);
}

static struct uloop_timeout g_drift_timer = { .cb = drift_timer_cb };

static void los_timer_cb(struct uloop_timeout *t)
{
	if (g_ctx.cfg.enabled)
		zx201_olt_los_tick(&g_ctx);
	uloop_timeout_set(t, FTTR_LOS_SCAN_MS);
}

static struct uloop_timeout g_los_timer = { .cb = los_timer_cb };

static void poll_timer_cb(struct uloop_timeout *t)
{
	int next_ms = 2000;

	if (g_ctx.relight_pending) {
		uloop_timeout_set(t, 500);
		return;
	}
	if (!g_ctx.cfg.enabled || !g_ctx.laser_on) {
		ux3326_poll_ddm_and_lut(&g_ctx);
		zx201_led_update(&g_ctx);
		uloop_timeout_set(t, 10000);
		return;
	}

	ux3326_poll_ddm_and_lut(&g_ctx);
	if (zx201_olt_poll_ploam_and_ranging(&g_ctx)) {
		g_ctx.idle_ticks = 0;
		bool ranging_pending = false;
		for (int i = 0; i < FTTR_MAX_ONUS; i++) {
			if (g_ctx.onus[i].present &&
			    g_ctx.onus[i].state == ONU_STATE_O4_RANGING) {
				ranging_pending = true;
				break;
			}
		}
		next_ms = ranging_pending ? 150 : 2000;
	} else {
		/* Issue #136 lesson: smooth Quiet Window backoff with 0 slave ONUs */
		if (g_ctx.idle_ticks < 32U)
			g_ctx.idle_ticks++;
		next_ms = (g_ctx.idle_ticks < 5U) ? 2000 :
			  (g_ctx.idle_ticks < 15U) ? 5000 : 10000;
	}
	zx201_led_update(&g_ctx);
	fttr_sync_datapath_sysfs(&g_ctx, false);
	if (!g_prov_timer.pending)
		uloop_timeout_set(&g_prov_timer, 250);
	uloop_timeout_set(t, next_ms);
}

/*
 * First check of a downstream BOSA with the laser held off (TX_DIS): reset,
 * identify, load the calibration and read DDM the way the daemon would, then
 * put the BOSA back into reset. Refuses while the daemon runs.
 */
static int fttr_bob_check(void)
{
	struct ubus_context *u = ubus_connect(NULL);
	struct ux3326_ctx *b = &g_ctx.bosa;
	uint32_t txdis = 0, oid = 0;
	bool ok;
	int rc;

	if (u) {
		bool running = ubus_lookup_id(u, "zte.fttr", &oid) == 0;

		ubus_free(u);
		if (running) {
			fprintf(stderr, "zte-fttrd is running; stop it first (/etc/init.d/zte-fttrd stop)\n");
			return 1;
		}
	}
	memset(&g_ctx, 0, sizeof(g_ctx));
	g_ctx.omci_sock = -1;
	g_ctx.bosa.i2c_fd = -1;
	g_ctx.bosa.last_lut_idx = -1;
	g_ctx.periph_fd = open("/dev/peripheral", O_RDWR | O_CLOEXEC);
	if (g_ctx.periph_fd < 0) {
		fprintf(stderr, "zte-fttrd: open /dev/peripheral failed: %s\n", strerror(errno));
		return 1;
	}
	if (zx201_reg_read(&g_ctx, ZX201_REG_TX_DIS, &txdis) != 0 || !(txdis & 1U)) {
		fprintf(stderr, "zte-fttrd: laser not off (0x004400=0x%08x); stop zte-fttrd first\n",
			txdis);
		close(g_ctx.periph_fd);
		return 1;
	}
	(void)zx201_olt_set_laser(&g_ctx, false);

	rc = ux3326_init(&g_ctx);
	ux3326_poll_ddm_and_lut(&g_ctx);
	ok = rc == 0 && b->calibrated &&
	     (b->chip != FTTR_BOB_UX3326S ||
	      (b->id_ok && !b->cal_rejected && b->verify_errors == 0));

	printf("=== Downstream BOSA check (laser held off) ===\n");
	printf("  chip        = %s (DT zte,fttr-bob)\n", ux3326_chip_name(b->chip));
	printf("  i2c_bus     = %d\n", b->i2c_bus);
	if (b->chip == FTTR_BOB_UX3326S)
		printf("  chip_id     = %s\n", b->id_ok ? "UX3326S" : "no answer or mismatch");
	printf("  cal_file    = %s (%s)\n", ux3326_cal_file_name(b),
	       b->cal_loaded ? b->cal_src : "not found");
	if (b->cal_loaded)
		printf("  cal_crc32   = 0x%08x\n", b->cal_crc32);
	if (b->chip == FTTR_BOB_UX3326S && b->cal_loaded && b->cal_rejected)
		printf("  cal_problem = %s\n", ux3326s_cal_problem(b));
	printf("  calibrated  = %s (rc=%d)\n", b->calibrated ? "yes" : "no", rc);
	if (b->chip == FTTR_BOB_UX3326S)
		printf("  verify      = %u bytes read back different (page 0x80 / lower page)\n",
		       b->verify_errors);
	printf("  ddm         = temp=%.2f C vcc=%.3f V bias=%.2f mA tx=%.2f dBm\n",
	       b->temp_c, b->vcc_v, b->bias_ma, b->tx_power_dbm);
	txdis = 0;
	(void)zx201_reg_read(&g_ctx, ZX201_REG_TX_DIS, &txdis);
	printf("  tx_dis      = %u (1 = laser off)\n", txdis & 1U);
	printf("  result      = %s\n", ok ? "ready, the laser may be enabled" :
	       (rc == 0 && b->calibrated) ?
	       "loaded, but some bytes read back different: check the log before enabling" :
	       "NOT ready, keep the laser off");

	ux3326_close(&g_ctx);
	(void)zx201_olt_set_laser(&g_ctx, false);
	(void)zx201_reg_write(&g_ctx, ZX201_REG_GPIO_OUT, 0U);
	close(g_ctx.periph_fd);
	return ok ? 0 : 1;
}

static void fttr_usage(FILE *f)
{
	fprintf(f, "Usage: zte-fttrd [--stop-hw | --bob-check | --diag | --reg <addr> [<value>] | --help]\n"
		   "Without arguments: run the daemon (started by /etc/init.d/zte-fttrd)\n");
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "--help") == 0) {
		fttr_usage(stdout);
		return 0;
	}
	if (argc > 1 && strcmp(argv[1], "--stop-hw") == 0)
		return fttr_stop_hw_only();
	if (argc > 1 && strcmp(argv[1], "--bob-check") == 0)
		return fttr_bob_check();
	if (argc > 1 && strcmp(argv[1], "--diag") == 0) {
		int r1 = zx201_olt_diag();
		int r2 = ux3326_diag();
		return (r1 == 0 && r2 == 0) ? 0 : 1;
	}
	if (argc >= 3 && strcmp(argv[1], "--reg") == 0) {
		struct fttr_ctx tmp;
		memset(&tmp, 0, sizeof(tmp));
		tmp.periph_fd = open("/dev/peripheral", O_RDWR | O_CLOEXEC);
		if (tmp.periph_fd < 0) {
			fprintf(stderr, "zte-fttrd: open /dev/peripheral failed: %s\n",
				strerror(errno));
			return 1;
		}
		uint32_t addr = (uint32_t)strtoul(argv[2], NULL, 0);
		if (argc >= 4) {
			uint32_t wv = (uint32_t)strtoul(argv[3], NULL, 0);
			int wrc = zx201_reg_write(&tmp, addr, wv);
			printf("W 0x%06x = 0x%08x (rc=%d)\n", addr, wv, wrc);
		}
		uint32_t rv = 0;
		int rrc = zx201_reg_read(&tmp, addr, &rv);
		printf("R 0x%06x = 0x%08x (rc=%d)\n", addr, rv, rrc);
		close(tmp.periph_fd);
		return rrc == 0 ? 0 : 1;
	}
	/* Never fall through: a second daemon would fight the running one for
	 * the mini-OLT.
	 */
	if (argc > 1) {
		fttr_usage(stderr);
		return 2;
	}

	memset(&g_ctx, 0, sizeof(g_ctx));
	g_ctx.periph_fd = -1;
	g_ctx.omci_sock = -1;
	g_ctx.bosa.i2c_fd = -1;
	g_ctx.bosa.last_lut_idx = -1;

	/* uloop_init() installs async-signal-safe SIGINT/SIGTERM handlers that
	 * exit uloop_run() cleanly so laser shutoff executes in process context.
	 */
	uloop_init();
	load_uci_config(&g_ctx);
	/* Trip history for ubus status, whatever hw_upstream is set to */
	up_hw_load_history(&g_ctx);
	/* Left by an earlier run of the daemon: undone by the sync below */
	g_ctx.mcgem_fallback = access(FTTR_MC_GEM_MARKER, F_OK) == 0;
	fttr_sync_datapath_sysfs(&g_ctx, true);

	int omci_rc = omci_olt_open(&g_ctx);
	if (omci_rc < 0)
		fprintf(stderr, "zte-fttrd: omci_olt_open(mini-olt) failed (%d); OMCI disabled\n",
			omci_rc);
	int olt_rc = zx201_olt_hw_init(&g_ctx);
	int bosa_rc = ux3326_init(&g_ctx);
	if (olt_rc == 0 && bosa_rc == 0 && g_ctx.cfg.enabled && g_ctx.bosa.calibrated) {
		(void)zx201_olt_set_laser(&g_ctx, true);
		usleep(5000);
		ux3326_poll_ddm_and_lut(&g_ctx);
	}

	if (g_ctx.omci_sock >= 0) {
		g_omci_ufd.fd = g_ctx.omci_sock;
		g_omci_ufd.cb = omci_fd_cb;
		uloop_fd_add(&g_omci_ufd, ULOOP_READ);
	}

	g_ubus = ubus_connect(NULL);
	if (g_ubus) {
		ubus_add_uloop(g_ubus);
		(void)ubus_add_object(g_ubus, &fttr_obj);
	}

	g_poll_timer.cb = poll_timer_cb;
	uloop_timeout_set(&g_poll_timer, 1000);
	uloop_timeout_set(&g_lease_timer, FTTR_LASER_LEASE_FEED_MS);
	uloop_timeout_set(&g_drift_timer, 1000);
	uloop_timeout_set(&g_los_timer, FTTR_LOS_SCAN_MS);
	uloop_run();

	/* A clean stop is not a bad start: first of all, before anything can
	 * hold this up until the process is killed.
	 */
	fttr_up_hw_write(false);
	write_sysfs_str("/sys/module/npu/parameters/mcast_fttr", "0\n");
	if (g_ctx.up_hw_armed)
		unlink(FTTR_UP_HW_MARKER);

	cancel_pending_relight();
	uloop_timeout_cancel(&g_lease_timer);
	/* Guaranteed laser safety shutdown (paired with kernel .release fallback) */
	(void)zx201_olt_set_laser(&g_ctx, false);
	(void)zx201_reg_write(&g_ctx, ZX201_REG_GPIO_OUT, 0U);
	(void)fttr_up_hw_write(false);
	(void)write_sysfs_str("/sys/module/npu/parameters/mcast_fttr", "0\n");
	(void)write_sysfs_str("/sys/class/net/fttr0/device/fttr_onu_mask", "0x00000000\n");
	/* No slave is served any more (laser off first); what cannot be undone
	 * now is undone at the next start or by --stop-hw
	 */
	fttr_sync_mc_gem(&g_ctx, false);
	g_ctx.cfg.mcast_unicast = FTTR_MC_UC_AUTO;
	fttr_sync_mcast_uc(&g_ctx, false);
	if (g_ubus)
		ubus_free(g_ubus);
	omci_olt_close(&g_ctx);
	ux3326_close(&g_ctx);
	if (g_ctx.periph_fd >= 0)
		close(g_ctx.periph_fd);
	uloop_done();
	return 0;
}
