#!/usr/bin/env ucode
'use strict';
/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Sync /etc/config/zmesh controller wireless settings to local /etc/config/wireless.
 * Idempotent: only commits and reloads Wi-Fi when at least one UCI option changes.
 *
 * Stock-style takeover: the user's own AP keeps its section and only gets the
 * profile values. Before the first change of an option on a user wifi-iface or
 * wifi-device its value is saved as zmesh_orig_<opt> ('__unset__' when it was
 * absent), so turning Mesh off puts back exactly what the user had. On a
 * wifi-device zmesh_set_<opt> also keeps what was written: when the current
 * value differs from it, the user changed the option later and that value stays.
 *
 *   (no flag)         take over (controller), or restore when Mesh is off
 *   --force           also sync an untouched default profile
 *   --restore         put the saved user values back, drop zmesh_* sections
 *   --guest-check     exit 0 when this unit can run a guest network, else 1
 *   --legacy-cleanup  only drop sections left by the old zte-meshd (agent:
 *                     its mesh Wi-Fi moves onto the suspended user APs)
 *   --no-reload       commit without reloading Wi-Fi (uci-defaults)
 *
 * M5-T2 / FG-ZRM-19, 32, 35:
 *  - Deterministic Zero-Wire-Key FT-SAE wildcard R0KH/R1KH derivation:
 *      kh_key = LowerHex32(Trunc128(HMAC-SHA256(passphrase, "ZMESH-FT-KH-v1:" + mdid + ":" + vap_ssid)))
 *  - OpenWrt 25.12 ap.uc / hostapd.sh contract:
 *      ft_over_ds = '0'
 *      pure psk2: ft_psk_generate_local = '1', delete r0kh / r1kh
 *      sae / sae-mixed: ft_psk_generate_local = '0', comma-separated list:
 *        r0kh = [ 'ff:ff:ff:ff:ff:ff,*,' + kh_key ]
 *        r1kh = [ '00:00:00:00:00:00,00:00:00:00:00:00,' + kh_key ]
 *      effective_11r == 0: ieee80211r = '0', delete r0kh / r1kh / ft_psk_generate_local
 */
import { cursor } from 'uci';
import { basename, dirname, glob, mkdir, open, readfile, realpath, unlink, writefile } from 'fs';

const SHA256_K = [
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
];

function str_to_bytes(s) {
	const out = [];
	const n = length(s);
	for (let i = 0; i < n; i++)
		push(out, ord(s, i) & 0xff);
	return out;
}

function rotr32(x, n) {
	const u = x & 0xffffffff;
	return ((u >> n) | ((u << (32 - n)) & 0xffffffff)) & 0xffffffff;
}

function sha256_bytes(msg_bytes) {
	const blk = [];
	const mlen = length(msg_bytes);
	for (let i = 0; i < mlen; i++)
		push(blk, msg_bytes[i] & 0xff);
	push(blk, 0x80);
	while ((length(blk) % 64) != 56)
		push(blk, 0x00);
	const bit_hi = int((mlen * 8) / 4294967296) & 0xffffffff;
	const bit_lo = (mlen * 8) & 0xffffffff;
	push(blk, (bit_hi >> 24) & 0xff, (bit_hi >> 16) & 0xff, (bit_hi >> 8) & 0xff, bit_hi & 0xff);
	push(blk, (bit_lo >> 24) & 0xff, (bit_lo >> 16) & 0xff, (bit_lo >> 8) & 0xff, bit_lo & 0xff);

	let h0 = 0x6a09e667, h1 = 0xbb67ae85, h2 = 0x3c6ef372, h3 = 0xa54ff53a;
	let h4 = 0x510e527f, h5 = 0x9b05688c, h6 = 0x1f83d9ab, h7 = 0x5be0cd19;
	const w = [];
	for (let i = 0; i < 64; i++)
		push(w, 0);

	const total = length(blk);
	for (let off = 0; off < total; off += 64) {
		for (let i = 0; i < 16; i++) {
			const j = off + i * 4;
			w[i] = (((blk[j] << 24) | (blk[j + 1] << 16) | (blk[j + 2] << 8) | blk[j + 3]) & 0xffffffff);
		}
		for (let i = 16; i < 64; i++) {
			const s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ ((w[i - 15] & 0xffffffff) >> 3);
			const s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ ((w[i - 2] & 0xffffffff) >> 10);
			w[i] = (w[i - 16] + s0 + w[i - 7] + s1) & 0xffffffff;
		}
		let a = h0, b = h1, c = h2, d = h3, e = h4, f = h5, g = h6, h = h7;
		for (let i = 0; i < 64; i++) {
			const S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
			const ch = ((e & f) ^ ((~e & 0xffffffff) & g)) & 0xffffffff;
			const t1 = (h + S1 + ch + SHA256_K[i] + w[i]) & 0xffffffff;
			const S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
			const maj = ((a & b) ^ (a & c) ^ (b & c)) & 0xffffffff;
			const t2 = (S0 + maj) & 0xffffffff;
			h = g; g = f; f = e;
			e = (d + t1) & 0xffffffff;
			d = c; c = b; b = a;
			a = (t1 + t2) & 0xffffffff;
		}
		h0 = (h0 + a) & 0xffffffff; h1 = (h1 + b) & 0xffffffff;
		h2 = (h2 + c) & 0xffffffff; h3 = (h3 + d) & 0xffffffff;
		h4 = (h4 + e) & 0xffffffff; h5 = (h5 + f) & 0xffffffff;
		h6 = (h6 + g) & 0xffffffff; h7 = (h7 + h) & 0xffffffff;
	}

	const hs = [ h0, h1, h2, h3, h4, h5, h6, h7 ];
	const out = [];
	for (let i = 0; i < 8; i++) {
		const v = hs[i];
		push(out, (v >> 24) & 0xff, (v >> 16) & 0xff, (v >> 8) & 0xff, v & 0xff);
	}
	return out;
}

function hmac_sha256_trunc128_hex(key_str, msg_str) {
	let kb = str_to_bytes(key_str);
	const mb = str_to_bytes(msg_str);
	if (length(kb) > 64)
		kb = sha256_bytes(kb);
	while (length(kb) < 64)
		push(kb, 0x00);

	const inner_in = [];
	const outer_in = [];
	for (let i = 0; i < 64; i++) {
		push(inner_in, (kb[i] ^ 0x36) & 0xff);
		push(outer_in, (kb[i] ^ 0x5c) & 0xff);
	}
	for (let i = 0; i < length(mb); i++)
		push(inner_in, mb[i]);
	const inner_h = sha256_bytes(inner_in);
	for (let i = 0; i < 32; i++)
		push(outer_in, inner_h[i]);
	const tag = sha256_bytes(outer_in);

	let hex = '';
	for (let i = 0; i < 16; i++)
		hex += sprintf('%02x', tag[i]);
	return hex;
}

function normalize_mdid_hex4(raw_mdid) {
	let m = lc(trim('' + (raw_mdid || '5a4d')));
	if (!match(m, /^[0-9a-f]{4}$/) || m == '0000')
		m = '5a4d';
	return m;
}

function derive_ft_kh_key(passphrase, raw_mdid, vap_ssid) {
	if (!passphrase || length(passphrase) == 0 || !vap_ssid || length(vap_ssid) == 0)
		return '';
	const mdom = normalize_mdid_hex4(raw_mdid);
	return hmac_sha256_trunc128_hex(passphrase, `ZMESH-FT-KH-v1:${mdom}:${vap_ssid}`);
}

/* Built-in test-vector mode for M5-R1 C11 <-> ucode exact equivalence audit */
if (length(ARGV) >= 4 && ARGV[0] == '--derive-kh') {
	print(derive_ft_kh_key(ARGV[1], ARGV[2], ARGV[3]) + '\n');
	exit(0);
}

const force = ('--force' in ARGV);
const want_restore = ('--restore' in ARGV);
const legacy_only = ('--legacy-cleanup' in ARGV);
const no_reload = ('--no-reload' in ARGV);
const ZMESH_UNSET = '__unset__';
const confdir = getenv('ZMESH_UCI_CONFDIR');
const dry_run = (getenv('ZMESH_DRY_RUN') == '1');
const uci = confdir ? cursor(confdir) : cursor();

uci.load('zmesh');
let g = uci.get_all('zmesh', 'global') || {};

function reload_wifi() {
	if (!dry_run && !no_reload)
		system('ubus call network reload >/dev/null 2>&1 || (/sbin/wifi reload >/dev/null 2>&1 &)');
}

/* Guest, IoT and additional APs, made by this script */
function extra_section(sn) {
	return index(sn, 'zmesh_guest_') == 0 || index(sn, 'zmesh_iot_') == 0 ||
	       index(sn, 'zmesh_bss_') == 0;
}

/* Sections this script (or the old zte-meshd) created: removed on restore */
function own_section(s) {
	return s.zmesh_managed == '1' || extra_section(s['.name'] || '');
}

/*
 * The guest APs get a network of their own: a bridge without any LAN port, a
 * DHCP pool and a firewall zone that only leads to the WAN zone. Rules on
 * br-lan would not do, the hardware forwards inside a bridge on its own.
 * Everything here has a fixed section name, so it can be taken away again
 * without touching networks of the user.
 */
const GUEST_NET = 'zmesh_guest';
const GUEST_DEV = 'br-zmguest';
const GUEST_ZONE = 'zmguest';
const GUEST_SECTIONS = {
	network: [ 'zmesh_guest_dev', GUEST_NET ],
	dhcp: [ GUEST_NET ],
	firewall: [ 'zmesh_guest_zone', 'zmesh_guest_wan', 'zmesh_guest_dhcp',
		    'zmesh_guest_dns', 'zmesh_guest_dhcpv6', 'zmesh_guest_icmpv6' ]
};

function as_list(v) {
	if (type(v) == 'array')
		return v;
	return filter(split(trim('' + (v ?? '')), /\s+/), (x) => length(x) > 0);
}

/* Zones that zte-fttr-mgmt and zte-pon-mgmt make to reach other units: masqueraded too, no way out */
const MGMT_ZONES = [ 'fttr_mgmtdn', 'pon_mgmt' ];

/* The WAN zone LAN traffic is routed to; null: this unit is no router */
function guest_wan_zone() {
	if (!uci.load('network') || !uci.load('firewall'))
		return null;
	const lan = uci.get_all('network', 'lan') || {};
	/* An access point has its address from, or its gateway in, the LAN */
	if ((lan.proto || 'static') != 'static' || length('' + (lan.gateway ?? '')))
		return null;
	const zones = [];
	uci.foreach('firewall', 'zone', (s) => { push(zones, s); });
	const lan_zone = filter(zones, (z) => 'lan' in as_list(z.network))[0];
	if (!lan_zone)
		return null;
	const dests = {};
	uci.foreach('firewall', 'forwarding', (s) => {
		if (s.src == lan_zone.name && s.enabled != '0')
			dests[s.dest] = true;
	});
	const wan = filter(zones, (z) => z != lan_zone && dests[z.name] &&
		(z.name == 'wan' || z.masq == '1') && !(z.name in MGMT_ZONES) &&
		length(filter(as_list(z.network), (n) => {
			const i = uci.get_all('network', n);
			return i && i['.type'] == 'interface' && i.disabled != '1' &&
				i.proto != 'none' && i.proto != 'wireguard';
		})) > 0);
	return (filter(wan, (z) => z.name == 'wan')[0] || wan[0])?.name;
}

function ip4_num(s) {
	const m = match('' + (s ?? ''), /^([0-9]+)\.([0-9]+)\.([0-9]+)\.([0-9]+)$/);
	return m ? +m[1] * 16777216 + +m[2] * 65536 + +m[3] * 256 + +m[4] : null;
}

/* A /24 that no other network of this unit uses, the present one if it still fits */
function guest_addr() {
	const used = [];
	const add = (addr, mask) => {
		const a = split('' + (addr ?? ''), '/');
		const ip = ip4_num(a[0]);
		let plen = (a[1] != null) ? +a[1] : (type(mask) == 'int') ? mask : 24;
		const mn = (a[1] == null && type(mask) != 'int') ? ip4_num(mask) : null;
		if (mn != null)
			for (plen = 0; plen < 32 && (mn & (1 << (31 - plen))); plen++);
		if (ip == null || !(plen > 0 && plen <= 32))
			return;
		const size = 1 << (32 - ((plen > 24) ? 24 : plen));
		push(used, { from: ip - ip % size, to: ip - ip % size + size });
	};
	uci.foreach('network', 'interface', (s) => {
		if (s['.name'] != GUEST_NET)
			for (let a in as_list(s.ipaddr))
				add(a, s.netmask);
	});
	if (!confdir) {
		/* Also addresses given by an upstream router */
		try {
			for (let i in require('ubus').connect()?.call('network.interface', 'dump')?.interface)
				if (i.interface != GUEST_NET)
					for (let a in i['ipv4-address'])
						add(a.address, a.mask);
		} catch (e) {}
	}
	const free = (ip) => {
		const n = ip4_num(ip);
		return n != null && !length(filter(used, (u) => n >= u.from && n < u.to));
	};
	const cur = uci.get('network', GUEST_NET, 'ipaddr');
	if (cur && free(cur))
		return cur;
	for (let net in [ '192.168', '10.254' ])
		for (let i = 60; i < 250; i++)
			if (free(`${net}.${i}.1`))
				return `${net}.${i}.1`;
	return null;
}

/* Write @want into its section; false: it was there like this already */
function put_section(conf, sn, stype, want) {
	const cur = uci.get_all(conf, sn);
	let dirty = false;
	if (!cur || cur['.type'] != stype) {
		if (cur)
			uci.delete(conf, sn);
		uci.set(conf, sn, stype);
		dirty = true;
	}
	for (let k, v in want) {
		if (!dirty && sprintf('%J', cur?.[k]) == sprintf('%J', v))
			continue;
		uci.set(conf, sn, k, v);
		dirty = true;
	}
	return dirty;
}

/* Firewall first: it knows the bridge by name, before a client can use it */
function guest_net_reload(dirty) {
	if (no_reload || dry_run)
		return;
	if (dirty.firewall)
		system('/etc/init.d/firewall reload >/dev/null 2>&1');
	if (dirty.network)
		system('ubus call network reload >/dev/null 2>&1');
	if (dirty.dhcp)
		system('/etc/init.d/dnsmasq reload >/dev/null 2>&1; [ ! -x /etc/init.d/odhcpd ] || /etc/init.d/odhcpd reload >/dev/null 2>&1');
}

function guest_net_up(wan) {
	uci.load('dhcp');
	const ip = guest_addr();
	if (!ip)
		return false;
	const dirty = {};
	const put = (conf, sn, stype, want) => {
		if (put_section(conf, sn, stype, want))
			dirty[conf] = true;
	};
	put('network', 'zmesh_guest_dev', 'device', { name: GUEST_DEV, type: 'bridge', bridge_empty: '1' });
	put('network', GUEST_NET, 'interface', {
		device: GUEST_DEV, proto: 'static', ipaddr: ip, netmask: '255.255.255.0', ip6assign: '64'
	});
	put('dhcp', GUEST_NET, 'dhcp', {
		interface: GUEST_NET, start: '10', limit: '240', leasetime: '2h', ra: 'server', dhcpv6: 'server'
	});
	put('firewall', 'zmesh_guest_zone', 'zone', {
		name: GUEST_ZONE, network: [ GUEST_NET ], device: [ GUEST_DEV ],
		input: 'REJECT', output: 'ACCEPT', forward: 'REJECT'
	});
	put('firewall', 'zmesh_guest_wan', 'forwarding', { src: GUEST_ZONE, dest: wan });
	put('firewall', 'zmesh_guest_dhcp', 'rule', {
		name: 'ZMesh-Guest-DHCP', src: GUEST_ZONE, family: 'ipv4', proto: 'udp', dest_port: '67', target: 'ACCEPT'
	});
	put('firewall', 'zmesh_guest_dns', 'rule', {
		name: 'ZMesh-Guest-DNS', src: GUEST_ZONE, proto: 'tcp udp', dest_port: '53', target: 'ACCEPT'
	});
	put('firewall', 'zmesh_guest_dhcpv6', 'rule', {
		name: 'ZMesh-Guest-DHCPv6', src: GUEST_ZONE, family: 'ipv6', proto: 'udp', dest_port: '547', target: 'ACCEPT'
	});
	/* Without these no IPv6 address and no neighbour is found */
	put('firewall', 'zmesh_guest_icmpv6', 'rule', {
		name: 'ZMesh-Guest-ICMPv6', src: GUEST_ZONE, family: 'ipv6', proto: 'icmp',
		icmp_type: [ 'router-solicitation', 'neighbour-solicitation', 'neighbour-advertisement' ],
		target: 'ACCEPT'
	});
	for (let conf in dirty)
		uci.commit(conf);
	guest_net_reload(dirty);
	return true;
}

function guest_net_down() {
	const dirty = {};
	for (let conf, secs in GUEST_SECTIONS) {
		if (!uci.load(conf))
			continue;
		for (let sn in secs) {
			if (!uci.get(conf, sn))
				continue;
			uci.delete(conf, sn);
			dirty[conf] = true;
		}
		if (dirty[conf])
			uci.commit(conf);
	}
	guest_net_reload(dirty);
}

/*
 * Radios off by schedule (zmesh-sched.uc) are switched by apply_radio, which
 * marks them zmesh_sched_off. This gives them back where it does not run.
 */
function sched_undo() {
	const devs = [];
	uci.load('wireless');
	uci.foreach('wireless', 'wifi-device', (s) => {
		if (s.zmesh_sched_off != null)
			push(devs, s);
	});
	for (let s in devs) {
		const dev = s['.name'], was = s.zmesh_orig_disabled ?? ZMESH_UNSET;
		/* Changed by the user since: that value stays */
		if (s.disabled == '1' && s.zmesh_set_disabled == '1') {
			if (was == ZMESH_UNSET)
				uci.delete('wireless', dev, 'disabled');
			else
				uci.set('wireless', dev, 'disabled', was);
		}
		for (let o in [ 'zmesh_orig_disabled', 'zmesh_set_disabled', 'zmesh_sched_off' ])
			if (s[o] != null)
				uci.delete('wireless', dev, o);
	}
	return length(devs) > 0;
}

/*
 * Put the user's Wi-Fi back. with_markers=false only removes what the old
 * zte-meshd left behind (managed VAPs/MLD, suspended user APs) and keeps the
 * saved values, for nodes whose Wi-Fi now belongs to zmesh-agent.
 */
function restore_wireless(with_markers) {
	if (!uci.load('wireless'))
		return false;
	let dirty = with_markers && sched_undo();
	const secs = [];
	for (let t in [ 'wifi-iface', 'wifi-device', 'wifi-mld' ])
		uci.foreach('wireless', t, (s) => { push(secs, s); });
	for (let s in secs) {
		const sn = s['.name'];
		if (own_section(s)) {
			if (with_markers || s.zmesh_managed == '1') {
				uci.delete('wireless', sn);
				dirty = true;
			}
			continue;
		}
		if (s.zmesh_suspended == '1') {
			uci.set('wireless', sn, 'disabled', '0');
			uci.delete('wireless', sn, 'zmesh_suspended');
			dirty = true;
		}
		if (!with_markers)
			continue;
		for (let k, v in s) {
			if (index(k, 'zmesh_set_') == 0) {
				uci.delete('wireless', sn, k);
				dirty = true;
				continue;
			}
			if (index(k, 'zmesh_orig_') != 0)
				continue;
			const opt = substr(k, 11);
			const wrote = s[`zmesh_set_${opt}`];
			if (wrote != null && '' + (s[opt] ?? ZMESH_UNSET) != '' + wrote) {
				/* Changed by the user since: that value stays */
			} else if (v == ZMESH_UNSET)
				uci.delete('wireless', sn, opt);
			else
				uci.set('wireless', sn, opt, v);
			uci.delete('wireless', sn, k);
			dirty = true;
		}
		if (s.zmesh_fh != null) {
			uci.delete('wireless', sn, 'zmesh_fh');
			dirty = true;
		}
	}
	if (dirty) {
		uci.commit('wireless');
		reload_wifi();
	}
	if (with_markers)
		guest_net_down();
	return dirty;
}

/*
 * --legacy-cleanup on an agent / FTTR slave. zte-meshd broadcast the mesh
 * Wi-Fi from its own zmesh_ap_<radio> sections and kept the user's AP
 * suspended. Dropping the managed AP and waking the user AP as it is would
 * bring up the unit's pre-mesh Wi-Fi (often the open firmware default) until
 * the controller's config arrives over WSC, or for good when it never
 * arrives. Instead move the mesh SSID/security of each radio onto its
 * suspended user AP (user values saved as zmesh_orig_* for a later restore;
 * an open one is restored switched off). A suspended AP with no managed AP
 * on its radio stays off while it is open; zmesh-agent enables it when it
 * applies the controller's config.
 */
const CARRY_OPTS = [ 'ssid', 'encryption', 'key', 'hidden', 'ieee80211r',
		     'mobility_domain', 'ft_over_ds', 'ieee80211k', 'bss_transition' ];

function carry_legacy_wifi() {
	if (!uci.load('wireless'))
		return;
	const ifaces = [];
	uci.foreach('wireless', 'wifi-iface', (s) => { push(ifaces, s); });
	const lan_ap = (s) => (s.mode || 'ap') == 'ap' && !s.mld &&
		(!s.network || s.network == 'lan');
	const mesh_ap = {};
	for (let s in ifaces) {
		const sn = s['.name'] || '';
		if (s.zmesh_managed == '1' && lan_ap(s) && s.device && !mesh_ap[s.device] &&
		    !extra_section(sn))
			mesh_ap[s.device] = s;
	}
	let dirty = false;
	for (let s in ifaces) {
		const sn = s['.name'];
		if (s.zmesh_suspended != '1' || own_section(s) || !lan_ap(s))
			continue;
		const m = mesh_ap[s.device];
		if (!m) {
			if ((s.encryption || 'none') == 'none') {
				/* Stays off, also after a later --restore */
				uci.delete('wireless', sn, 'zmesh_suspended');
				uci.set('wireless', sn, 'disabled', '1');
				dirty = true;
			}
			continue;
		}
		for (let o in CARRY_OPTS) {
			const v = m[o];
			const cur = s[o];
			if ((v == null && cur == null) || (v != null && cur != null && '' + v === '' + cur))
				continue;
			if (s[`zmesh_orig_${o}`] == null)
				uci.set('wireless', sn, `zmesh_orig_${o}`, (cur == null) ? ZMESH_UNSET : cur);
			if (v == null)
				uci.delete('wireless', sn, o);
			else
				uci.set('wireless', sn, o, v);
		}
		if (m.ieee80211r == '1')
			uci.set('wireless', sn, 'ft_psk_generate_local', '1');
		/* An open pre-mesh AP is not woken again by a later --restore */
		if ((s.encryption || 'none') == 'none' && s.zmesh_orig_disabled == null)
			uci.set('wireless', sn, 'zmesh_orig_disabled', '1');
		/* Taken over by the mesh now: restore_wireless(false) leaves it alone */
		uci.delete('wireless', sn, 'zmesh_suspended');
		uci.set('wireless', sn, 'disabled', '0');
		mesh_ap[s.device] = null;
		dirty = true;
	}
	if (dirty)
		uci.commit('wireless');
}

/* Wi-Fi of an agent / FTTR slave belongs to zmesh-agent: never touch it here */
const agent_owned = (g.role == 'agent' || g.role == 'slave' || g.fttr_slave == '1');

if ('--guest-check' in ARGV)
	exit(guest_wan_zone() ? 0 : 1);
if (legacy_only) {
	if (agent_owned)
		carry_legacy_wifi();
	restore_wireless(false);
	exit(0);
}
if (want_restore) {
	if (!agent_owned)
		restore_wireless(true);
	exit(0);
}
if (agent_owned) {
	/* Left from the time as a controller: zmesh-agent would take them for its own APs */
	const undone = sched_undo();
	const left = [];
	uci.foreach('wireless', 'wifi-iface', (s) => {
		if (extra_section(s['.name'] || ''))
			push(left, s['.name']);
	});
	for (let sn in left)
		uci.delete('wireless', sn);
	if (undone || length(left)) {
		uci.commit('wireless');
		reload_wifi();
	}
	guest_net_down();
	exit(0);
}
/* Mesh off, or wired controller that must leave the local Wi-Fi alone */
if (g.enabled != '1' || g.role == 'master') {
	restore_wireless(true);
	exit(0);
}

function rand_hex(n) {
	const fp = open('/dev/urandom', 'r');
	const raw = fp ? fp.read(n) : null;
	if (fp)
		fp.close();
	let hex = '';
	for (let i = 0; i < n; i++)
		hex += sprintf('%02x', raw ? ord(raw, i) : (time() + i * 131) & 0xff);
	return hex;
}

/* WPA key as hostapd takes it: 8..63 characters or 64 hex digits */
function key_ok(k) {
	const n = length(k);
	return (n >= 8 && n <= 63) || (n == 64 && match(k, /^[0-9a-fA-F]+$/) != null);
}

/*
 * Keyed modes the Mesh profile carries to the agents without weakening them:
 * the strings zmeshd parse_encryption_akm() maps exactly (psk2[+cipher] and
 * psk-mixed -> WPA2-PSK, sae -> SAE, sae-mixed -> SAE/WPA2). Anything else
 * falls to its SAE/WPA2-mixed default (sae+ccmp, psk3: an SAE-only AP would
 * reach the agents as mixed) or has no form in WSC M2 at all (OWE,
 * enterprise wpa/wpa2/wpa3*, sae-compat, WEP, ...).
 */
function sec_keyed(e) {
	return (e in [ 'psk2', 'psk-mixed', 'sae', 'sae-mixed' ]) || index(e, 'psk2+') == 0;
}

/*
 * Security for an AP from a requested encryption/key. Never weaker than what
 * was asked: null when it cannot be applied as asked (a mode the profile
 * cannot carry, a key hostapd would refuse); the caller then leaves that AP
 * as it is instead of opening or downgrading it. On 6 GHz a PSK or mixed
 * mode becomes SAE (6 GHz allows no WPA2-PSK); 'none' stays an explicit open AP.
 */
function normalize_sec(req_enc, req_key, band) {
	const e = trim('' + (req_enc ?? 'none'));
	const k = trim('' + (req_key ?? ''));
	if (e == 'none')
		return { enc: 'none', key: '' };
	if (!sec_keyed(e) || !key_ok(k))
		return null;
	if (band == '6g' && e != 'sae')
		return { enc: 'sae', key: k };
	return { enc: e, key: k };
}

/* Radios of a wifi-iface: one name, or a list for an MLO interface */
function iface_devs(s) {
	const d = s.device;
	if (type(d) == 'array')
		return d;
	return d ? [ '' + d ] : [];
}

function is_mlo(s) {
	return s.mlo == '1' || s.mld != null || length(iface_devs(s)) > 1;
}

/* A switched-on user AP on the LAN (own, zmesh_* and isolated APs excluded) */
function user_lan_ap(s) {
	const sn = s['.name'] || '';
	if (own_section(s) || index(sn, 'zmesh_') == 0)
		return false;
	if ((s.mode || 'ap') != 'ap' || s.disabled == '1' || s.isolate == '1')
		return false;
	if (s.network && s.network != 'lan')
		return false;
	return length('' + (s.ssid ?? '')) > 0;
}

function radio_on(dev) {
	return uci.get('wireless', dev, 'disabled') != '1';
}

/*
 * The AP a controller takes over on radio @dev: the user's own single-radio
 * LAN AP, default_<dev> first. None on a radio the user switched off, or
 * without a switched-on AP (a router used wired-only keeps its Wi-Fi as it
 * is). An MLO AP is never taken over: its links share one SSID and key, and
 * rewriting it per band would split or drop it.
 */
function primary_ap(dev, ifaces) {
	let primary = null;
	if (!radio_on(dev))
		return null;
	for (let s in ifaces) {
		if (is_mlo(s) || iface_devs(s)[0] != dev || !user_lan_ap(s))
			continue;
		if (!primary || s['.name'] == `default_${dev}`)
			primary = s;
	}
	return primary;
}

/* A switched-on MLO LAN AP with a link on radio @dev */
function mlo_ap(dev, ifaces) {
	if (!radio_on(dev))
		return null;
	for (let s in ifaces)
		if (is_mlo(s) && (dev in iface_devs(s)) && user_lan_ap(s))
			return s;
	return null;
}

/*
 * uci-only controller bootstrap. A controller switched on through uci alone
 * (91-zmesh-edition, 90-zmesh-migrate) still has the untouched profile
 * (default SSID, no key). Those scripts set import_local_wifi=1; then import
 * the user's own APs into the profile as they are (2.4G -> ssid/passphrase,
 * 5G -> *_5g, second 5G/6G -> *_5gh) so that enabling Mesh changes no SSID
 * and no security, and the agents get the same Wi-Fi as this unit. Not done
 * on the bare package default (enabled controller): the profile stays
 * untouched there, so zmesh-agent keeps adopting the unit.
 *
 * All or nothing: every radio the takeover would manage must be imported
 * exactly (same SSID, security and key, one hidden setting), else nothing is
 * imported and the profile stays untouched, so the takeover leaves the local
 * Wi-Fi alone (a security the profile cannot carry, such as OWE or
 * enterprise, is never downgraded). A radio served only by an MLO AP is
 * imported from it; the MLO AP itself is never rewritten. Returns false
 * while nothing can be imported (retried on the next start).
 */
function bootstrap_profile(radios) {
	const ifaces = [];
	uci.foreach('wireless', 'wifi-iface', (s) => { push(ifaces, s); });
	const imp = {};
	let hidden = null;
	for (let r in radios) {
		const src = primary_ap(r.name, ifaces) || mlo_ap(r.name, ifaces);
		if (!src)
			continue;
		const enc = '' + (src.encryption || 'none');
		const key = (enc == 'none') ? '' : '' + (src.key ?? '');
		const sec = normalize_sec(enc, key, r.band);
		if (!sec || sec.key != key ||
		    (sec.enc != enc && !(r.band == '6g' && sec.enc == 'sae'))) {
			warn(`sync-local-wifi: ${r.band} Wi-Fi '${src['.name']}' (${enc}) cannot be carried by the Mesh profile as it is; local Wi-Fi not imported, left as it is\n`);
			return false;
		}
		const h = (src.hidden == '1') ? '1' : '0';
		if (hidden != null && h != hidden) {
			warn('sync-local-wifi: hidden differs between bands; local Wi-Fi not imported, left as it is\n');
			return false;
		}
		hidden = h;
		if (!imp[r.band])
			imp[r.band] = { ssid: '' + src.ssid, enc, key };
	}
	const prim = imp['2g'] || imp['5g'] || imp['5gh'] || imp['6g'];
	if (!prim)
		return false;
	const set = (o, v) => uci.set('zmesh', 'global', o, '' + v);
	set('ssid', prim.ssid);
	set('passphrase', prim.key);
	uci.delete('zmesh', 'global', 'key');
	set('encryption', prim.enc);
	set('hidden', hidden);
	const b5 = imp['5g'] || prim;
	set('ssid_5g', b5.ssid);
	set('key_5g', b5.key);
	set('encryption_5g', b5.enc);
	/* They would win over key_5g / key_5gh */
	uci.delete('zmesh', 'global', 'passphrase_5g');
	uci.delete('zmesh', 'global', 'passphrase_5gh');
	const b5h = imp['5gh'] || imp['6g'];
	if (b5h) {
		set('ssid_5gh', b5h.ssid);
		set('key_5gh', b5h.key);
		set('encryption_5gh', b5h.enc);
	}
	let differ = false;
	for (let b in [ b5, b5h ])
		if (b && (b.ssid != prim.ssid || b.key != prim.key || b.enc != prim.enc))
			differ = true;
	/* Per-band names and keys stay apart */
	if (differ)
		set('smart_connect', '0');
	if (length('' + (g.mesh_token || '')) < 16)
		set('mesh_token', rand_hex(16));
	if (length('' + (g.mesh_key || '')) < 8)
		set('mesh_key', substr(rand_hex(12), 0, 24));
	uci.delete('zmesh', 'global', 'import_local_wifi');
	uci.commit('zmesh');
	uci.load('zmesh');
	g = uci.get_all('zmesh', 'global') || {};
	return true;
}

function profile_untouched() {
	const s = trim('' + (g.ssid || ''));
	const k = trim('' + (g.passphrase || g.key || ''));
	return (s == '' || s == 'ZMesh') && length(k) == 0 && g.onboard_state != 'configured';
}

uci.load('wireless');
const radios = [];
let seen_5g = false;
uci.foreach('wireless', 'wifi-device', (s) => {
	const name = s['.name'];
	if (!name)
		return;
	let band = lc('' + (s.band || ''));
	if (band != '2g' && band != '5g' && band != '6g') {
		const hw = lc('' + (s.hwmode || ''));
		const ch = +(s.channel || 0);
		if (hw == '11a' || ch >= 36)
			band = '5g';
		else
			band = '2g';
	}
	if (band == '5g') {
		if (seen_5g)
			band = '5gh';
		else
			seen_5g = true;
	}
	push(radios, { name, band, sec: s });
});

/* Several radios of one phy on one band: the band does not say whose a channel is */
const base_band = (b) => (b == '5gh') ? '5g' : b;
for (let r in radios)
	r.shared = length(filter(radios, (o) => o != r && base_band(o.band) == base_band(r.band) &&
		o.sec.path == r.sec.path && o.sec.phy == r.sec.phy)) > 0;

if (length(radios) == 0)
	exit(0);

if (!force && g.role == 'controller' && g.import_local_wifi == '1' && profile_untouched())
	bootstrap_profile(radios);

/* Nothing to sync: only a radio that a schedule rule left off comes back */
function no_profile() {
	if (sched_undo()) {
		uci.commit('wireless');
		reload_wifi();
	}
	exit(0);
}

const ssid = trim('' + (g.ssid || ''));
if (length(ssid) == 0)
	no_profile();

const key = trim('' + (g.passphrase || g.key || ''));
const enc_raw = trim('' + (g.encryption || 'sae-mixed'));

/* Protect factory-default Wi-Fi until user configures ZMesh or forces sync */
if (!force && ssid == 'ZMesh' && length(key) == 0 && g.onboard_state != 'configured')
	no_profile();

/* Locate optional local node override matching bridge MAC */
const bridge = trim('' + (g.bridge || 'br-lan'));
const local_mac = lc(trim('' + (getenv('ZMESH_LOCAL_MAC') || readfile(`/sys/class/net/${bridge}/address`) || '')));
let local_ov = null;
if (length(local_mac) >= 12) {
	uci.foreach('zmesh', 'node', (s) => {
		if (lc(trim('' + (s.node_id || s.al_mac || ''))) == local_mac)
			local_ov = s;
	});
}

/*
 * Node sections written by older versions: a single 5G radio on channel 100
 * or higher was saved as band_5gh_*, which was never applied here, so it is
 * dropped. An unticked "disabled" was saved as '0', which switched on again a
 * radio the user had switched off.
 */
if (local_ov) {
	const sn = local_ov['.name'];
	const one_5g = length(filter(radios, (r) => r.band == '5g')) == 1 &&
		!length(filter(radios, (r) => r.band == '5gh'));
	let migrated = false;
	for (let k, v in { ...local_ov }) {
		if ((one_5g && index(k, 'band_5gh_') == 0) ||
		    (match(k, /^band_.*_disabled$/) && v != '1')) {
			uci.delete('zmesh', sn, k);
			migrated = true;
		}
	}
	if (migrated) {
		uci.commit('zmesh');
		local_ov = uci.get_all('zmesh', sn);
	}
}

/* changed: Wi-Fi must be reloaded; marked: only our own markers changed */
let changed = false;
let marked = false;

/* Record the user's value once, before the first change (own sections excluded) */
function save_orig(sec, opt) {
	if (!sec || index(sec, 'zmesh_') == 0 || index(opt, 'zmesh_orig_') == 0)
		return;
	const okey = `zmesh_orig_${opt}`;
	if (uci.get('wireless', sec, okey) != null)
		return;
	const cur = uci.get('wireless', sec, opt);
	uci.set('wireless', sec, okey, (cur == null) ? ZMESH_UNSET : cur);
}

function set_if_diff(sec, opt, val) {
	const cur = uci.get('wireless', sec, opt);
	if (('' + (cur ?? '')) !== ('' + val)) {
		save_orig(sec, opt);
		uci.set('wireless', sec, opt, '' + val);
		changed = true;
	}
}

function del_if_set(sec, opt) {
	const cur = uci.get('wireless', sec, opt);
	if (cur != null) {
		save_orig(sec, opt);
		uci.delete('wireless', sec, opt);
		changed = true;
	}
}

/* Put back the user's value saved before our first change, if any */
function restore_opt(sec, opt) {
	const k = `zmesh_orig_${opt}`;
	const v = uci.get('wireless', sec, k);
	if (v == null)
		return;
	if (v == ZMESH_UNSET)
		uci.delete('wireless', sec, opt);
	else
		uci.set('wireless', sec, opt, v);
	uci.delete('wireless', sec, k);
	changed = true;
}

/*
 * Options of a wifi-device: as above, and what was written is kept, so that a
 * value the user gave the radio later (Network > Wireless) is not put back to
 * an older one when the mesh setting is removed. val null deletes the option.
 */
function set_dev(dev, opt, val) {
	const okey = `zmesh_orig_${opt}`, skey = `zmesh_set_${opt}`;
	const cur = '' + (uci.get('wireless', dev, opt) ?? ZMESH_UNSET);
	const want = (val == null) ? ZMESH_UNSET : '' + val;
	const wrote = uci.get('wireless', dev, skey);
	if (cur == want) {
		/* Taken over by a version without zmesh_set_ */
		if (wrote != want && uci.get('wireless', dev, okey) != null) {
			uci.set('wireless', dev, skey, want);
			marked = true;
		}
		return;
	}
	if (uci.get('wireless', dev, okey) == null || (wrote != null && wrote != cur))
		uci.set('wireless', dev, okey, cur);
	if (val == null)
		uci.delete('wireless', dev, opt);
	else
		uci.set('wireless', dev, opt, want);
	uci.set('wireless', dev, skey, want);
	changed = true;
}

/*
 * Is the present value the one we wrote? Not known without zmesh_set_ (taken
 * over by an older version): it may be the user's own, so it counts as his.
 */
function dev_is_ours(dev, opt) {
	const wrote = uci.get('wireless', dev, `zmesh_set_${opt}`);
	return wrote != null && '' + (uci.get('wireless', dev, opt) ?? ZMESH_UNSET) == wrote;
}

function restore_dev(dev, opt) {
	const ours = dev_is_ours(dev, opt);
	if (uci.get('wireless', dev, `zmesh_set_${opt}`) != null) {
		uci.delete('wireless', dev, `zmesh_set_${opt}`);
		marked = true;
	}
	if (ours) {
		restore_opt(dev, opt);
	} else if (uci.get('wireless', dev, `zmesh_orig_${opt}`) != null) {
		uci.delete('wireless', dev, `zmesh_orig_${opt}`);
		marked = true;
	}
}

/* What the option goes back to when the mesh does not set it */
function base_opt(dev, opt) {
	const orig = uci.get('wireless', dev, `zmesh_orig_${opt}`);
	if (orig == null || !dev_is_ours(dev, opt))
		return '' + (uci.get('wireless', dev, opt) ?? '');
	return (orig == ZMESH_UNSET) ? '' : '' + orig;
}

/*
 * What the radio hardware can do: modes from /etc/board.json (wifi-detect),
 * channels and their power limit from nl80211. Empty = not known yet, then
 * nothing is written that depends on it. Tests give both as files.
 */
function read_json(path) {
	try { return json(readfile(path) || 'null'); } catch (e) { return null; }
}

const BOARD_KEY = { '2g': '2G', '5g': '5G', '5gh': '5G', '6g': '6G' };
let hw_cache = null;

function phy_path(name) {
	let p = realpath(`/sys/class/ieee80211/${name}/device`) || '';
	p = replace(p, /^\/sys\/devices\//, '');
	if (match(p, /^platform\/.*\/pci/))
		p = replace(p, /^platform\//, '');
	const idx = (n) => +trim(readfile(`/sys/class/ieee80211/${n}/index`) || '0');
	const all = map(glob(`/sys/class/ieee80211/${name}/device/ieee80211/*`) || [], (x) => basename(x));
	sort(all, (a, b) => idx(a) - idx(b));
	const ofs = index(all, name);
	return (ofs > 0) ? `${p}+${ofs}` : p;
}

function hw_info() {
	if (hw_cache)
		return hw_cache;
	const f = getenv('ZMESH_WIPHY_JSON');
	let w = null;
	if (f) {
		w = read_json(f);
	} else {
		try {
			const nl = require('nl80211');
			w = {
				phys: nl.request(nl.const.NL80211_CMD_GET_WIPHY, nl.const.NLM_F_DUMP, { split_wiphy_dump: true })
			};
		} catch (e) {}
	}
	hw_cache = {
		board: read_json(getenv('ZMESH_BOARD_JSON') || '/etc/board.json')?.wlan || {},
		phys: filter(w?.phys || [], (p) => !!p)
	};
	return hw_cache;
}

function freq_band(f) {
	return (f > 5900) ? '6G' : ((f > 4000) ? '5G' : '2G');
}

function freq_chan(f) {
	return (f == 2484) ? 14 : int((f < 2484) ? (f - 2407) / 5 : ((f < 5950) ? (f - 5000) / 5 : (f - 5950) / 5));
}

/* { modes, freqs } of radio @r */
function radio_hw(r) {
	const hw = hw_info();
	const bk = BOARD_KEY[r.band];
	const cfg = r.sec;
	let phy = null, entry = null;
	const cand = [];
	for (let p in hw.phys) {
		if (!length(filter(p.wiphy_bands || [], (b) => b?.freqs?.[0] && freq_band(b.freqs[0].freq) == bk)))
			continue;
		push(cand, p);
		if ((cfg.phy && cfg.phy == p.wiphy_name) || (cfg.path && cfg.path == (p.path ?? phy_path(p.wiphy_name))))
			phy = p;
	}
	if (!phy && length(cand) == 1)
		phy = cand[0];
	const known = [];
	for (let name, e in hw.board) {
		if (!e?.info?.bands?.[bk])
			continue;
		push(known, e);
		if ((cfg.path && e.path == cfg.path) || (cfg.phy && cfg.phy == name))
			entry = e;
	}
	if (!entry && length(known) == 1)
		entry = known[0];
	const own = (l) => (cfg.radio == null) ? [] :
		(filter(l || [], (x) => x?.index == +cfg.radio)[0]?.freq_ranges || []);
	let ranges = own(phy?.radios);
	if (!length(ranges))
		ranges = map(own(entry?.info?.radios), (x) => ({ start: x[0], end: x[1] }));
	const in_range = (f) => (!length(ranges) && !r.shared) ||
		length(filter(ranges, (x) => f * 1000 >= x.start && f * 1000 <= x.end)) > 0;
	const freqs = [];
	for (let b in (phy?.wiphy_bands || []))
		for (let f in (b?.freqs || []))
			if (f && !f.disabled && freq_band(f.freq) == bk && in_range(f.freq))
				push(freqs, f);
	return {
		modes: filter(entry?.info?.bands?.[bk]?.modes || [], (m) => m != 'NOHT'),
		freqs
	};
}

/* Is there a block of @width MHz with primary channel @ch? The same rule is in luci.zmesh */
function chan_width_ok(band, ch, width) {
	if (band == '2g')
		return ch >= 1 && ch <= 14 && width <= ((ch == 14) ? 20 : 40);
	if (band == '6g')
		return ch >= 1 && ch <= 233 && (ch - 1) % 4 == 0 && (width <= 20 ||
			(width == 40 && ch <= 229) || (width > 40 && width <= 320 && ch <= 221));
	if (!((ch >= 36 && ch <= 64 && ch % 4 == 0) || (ch >= 100 && ch <= 144 && ch % 4 == 0) ||
	      (ch >= 149 && ch <= 177 && ch % 4 == 1)))
		return false;
	if (width <= 20)
		return true;
	if (width <= 80)
		return ch < 165;
	return width == 160 && (ch <= 64 || (ch >= 100 && ch <= 128));
}

function mode_width(ht) {
	const m = match('' + (ht ?? ''), /(320|160|80|40|20)$/);
	return m ? +m[1] : 0;
}

/*
 * Hotplug script 20-zmesh-local-wifi runs this again when a phy appears while
 * this file is there.
 */
const WAIT_FILE = getenv('ZMESH_WIFI_WAIT_FILE') || '/var/run/zmesh/local_wifi_wait';
let waiting = false;

/* Is what the radio can do not known yet, so that these cannot be checked? */
function radio_cfg_waits(r, hw, ch, ht) {
	const n = +(length(ch) ? ch : base_opt(r.name, 'channel')) || 0;
	return (length(ht) && !length(hw.modes)) || (n > 0 && !length(hw.freqs));
}

/* Why the wished channel/mode cannot run on radio @r ('' = it can) */
function radio_cfg_error(r, hw, ch, ht) {
	if (length(ht) && !(ht in hw.modes))
		return `mode ${ht} not supported`;
	const n = +(length(ch) ? ch : base_opt(r.name, 'channel')) || 0;
	const width = mode_width(length(ht) ? ht : base_opt(r.name, 'htmode')) || 20;
	if (length(ch) && n > 0 && !length(filter(hw.freqs, (f) => freq_chan(f.freq) == n)))
		return `channel ${ch} not available`;
	if (n > 0 && !chan_width_ok((r.band == '5gh') ? '5g' : r.band, n, width))
		return `channel ${n} has no ${width} MHz block`;
	return '';
}

/*
 * Power limit in dBm of channel @ch; 0 = not known. Channel auto: the lowest
 * limit of the usable channels, not that of the running one, so that the
 * result is the same on every run. zmesh-agent has the same rule.
 */
function radio_max_power(hw, ch) {
	const n = +ch || 0;
	let max = 0;
	for (let f in hw.freqs) {
		const p = int((f.max_tx_power || 0) / 100);
		if (p > 0 && (n > 0 ? freq_chan(f.freq) == n : (!max || p < max)))
			max = p;
	}
	return max;
}

/* Off by schedule. 5G carries the wireless backhaul, it stays on then */
let quiet = {};
try { quiet = json(readfile(getenv('ZMESH_SCHED_JSON') || '/var/run/zmesh/sched.json')) || {}; } catch (e) {}
const wireless_backhaul = (g.backhaul_policy in [ 'auto', 'wireless' ]);

/* Radio settings of this unit from its node section; what is not set goes back */
function apply_radio(r, ov) {
	const dev = r.name;
	const val = (o) => trim('' + (ov?.[`band_${r.band}_${o}`] ?? ''));
	let ch = val('channel'), ht = val('htmode');
	const txp = val('txpower'), lvl = val('power_level');
	const hw = (length(ch) || length(ht) || length(lvl)) ? radio_hw(r) : null;

	if (ht == 'auto')
		ht = '';
	const wait = (length(ch) || length(ht)) && radio_cfg_waits(r, hw, ch, ht);
	if (wait) {
		warn(`sync-local-wifi: ${dev} (${r.band}): channels or modes not known yet; channel and width wait\n`);
		waiting = true;
	} else if (length(ch) || length(ht)) {
		const why = radio_cfg_error(r, hw, ch, ht);
		if (length(why)) {
			warn(`sync-local-wifi: ${dev} (${r.band}): ${why}; channel and width not changed\n`);
			ch = ht = '';
		}
	}
	if (!wait) {
		length(ch) ? set_dev(dev, 'channel', ch) : restore_dev(dev, 'channel');
		length(ht) ? set_dev(dev, 'htmode', ht) : restore_dev(dev, 'htmode');
	}

	if (+txp > 0) {
		set_dev(dev, 'txpower', int(+txp));
	} else if (lvl == 'high') {
		set_dev(dev, 'txpower', null);
	} else if (lvl == 'middle' || lvl == 'low') {
		const max = radio_max_power(hw, uci.get('wireless', dev, 'channel'));
		if (max > 0) {
			const p = max - ((lvl == 'low') ? 12 : 6);
			set_dev(dev, 'txpower', (p > 1) ? p : 1);
		} else {
			/* No nl80211 data: what was written before stays */
			warn(`sync-local-wifi: ${dev} (${r.band}): power limit not known, level '${lvl}' not applied\n`);
			waiting = waiting || !length(hw.freqs);
		}
	} else {
		restore_dev(dev, 'txpower');
	}
	/* Off for this unit, for the whole mesh, or by schedule */
	const sched = !!quiet.all && (r.band == '2g' || !wireless_backhaul);
	(val('disabled') == '1' || sched || g[`band_${base_band(r.band)}_disabled`] == '1') ?
		set_dev(dev, 'disabled', '1') : restore_dev(dev, 'disabled');
	if (sched != (uci.get('wireless', dev, 'zmesh_sched_off') != null)) {
		sched ? uci.set('wireless', dev, 'zmesh_sched_off', '1') : uci.delete('wireless', dev, 'zmesh_sched_off');
		marked = true;
	}

	/* 100 ms is the default of the profile and of hostapd: leave the option alone */
	const bi = +val('beacon_int') || +(g.beacon_interval || 0);
	(bi >= 40 && bi <= 1000 && (bi != 100 || +val('beacon_int') > 0)) ?
		set_dev(dev, 'beacon_int', int(bi)) : restore_dev(dev, 'beacon_int');
}

function list_eq(a, b) {
	const aa = (type(a) == 'array') ? a : (a ? [ a ] : []);
	const bb = (type(b) == 'array') ? b : (b ? [ b ] : []);
	if (length(aa) != length(bb))
		return false;
	for (let i = 0; i < length(aa); i++) {
		if ('' + aa[i] !== '' + bb[i])
			return false;
	}
	return true;
}

function set_list_if_diff(sec, opt, arr) {
	const cur = uci.get('wireless', sec, opt);
	if (!list_eq(cur, arr)) {
		save_orig(sec, opt);
		uci.set('wireless', sec, opt, arr);
		changed = true;
	}
}

/*
 * Security of a guest, IoT or additional AP: null when it cannot be had as
 * asked (a key hostapd would refuse). The caller then leaves the AP out, it is
 * never opened instead.
 */
function extra_sec(e, k) {
	const n = length(k);
	if (e == 'none')
		return { enc: 'none', key: '' };
	if (!(e in [ 'psk2', 'psk-mixed', 'psk2+ccmp', 'sae', 'sae-mixed' ]))
		return null;
	if ((n >= 8 && n <= 63) || (n == 64 && match(k, /^[0-9a-fA-F]+$/)))
		return { enc: e, key: k };
	return null;
}

/* Guest and IoT: no key is open by choice */
function key_sec(k) {
	return extra_sec(length(k) ? 'psk2' : 'none', k);
}

/*
 * M5-T1: Resolve tri-state roam_11r ('auto' | '0' | '1') via live zmeshd
 * ft_runtime.json, falling back to persisted roam_cluster_state.json at boot.
 */
function resolve_effective_11r(raw_mode) {
	const m = lc(trim('' + (raw_mode ?? 'auto')));
	if (m == '0' || m == 'false' || m == 'off')
		return false;
	if (m == '1' || m == 'true' || m == 'on')
		return true;

	const rt_path = getenv('ZMESH_FT_RUNTIME_JSON') || '/var/run/zmesh/ft_runtime.json';
	const rt_txt = readfile(rt_path);
	if (rt_txt) {
		try {
			const rt = json(rt_txt);
			if (type(rt) == 'object' && ('effective_11r' in rt))
				return !!rt.effective_11r;
		} catch (e) {}
	}

	const st_path = getenv('ZMESH_CLUSTER_STATE_JSON') || '/etc/zmesh/roam_cluster_state.json';
	const st_txt = readfile(st_path);
	if (st_txt) {
		try {
			const st = json(st_txt);
			if (type(st) == 'object') {
				if (st.had_hetero_nodes === true || st.last_effective_11r === false)
					return false;
			}
		} catch (e) {}
	}
	return true;
}

/*
 * With stock ZTE slaves on 802.11r zmeshd uses their mobility domain, which
 * cannot be changed on them. Its state files say so; the persisted one is for
 * the start, before zmeshd runs.
 */
function resolve_mdid(raw_mdid, raw_mode) {
	const m = lc(trim('' + (raw_mode ?? 'auto')));
	if (m != '1' && m != 'true' && m != 'on')
		return normalize_mdid_hex4(raw_mdid);

	for (let p in [ getenv('ZMESH_FT_RUNTIME_JSON') || '/var/run/zmesh/ft_runtime.json',
			getenv('ZMESH_CLUSTER_STATE_JSON') || '/etc/zmesh/roam_cluster_state.json' ]) {
		const txt = readfile(p);
		if (!txt)
			continue;
		try {
			const st = json(txt);
			if (type(st) == 'object')
				return normalize_mdid_hex4((st.zte_ft === true && st.mdid) ? st.mdid : raw_mdid);
		} catch (e) {}
	}
	return normalize_mdid_hex4(raw_mdid);
}

/* Dual-band unification (smart_connect): off unless set, as in zmesh.config */
const smart_connect = (g.smart_connect == '1');
const sfx = g.essid_suffix || '-5G';
const hidden = (g.hidden == '1') ? '1' : '0';
const r11k = (g.roam_11k != '0') ? '1' : '0';
const r11v = (g.roam_11v != '0') ? '1' : '0';
const r11r = resolve_effective_11r(g.roam_11r);
const mdom = resolve_mdid(g.mobility_domain, g.roam_11r);
const acl_mode = trim('' + (g.acl_mode || 'disabled'));
const raw_acl = g.acl_mac;
const acl_list = (type(raw_acl) == 'array') ? raw_acl : (raw_acl ? [ raw_acl ] : []);
const acl_on = (acl_mode == 'allow' || acl_mode == 'deny') && length(acl_list) > 0;

let guest_en = (g.guest_enabled == '1' && length(trim('' + (g.guest_ssid || ''))) > 0);
const guest_ssid = trim('' + (g.guest_ssid || 'ZMesh-Guest'));
const guest_key = trim('' + (g.guest_key || g.guest_passphrase || ''));
const iot_en = (g.iot_enabled == '1' && length(trim('' + (g.iot_ssid || ''))) > 0);
const iot_ssid = trim('' + (g.iot_ssid || 'ZMesh-IoT'));
const iot_key = trim('' + (g.iot_key || g.iot_passphrase || ''));

/* No router, no guest network: in the home LAN a guest would reach everything */
const guest_wan = guest_en ? guest_wan_zone() : null;
if (guest_en && !guest_wan) {
	warn('sync-local-wifi: this unit does not route to a WAN, guest Wi-Fi not started\n');
	guest_en = false;
}
/* A key hostapd would refuse: no AP, no network either */
if (guest_en && !key_sec(guest_key))
	guest_en = false;
if (guest_en && !guest_net_up(guest_wan)) {
	warn('sync-local-wifi: no free address range, guest Wi-Fi not started\n');
	guest_en = false;
}

/* Cut s to at most max bytes, not inside a UTF-8 sequence */
function utf8_cut(s, max) {
	if (length(s) <= max)
		return s;
	let n = (max > 0) ? max : 0;
	while (n > 0 && (ord(s, n) & 0xc0) == 0x80)
		n--;
	return substr(s, 0, n);
}

/*
 * Per-band values while dual-band unification is off: the rule zmeshd
 * applies to what it sends the agents (split_band_resolve), so every node
 * runs the same SSID per band.
 *   5G (every 5G radio): ssid_5g, else ssid cut to fit + essid_suffix;
 *       key_5g / encryption_5g, else the 2.4G ones.
 *   second 5G / 6G radio: ssid_5gh with key_5gh / encryption_5gh, each else
 *       the 5G value; no ssid_5gh: the 5G values. Agents give ssid_5gh to
 *       their 6G radios only: a second 5G radio is not told apart in 1905.
 */
const opt_s = (v) => trim('' + (v ?? ''));
const band5 = {
	ssid: length(opt_s(g.ssid_5g)) ? opt_s(g.ssid_5g) :
		(utf8_cut(ssid, 32 - length(sfx)) + sfx),
	enc: length(opt_s(g.encryption_5g)) ? opt_s(g.encryption_5g) : enc_raw,
	key: opt_s(g.passphrase_5g) || opt_s(g.key_5g) || key
};
const band_hi = length(opt_s(g.ssid_5gh)) ? {
	ssid: opt_s(g.ssid_5gh),
	enc: length(opt_s(g.encryption_5gh)) ? opt_s(g.encryption_5gh) : band5.enc,
	key: opt_s(g.passphrase_5gh) || opt_s(g.key_5gh) || band5.key
} : band5;

/* Additional networks of the Quick Setup page */
const extra_bss = [];
uci.foreach('zmesh', 'bss', (s) => {
	const name = trim('' + (s.ssid ?? ''));
	if (s.enabled != '0' && length(name) && length(extra_bss) < 4)
		push(extra_bss, {
			band: (s.band in [ '2g', '5g' ]) ? s.band : 'both',
			ssid: name,
			enc: s.encryption || 'psk2',
			key: '' + (s.key || s.passphrase || ''),
			hidden: (s.hidden == '1') ? '1' : '0',
			isolate: (s.isolate == '1') ? '1' : '0'
		});
});

/* MAC list from the time as an agent (zmesh-agent), the user's own one back */
uci.foreach('wireless', 'wifi-iface', (s) => {
	if (s.zmesh_acl == null)
		return;
	const sn = s['.name'];
	for (let opt in [ 'macfilter', 'maclist' ]) {
		if (s[`zmesh_acl_${opt}`] != null) {
			uci.set('wireless', sn, opt, s[`zmesh_acl_${opt}`]);
			uci.delete('wireless', sn, `zmesh_acl_${opt}`);
		} else {
			uci.delete('wireless', sn, opt);
		}
	}
	uci.delete('wireless', sn, 'zmesh_acl');
	changed = true;
});

const all_ifaces = [];
uci.foreach('wireless', 'wifi-iface', (s) => {
	push(all_ifaces, s);
});

/* Profile values and roaming options onto the user's AP @psec */
function take_over(psec, t_ssid, sec_cfg) {
	set_if_diff(psec, 'ssid', t_ssid);
	set_if_diff(psec, 'encryption', sec_cfg.enc);
	if (sec_cfg.enc == 'none')
		del_if_set(psec, 'key');
	else
		set_if_diff(psec, 'key', sec_cfg.key);
	set_if_diff(psec, 'hidden', hidden);
	set_if_diff(psec, 'ieee80211k', r11k);
	set_if_diff(psec, 'bss_transition', r11v);
	set_if_diff(psec, 'wnm_sleep_mode', r11v);

	if (r11r && sec_cfg.enc != 'none' && length(sec_cfg.key) >= 8) {
		const is_sae = (sec_cfg.enc == 'sae' || sec_cfg.enc == 'sae-mixed');
		set_if_diff(psec, 'ieee80211r', '1');
		set_if_diff(psec, 'mobility_domain', mdom);
		set_if_diff(psec, 'ft_over_ds', '0');
		if (is_sae) {
			const kh_key = derive_ft_kh_key(sec_cfg.key, mdom, t_ssid);
			set_if_diff(psec, 'ft_psk_generate_local', '0');
			set_list_if_diff(psec, 'r0kh', [ `ff:ff:ff:ff:ff:ff,*,${kh_key}` ]);
			set_list_if_diff(psec, 'r1kh', [ `00:00:00:00:00:00,00:00:00:00:00:00,${kh_key}` ]);
		} else {
			set_if_diff(psec, 'ft_psk_generate_local', '1');
			del_if_set(psec, 'r0kh');
			del_if_set(psec, 'r1kh');
		}
	} else {
		set_if_diff(psec, 'ieee80211r', '0');
		del_if_set(psec, 'ft_psk_generate_local');
		del_if_set(psec, 'r0kh');
		del_if_set(psec, 'r1kh');
	}

	if (acl_on) {
		set_if_diff(psec, 'macfilter', acl_mode);
		set_list_if_diff(psec, 'maclist', acl_list);
	} else {
		/* Mesh ACL off: the user's own MAC filter stays (back if we set ours) */
		restore_opt(psec, 'macfilter');
		restore_opt(psec, 'maclist');
	}
}

const keep_extra = {};

/* Guest, IoT or additional AP on radio @dev; @sec null: not possible as asked */
function put_extra_ap(sn, dev, opts, sec) {
	if (!sec)
		return;
	keep_extra[sn] = true;
	if (!uci.get('wireless', sn)) {
		uci.set('wireless', sn, 'wifi-iface');
		changed = true;
	}
	set_if_diff(sn, 'device', dev);
	set_if_diff(sn, 'mode', 'ap');
	for (let k, v in opts)
		set_if_diff(sn, k, v);
	set_if_diff(sn, 'encryption', sec.enc);
	if (sec.enc == 'none')
		del_if_set(sn, 'key');
	else
		set_if_diff(sn, 'key', sec.key);
	set_if_diff(sn, 'disabled', (quiet.guest && index(sn, 'zmesh_guest_') == 0) ? '1' : '0');
	if (acl_on) {
		set_if_diff(sn, 'macfilter', acl_mode);
		set_list_if_diff(sn, 'maclist', acl_list);
	} else {
		del_if_set(sn, 'macfilter');
		del_if_set(sn, 'maclist');
	}
	/* Old printers and cameras fail on the Wi-Fi 6/7 parts of the beacon */
	if (g.wifi5_compat == '1' && index(sn, 'zmesh_guest_') != 0)
		set_list_if_diff(sn, 'hostapd_bss_options', [ 'disable_11ax=1', 'disable_11be=1' ]);
	else
		del_if_set(sn, 'hostapd_bss_options');
}

for (let r in radios) {
	const dev = r.name;
	const band = r.band;

	/* Without the MAC the node section is not known: keep what is set */
	if (length(local_mac) >= 12)
		apply_radio(r, local_ov);

	/* The user's own LAN AP on this radio (none: radio left as it is) */
	const primary = primary_ap(dev, all_ifaces);

	if (primary) {
		const psec = primary['.name'];
		let t_ssid = ssid;
		let t_enc = enc_raw;
		let t_key = key;
		if (!smart_connect && band != '2g') {
			const bc = (band == '5g') ? band5 : band_hi;
			t_ssid = bc.ssid;
			t_enc = bc.enc;
			t_key = bc.key;
		}
		const ov_ssid = local_ov ? trim('' + (local_ov.ssid_override || '')) : '';
		if (length(ov_ssid) > 0)
			t_ssid = ov_ssid;
		const sec_cfg = normalize_sec(t_enc, t_key, band);
		if (!sec_cfg)
			warn(`sync-local-wifi: ${band} profile security '${t_enc}' or its key cannot be applied as asked; '${psec}' left as it is\n`);
		else
			take_over(psec, t_ssid, sec_cfg);
	}

	if (guest_en && (band == '2g' || band == '5g'))
		put_extra_ap(`zmesh_guest_${dev}`, dev, {
			network: GUEST_NET, ssid: guest_ssid, isolate: '1'
		}, key_sec(guest_key));
	if (iot_en && band == '2g')
		put_extra_ap(`zmesh_iot_${dev}`, dev, {
			network: 'lan', ssid: iot_ssid
		}, key_sec(iot_key));
	for (let i, b in extra_bss)
		if (band == b.band || (b.band == 'both' && (band == '2g' || band == '5g')))
			put_extra_ap(`zmesh_bss_${i + 1}_${dev}`, dev, {
				network: 'lan', ssid: b.ssid, hidden: b.hidden, isolate: b.isolate
			}, extra_sec(b.enc, b.key));
}

for (let s in all_ifaces) {
	const sn = s['.name'] || '';
	if (extra_section(sn) && !keep_extra[sn]) {
		uci.delete('wireless', sn);
		changed = true;
	}
}

if (changed || marked)
	uci.commit('wireless');
if (waiting) {
	/* At boot this can run before anything else has made the directory */
	mkdir(dirname(WAIT_FILE), 0700);
	writefile(WAIT_FILE, '');
} else {
	unlink(WAIT_FILE);
}
if (changed)
	reload_wifi();
if (!guest_en)
	guest_net_down();
exit(0);
