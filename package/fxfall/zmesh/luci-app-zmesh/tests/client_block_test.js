// A client on the blacklist that a node still lists must not look blocked, and
// the client dialog names the nodes that do not enforce the list.
// Run: node package/fxfall/zmesh/luci-app-zmesh/tests/client_block_test.js
'use strict';
const assert = require('assert');
const fs = require('fs');
const path = require('path');

const E = (tag, attrs, children) => ({ tag, attrs, children });
let shown;
const env = {
	E, _: s => s, L: { resolveDefault: p => p }, baseclass: { extend: o => o },
	ui: { showModal(t, body) { shown = body; }, hideModal() {}, createHandlerFn: (c, f) => f },
	rpc: { declare: () => () => Promise.resolve({ ok: true }) },
	form: { JSONMap: function() {
		return { section: () => ({ option: () => ({ value() {} }) }), render: () => Promise.resolve('') };
	} },
	uci: {}, request: {}, dom: {}, poll: {}, fs: {}, document: {}, window: {}
};
const src = fs.readFileSync(path.join(__dirname, '..', 'htdocs/luci-static/resources/zmesh/api.js'), 'utf8');
const api = new Function(...Object.keys(env), src)(...Object.values(env));
const text = x => Array.isArray(x) ? x.map(text).join(' ') : (x && x.tag) ? text(x.children) : String(x ?? '');

const node = (alias, block, online) => ({ node_id: alias, alias, role: 'agent', online, capabilities: { block } });
const nodes = [ node('good', true, true), node('bad', false, true), node('gone', false, false), node('unknown', undefined, true) ];

(async () => {
	assert.deepStrictEqual(api.noBlockNodes(nodes), [ 'bad' ]);
	const pills = (conn_type, blocked) => text(api.renderClientBandPills({ conn_type, blocked, band: '5G' }));
	assert(pills('wifi', true).includes('Wi-Fi blocked, but still connected'));
	assert(!pills('wired', true).includes('still connected') && pills('wired', true).includes('Wi-Fi blocked'));
	assert(!pills('wifi', false).includes('blocked'));

	const dialog = async (list, conn_type) => {
		shown = null;
		await api.openClientActionModal({ mac: '02:00:00:00:00:01', conn_type }, nodes[0], list);
		return text(shown);
	};
	assert((await dialog(nodes, 'wifi')).includes('cannot keep a blocked client out: bad'));
	assert(!(await dialog([ nodes[0] ], 'wifi')).includes('cannot keep'));
	assert(!(await dialog(nodes, 'wired')).includes('cannot keep'));
	console.log('PASS client on the blacklist');
})().catch(e => { console.error(e); process.exit(1); });
