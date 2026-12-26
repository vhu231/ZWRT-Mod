'use strict';
/*
 * Host harness for the slave web address in luci.zte_fttr.
 * Run by tests/test_fttr_web.sh (stub with fixture paths, fake bus_call and
 * the helpers exported in global.__t).
 *
 *   ucode tests/test_fttr_web.uc <stub luci.zte_fttr> <fixture dir> <writable config dir>
 */
import { cursor } from 'uci';
import { readfile } from 'fs';

const dir = ARGV[1];
const fttr = json(readfile(`${dir}/fttr_status.json`));
global.__confdir = `${dir}/config`;
global.__fake_bus = function(obj, method) {
	return (obj == 'zte.fttr' && method == 'status') ? fttr : null;
};
global.system = function() { return 0; };

loadfile(ARGV[0])();
const t = global.__t;
let fails = 0;
function check(name, got, want) {
	if (got == want)
		print(`ok   ${name}\n`);
	else {
		print(`FAIL ${name}: got ${got} want ${want}\n`);
		fails++;
	}
}

check('la_add', t.mac_la_add('00:00:5e:00:53:10', 8), '02:00:5e:00:53:18');
check('la_add carry', t.mac_la_add('00:00:5e:ff:ff:fc', 8), '02:00:5e:00:00:04');

const uci = cursor(global.__confdir);
uci.load('zte_fttr');
let mgmt = t.mgmt_config(uci);
let so = t.slaves_of(uci, mgmt, fttr.onus);
const s = {};
for (let x in so.slaves)
	s[x.sn] = x;

check('arp-only lan', s.TSTA00000001?.lan_address, '192.0.2.47');
check('arp-only web', s.TSTA00000001?.web?.ip, '192.0.2.47');
check('arp-only path', s.TSTA00000001?.web?.path, '/cgi-bin/luci/');
check('arp-only mgmt kept', s.TSTA00000001?.mgmt_state, 'provisioned');
check('duid lan', s.TSTA00000002?.lan_address, '192.0.2.66');
check('duid source', s.TSTA00000002?.web?.source, 'lan-duid');
check('duid mgmt address', s.TSTA00000002?.address, '198.51.100.20');
check('mgmt web', s.TSTA00000003?.web?.ip, '198.51.100.30');
check('mgmt source', s.TSTA00000003?.web?.source, 'mgmt');
check('stock web', s.TSTB00000004?.web?.ip, '192.0.2.34');
check('stock path', s.TSTB00000004?.web?.path, '/');
check('hostile web', s.TSTA00000005?.web?.ip, '');
check('no-fdb web', s.TSTA00000006?.web?.ip, '192.0.2.78');

/* LAN access to the management VLAN off: no management link */
mgmt = { ...mgmt, lan_access: false };
so = t.slaves_of(uci, mgmt, fttr.onus);
for (let x in so.slaves)
	if (x.sn == 'TSTA00000003')
		check('mgmt unreachable', x.web.ip, '');

/* get_dashboard: every live ONU row carries web */
const d = t.methods.get_dashboard.call({ args: {} });
const o = {};
for (let x in d.onus)
	o[x.sn] = x;
check('dash arp-only', o.TSTA00000001?.web?.ip, '192.0.2.47');
check('dash stock', o.TSTB00000004?.web?.ip, '192.0.2.34');
check('dash stock path', o.TSTB00000004?.web?.path, '/');
check('dash mgmt', o.TSTA00000003?.web?.ip, '198.51.100.30');

/* Why a slave is offline: only what zte-fttrd can report */
check('dash offline reason', o.TSTA00000007?.offline_reason, 'no_signal');
check('dash unknown reason', o.TSTA00000008?.offline_reason, '');
check('dash online reason', o.TSTA00000001?.offline_reason, '');

/* Upstream path: what zte-fttrd reports; a config without the option is on */
check('up config default', d.config.hw_upstream, true);
check('up active', d.olt.hw_upstream_active, false);
check('up error', d.olt.hw_upstream_error, 'held');
check('up held', d.olt.hw_upstream_held, true);

/* get_mgmt_leases still lists the management leases */
const ml = t.methods.get_mgmt_leases.call({ args: {} });
check('mgmt leases', join(',', map(ml.leases, (l) => l.ip)), '198.51.100.20,198.51.100.30');
check('mgmt slaves', length(ml.slaves), 8);

/* set_global: reload_config runs only when FTTR is switched on or off */
let cmds = [];
global.system = function(c) { push(cmds, (type(c) == 'array') ? c[2] : c); return 0; };
global.__confdir = ARGV[2];
function set_global(enabled, hairpin, more) {
	cmds = [];
	const r = t.methods.set_global.call({ args: { payload: { enabled, hairpin, auto_bridge: true, ...(more || {}) } } });
	return r?.ok ? join('|', cmds) : r?.error;
}
const Q = ' >/dev/null 2>&1';
const EVENT = `ubus call service event '{"type":"config.change","data":{"package":"zte_fttr"}}'`;
const bus0 = global.__fake_bus;
let registered = true;
global.__fake_bus = (obj, method, args) => (obj == 'service' && method == 'list') ?
	(registered ? { 'zte-fttrd': {} } : {}) : bus0(obj, method, args);
check('save, still on', set_global(true, true), `(/etc/init.d/zte-fttrd reload)${Q} &`);
check('switch off', set_global(false, true), `(/sbin/reload_config; ${EVENT})${Q} &`);
check('save, still off', set_global(false, false), `(/etc/init.d/zte-fttrd stop)${Q} &`);
check('switch on', set_global(true, false), `(/sbin/reload_config; ${EVENT})${Q} &`);
/* not registered in procd: no trigger, so the init script is called too */
registered = false;
check('switch off, not registered', set_global(false, false), `(/sbin/reload_config; ${EVENT}; /etc/init.d/zte-fttrd stop)${Q} &`);
check('switch on, not registered', set_global(true, false), `(/sbin/reload_config; ${EVENT}; /etc/init.d/zte-fttrd reload)${Q} &`);
registered = true;

/* gpon_sym: kept unless sent. zte-fttrd refuses to reload a change of it or of
 * dba_mode, its init script then restarts it
 */
function sym_uci(v) {
	const c = cursor(global.__confdir);
	c.load('zte_fttr');
	if (v != null) {
		c.set('zte_fttr', 'global', 'gpon_sym', v);
		c.commit('zte_fttr');
	}
	return c.get('zte_fttr', 'global', 'gpon_sym');
}
function dash() { return t.methods.get_dashboard.call({ args: {} }); }
const RELOAD = `(/etc/init.d/zte-fttrd reload)${Q} &`;
check('sym unset', dash().config.gpon_sym, null);
check('sym not sent: reload', set_global(true, true), RELOAD);
check('sym not sent: still unset', sym_uci(), null);
check('sym on: reload', set_global(true, true, { gpon_sym: true }), RELOAD);
check('sym on: stored', sym_uci(), '1');
check('sym on: config', dash().config.gpon_sym, true);
check('sym on again: reload', set_global(true, true, { gpon_sym: true }), RELOAD);
check('sym off: reload', set_global(true, true, { gpon_sym: false }), RELOAD);
check('sym off: stored', sym_uci(), '0');
check('sym off: config', dash().config.gpon_sym, false);
check('sym auto kept', sym_uci('auto') && set_global(true, true) && sym_uci(), 'auto');
check('sym changed while off: stop', set_global(false, true, { gpon_sym: true }), `(/sbin/reload_config; ${EVENT})${Q} &`);
check('sym state unknown', dash().olt.gpon_sym, null);
set_global(true, true);
fttr.hw_ready = true; fttr.gpon_sym = 'on';
check('sym state on', dash().olt.gpon_sym, 'on');

/* dba_mode: 'static' unless hw or auto is set; set_receiver reloads only and
 * leaves options of older releases alone
 */
function opt(k, v) {
	const c = cursor(global.__confdir);
	c.load('zte_fttr');
	if (v != null) {
		c.set('zte_fttr', 'global', k, v);
		c.commit('zte_fttr');
	}
	return c.get('zte_fttr', 'global', k);
}
function restarted(enabled, extra) {
	const r = t.methods.set_global.call({ args: { payload: { enabled, auto_bridge: true, ...extra } } });
	return r?.ok ? r.restarted : 'refused';
}
function set_receiver(t3_ranged) {
	cmds = [];
	const r = t.methods.set_receiver.call({ args: { payload: { t3_ranged } } });
	return r?.ok ? join('|', cmds) : 'refused';
}
opt('dba_mode', '');
check('dba unset is static', dash().config.dba_mode, 'static');
check('dba static to hw: restarted', restarted(true, { dba_mode: 'hw' }), true);
check('dba hw again: not restarted', restarted(true, { dba_mode: 'hw' }), false);
check('sym change: restarted', restarted(true, { gpon_sym: false }), true);
check('dba hw: config', dash().config.dba_mode, 'hw');
check('t3 over the hw gap', set_receiver('119'), 'refused');
check('dba to auto: reload', set_global(true, true, { dba_mode: 'auto' }), RELOAD);
check('dba auto: stored', opt('dba_mode'), 'auto');
check('dba bad value', set_global(true, true, { dba_mode: 'x' }), 'DBA 模式无效');
opt('urx_native_profile', 'stock_full');
check('t3 in the static gap: no restart', set_receiver('119'), '');
check('t3 stored', opt('t3_ranged'), '119');
check('old option left alone', opt('urx_native_profile'), 'stock_full');
check('old option not shown', dash().config.urx_native_profile, null);

print(fails ? `FAILED ${fails}\n` : 'ALL OK\n');
exit(fails ? 1 : 0);
