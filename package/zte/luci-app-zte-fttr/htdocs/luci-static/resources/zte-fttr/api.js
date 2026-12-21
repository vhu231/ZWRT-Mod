'use strict';
'require baseclass';
'require rpc';
'require ui';

var SVG_NS = 'http://www.w3.org/2000/svg';
var CSS_ID = 'zfttr-css-v1';

var callGetDashboard = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'get_dashboard',
	expect: { '': {} }
});

var callSetGlobal = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'set_global',
	params: ['payload'],
	expect: { '': {} }
});

var callSetLoid = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'set_loid',
	params: ['payload'],
	expect: { '': {} }
});

var callSetReceiver = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'set_receiver',
	params: ['payload'],
	expect: { '': {} }
});

var callGetMgmtLeases = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'get_mgmt_leases',
	expect: { '': {} }
});

var callSetMgmt = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'set_mgmt',
	params: ['payload'],
	expect: { '': {} }
});

var callSaveOnu = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'save_onu',
	params: ['payload'],
	expect: { '': {} }
});

var callDeleteOnu = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'delete_onu',
	params: ['payload'],
	expect: { '': {} }
});

var callOltAction = rpc.declare({
	object: 'luci.zte_fttr',
	method: 'olt_action',
	params: ['payload'],
	expect: { '': {} }
});

function ensureCss() {
	if (typeof document === 'undefined' || document.getElementById(CSS_ID))
		return;
	var link = document.createElement('link');
	link.id = CSS_ID;
	link.rel = 'stylesheet';
	link.href = L.resource('zte-fttr/zte-fttr.css') + '?v=1.0.1';
	document.head.appendChild(link);
}

function svgEl(tag, attrs, children) {
	var el = document.createElementNS(SVG_NS, tag);
	if (attrs) {
		Object.keys(attrs).forEach(function(k) {
			if (attrs[k] !== null && attrs[k] !== undefined)
				el.setAttribute(k, String(attrs[k]));
		});
	}
	(children || []).forEach(function(c) {
		if (typeof c === 'string')
			el.appendChild(document.createTextNode(c));
		else if (c)
			el.appendChild(c);
	});
	return el;
}

function validDbm(v) {
	if (v === null || v === undefined || v === '')
		return false;
	var n = Number(v);
	return isFinite(n) && n > -39.5;
}

function fmtDbm(v) {
	return validDbm(v) ? (Number(v).toFixed(2) + ' dBm') : '--';
}

function rxPowerStatus(v) {
	if (!validDbm(v))
		return { tone: 'muted', text: '无光' };
	var n = Number(v);
	if (n > -6.0)
		return { tone: 'err', text: '过载' };
	if (n > -8.0)
		return { tone: 'warn', text: '偏强' };
	if (n >= -25.0)
		return { tone: 'ok', text: '健康' };
	if (n >= -28.0)
		return { tone: 'warn', text: '弱光' };
	return { tone: 'err', text: '严重弱光' };
}

function fmtPonMode(mode) {
	var m = String(mode || 'gpon').toLowerCase();
	if (m === 'xgpon') return 'XG-PON';
	if (m === 'xgspon') return 'XGS-PON';
	if (m === '10gepon_sym') return '10G-EPON 对称';
	if (m === '10gepon_asym') return '10G-EPON 非对称';
	if (m === 'epon') return 'EPON';
	return 'GPON';
}

function fmtUptime(sec) {
	var s = Math.floor(Number(sec) || 0);
	if (s <= 0) return '--';
	var d = Math.floor(s / 86400);
	var h = Math.floor((s % 86400) / 3600);
	var m = Math.floor((s % 3600) / 60);
	var r = s % 60;
	if (d > 0) return d + '天 ' + h + '时 ' + m + '分';
	if (h > 0) return h + '时 ' + m + '分';
	if (m > 0) return m + '分 ' + r + '秒';
	return r + '秒';
}

function fmtOnuState(st, blocked) {
	if (blocked || st === 'ROGUE_ISOLATED')
		return { tone: 'err', text: '已隔离' };
	var s = String(st || 'OFFLINE').toUpperCase();
	if (s === 'OMCI_SYNCED' || s === 'ONLINE' || s === 'O5')
		return { tone: 'ok', text: '在线就绪' };
	if (s === 'RANGED' || s === 'OMCI_INIT' || s === 'SYNCING')
		return { tone: 'warn', text: '配置同步中' };
	if (s === 'DISCOVERED' || s === 'RANGING')
		return { tone: 'warn', text: '测距注册中' };
	return { tone: 'muted', text: '离线' };
}

function fmtBytes(n) {
	var v = Number(n);
	if (!isFinite(v) || v <= 0) return '0 B';
	var u = ['B', 'KiB', 'MiB', 'GiB', 'TiB'], i = 0;
	while (v >= 1024 && i < u.length - 1) { v /= 1024; i++; }
	return (i === 0 ? v.toFixed(0) : v.toFixed(2)) + ' ' + u[i];
}

function opticalStroke(dbm, online, blocked) {
	if (!online || blocked) return 'var(--zfttr-err)';
	if (!validDbm(dbm)) return 'var(--zfttr-accent)';
	var n = Number(dbm);
	if (n > -6.0) return 'var(--zfttr-err)';
	if (n > -8.0) return 'var(--zfttr-warn)';
	if (n >= -25.0) return 'var(--zfttr-ok)';
	if (n >= -28.0) return 'var(--zfttr-warn)';
	return 'var(--zfttr-err)';
}

function pad2(n) {
	return (n < 10 ? '0' : '') + n;
}

/* Wall clock of a reboot-guard trip (seconds since the epoch), or '--' */
function fmtTripTime(sec) {
	if (!sec || sec <= 0)
		return '--';
	var d = new Date(sec * 1000);
	return d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate()) +
		' ' + pad2(d.getHours()) + ':' + pad2(d.getMinutes());
}

/* "in a row / all · last" text of the hardware upstream reboot guard */
function hwGuardTrips(olt) {
	var total = olt.hw_upstream_trips_total || 0;
	if (!total)
		return '无';
	return '连续 ' + (olt.hw_upstream_trips || 0) + ' 次 / 累计 ' + total + ' 次 · 最近 ' +
		fmtTripTime(olt.hw_upstream_last_trip);
}

/* What the held banner says about the next automatic try */
function hwGuardHeldText(olt) {
	var head = '连续 ' + (olt.hw_upstream_trips || 0) + ' 次在开启后 3 分钟内异常重启（累计 ' +
		(olt.hw_upstream_trips_total || 0) + ' 次，最近一次 ' + fmtTripTime(olt.hw_upstream_last_trip) +
		'），已自动暂停以防循环重启。';
	var left = olt.hw_upstream_retry_in;
	if (left == null || left < 0)
		return head + '自动重试次数已用完，确认链路稳定后请在「从光猫准入与业务」点击“保存并应用”重新启用。';
	if (left === 0)
		return head + '本次开机已稳定运行满 10 分钟，正在自动重试。';
	return head + '本次开机稳定运行满 10 分钟后会自动重试一次（约 ' + Math.ceil(left / 60) +
		' 分钟后）；也可在「从光猫准入与业务」点击“保存并应用”立即重新启用。';
}

function pill(tone, text) {
	return E('span', { 'class': 'zfttr-pill zfttr-pill-' + tone }, [ String(text == null ? '' : text) ]);
}

/* Marker for levels zte-fttrd corrected from dBuW (30 dB high); raw levels in the tooltip */
function opticalFixMark(o) {
	if (!o || !o.onu_optical_fixed)
		return '';
	return E('span', {
		'class': 'zfttr-pill zfttr-pill-warn',
		'style': 'margin-left:5px;cursor:help;',
		'title': '该光猫按 1 µW 基准上报光功率（偏高 30 dB），已自动纠正。原始上报：收光 ' +
			fmtDbm(o.onu_rx_raw_dbm) + ' / 发光 ' + fmtDbm(o.onu_tx_raw_dbm)
	}, '已纠偏');
}

function upstreamWavelength(mode) {
	var m = String(mode || 'gpon').toLowerCase();
	if (m === 'xgpon' || m === 'xgspon' || m === '10gepon_sym')
		return '1270/1577nm';
	if (m === '10gepon_asym')
		return '1310/1577nm';
	return '1310/1490nm';
}

/* End-to-End SVG Topology: [运营商/上级 FTTR OLT] ==上行 PON==> [本机网关] ==下行 FTTR==> [ODN 分光器] ==> [从光猫 #0..#15] */
function renderTopologySvg(data, selectedSn, onSelectOnu) {
	var up = data.upstream_pon || {};
	var slave = data.fttr_slave || {};
	var cfg = data.config || {};
	var olt = data.olt || {};
	var onus = Array.isArray(data.onus) ? data.onus : [];
	var rows = Math.max(1, onus.length);
	var height = Math.max(250, rows * 76 + 60);
	var midY = Math.round(height / 2);

	var svg = svgEl('svg', {
		'class': 'zfttr-topo-svg',
		'viewBox': '0 0 980 ' + height
	});

	/* 1. Upstream OLT -> Local Gateway */
	var upColor = up.online ? 'var(--zfttr-ok)' : 'var(--zfttr-warn)';
	var isSlave = !!slave.enabled;
	var isRelay = isSlave && cfg.enabled === true;
	var upStateLabel = up.online ? (String(up.mode || '').toLowerCase().indexOf('epon') >= 0 ? '在线' : 'O5') : (up.state || '离线');
	svg.appendChild(svgEl('line', {
		x1: 165, y1: midY, x2: 270, y2: midY,
		stroke: upColor, 'stroke-width': 3,
		'stroke-dasharray': up.online ? null : '6,4'
	}));
	svg.appendChild(svgEl('text', {
		x: 217, y: midY - 10, 'text-anchor': 'middle',
		fill: 'var(--zfttr-muted)', 'font-size': 11
	}, [ fmtPonMode(up.mode) + ' ' + upStateLabel ]));
	svg.appendChild(svgEl('text', {
		x: 217, y: midY + 16, 'text-anchor': 'middle',
		fill: 'var(--zfttr-text)', 'font-size': 10.5
	}, [ 'RX ' + fmtDbm(up.rx_dbm) ]));

	/* Upstream OLT Box */
	var upTitle = isSlave ? '上级 FTTR 主光猫' : '运营商局端 OLT';
	var upSub = isSlave ? (slave.joined ? '已桥接上级光网' : '等待光纤接入') : (up.wan_up ? ('WAN: ' + (up.wan_ip || '已拨通')) : '上联光纤接入');
	var upWaveTxt = upstreamWavelength(up.mode) + (up.chip ? (' · ' + up.chip) : '');
	svg.appendChild(svgEl('g', {}, [
		svgEl('rect', {
			x: 20, y: midY - 34, width: 145, height: 68, rx: 10,
			fill: 'var(--zfttr-surface)', stroke: upColor, 'stroke-width': 1.8
		}),
		svgEl('text', { x: 92, y: midY - 10, 'text-anchor': 'middle', fill: 'var(--zfttr-text)', 'font-size': 12.5, 'font-weight': 700 }, [ upTitle ]),
		svgEl('text', { x: 92, y: midY + 8, 'text-anchor': 'middle', fill: 'var(--zfttr-muted)', 'font-size': 11 }, [ upSub ]),
		svgEl('text', { x: 92, y: midY + 24, 'text-anchor': 'middle', fill: 'var(--zfttr-muted)', 'font-size': 10.5 }, [ upWaveTxt ])
	]));

	/* 2. Local Gateway Box */
	var oltColor = olt.laser_on ? 'var(--zfttr-accent)' : 'var(--zfttr-muted)';
	var roleTag = isRelay ? '（级联中继）' : (isSlave ? '（从光猫）' : '');
	var hwFwdTxt = olt.hw_upstream === 'on' ? 'NPU 硬件转发' : (olt.hw_upstream === 'held' ? '重启保护暂停' : (cfg.enabled ? '软转模式' : '下行已关'));
	svg.appendChild(svgEl('g', {}, [
		svgEl('rect', {
			x: 270, y: midY - 44, width: 205, height: 88, rx: 12,
			fill: 'var(--zfttr-surface)', stroke: oltColor, 'stroke-width': 2.2
		}),
		svgEl('text', { x: 372, y: midY - 20, 'text-anchor': 'middle', fill: 'var(--zfttr-text)', 'font-size': 12.5, 'font-weight': 700 }, [ (data.board_model || 'FTTR 网关') + roleTag ]),
		svgEl('text', { x: 372, y: midY - 2, 'text-anchor': 'middle', fill: 'var(--zfttr-accent)', 'font-size': 11, 'font-weight': 600 }, [ '下行伴随 OLT (fttr0)' ]),
		svgEl('text', { x: 372, y: midY + 15, 'text-anchor': 'middle', fill: 'var(--zfttr-muted)', 'font-size': 11 }, [ '1490nm TX: ' + fmtDbm(olt.tx_dbm) ]),
		svgEl('text', { x: 372, y: midY + 31, 'text-anchor': 'middle', fill: 'var(--zfttr-muted)', 'font-size': 10.5 }, [ hwFwdTxt + ' | 在线 ' + (olt.online_count || 0) + ' 台' ])
	]));

	/* Trunk Fiber Master -> Optical Splitter (ODN) */
	svg.appendChild(svgEl('line', {
		x1: 475, y1: midY, x2: 565, y2: midY,
		stroke: oltColor, 'stroke-width': 3,
		'stroke-dasharray': olt.laser_on ? null : '5,4'
	}));
	svg.appendChild(svgEl('g', {}, [
		svgEl('circle', { cx: 595, cy: midY, r: 28, fill: 'var(--zfttr-surface)', stroke: oltColor, 'stroke-width': 1.8 }),
		svgEl('text', { x: 595, y: midY - 3, 'text-anchor': 'middle', fill: 'var(--zfttr-text)', 'font-size': 11, 'font-weight': 700 }, [ 'ODN' ]),
		svgEl('text', { x: 595, y: midY + 12, 'text-anchor': 'middle', fill: 'var(--zfttr-muted)', 'font-size': 10 }, [ '分光器' ])
	]));

	/* 3. Sub-ONU Nodes */
	if (onus.length === 0) {
		svg.appendChild(svgEl('line', {
			x1: 623, y1: midY, x2: 730, y2: midY,
			stroke: 'var(--zfttr-border-strong)', 'stroke-width': 2, 'stroke-dasharray': '5,5'
		}));
		svg.appendChild(svgEl('rect', {
			x: 730, y: midY - 30, width: 225, height: 60, rx: 10,
			fill: 'var(--zfttr-surface)', stroke: 'var(--zfttr-border-strong)', 'stroke-dasharray': '5,5'
		}));
		svg.appendChild(svgEl('text', {
			x: 842, y: midY + 4, 'text-anchor': 'middle', fill: 'var(--zfttr-muted)', 'font-size': 12
		}, [ olt.laser_on ? '等待 FTTR 从光猫接入测距...' : '下行激光器已关闭' ]));
		return svg;
	}

	onus.forEach(function(o, idx) {
		var cy = Math.round(46 + idx * ((height - 92) / Math.max(1, onus.length - 1)));
		if (onus.length === 1) cy = midY;
		var stroke = opticalStroke(o.onu_rx_dbm !== null ? o.onu_rx_dbm : o.olt_rx_dbm, o.online, o.blocked);
		var isSel = selectedSn && selectedSn === o.sn;

		var pathD = 'M 623 ' + midY + ' C 675 ' + midY + ', 675 ' + cy + ', 725 ' + cy;
		svg.appendChild(svgEl('path', {
			d: pathD, fill: 'none', stroke: stroke, 'stroke-width': isSel ? 3 : 2,
			'stroke-dasharray': o.online ? null : '5,4'
		}));

		var distTxt = (o.online && o.distance_m > 0) ? (o.distance_m.toFixed(1) + 'm | ') : '';
		if (o.online && o.us_rate === '2.488G')
			distTxt = '2.5G对称 | ' + distTxt;
		var pwrTxt = o.online ? (distTxt + fmtDbm(o.onu_rx_dbm !== null ? o.onu_rx_dbm : o.olt_rx_dbm)) : (o.blocked ? '已隔离' : '离线');
		var g = svgEl('g', { 'class': 'zfttr-node-box' }, [
			svgEl('rect', {
				x: 725, y: cy - 28, width: 235, height: 56, rx: 9,
				fill: 'var(--zfttr-surface)', stroke: stroke,
				'stroke-width': isSel ? 2.8 : 1.8
			}),
			svgEl('text', { x: 738, y: cy - 7, fill: 'var(--zfttr-text)', 'font-size': 12.5, 'font-weight': 700 },
				[ (o.onu_id >= 0 ? ('#' + o.onu_id + ' ') : '') + (o.alias || o.sn) ]),
			svgEl('text', { x: 738, y: cy + 12, fill: 'var(--zfttr-muted)', 'font-size': 11 },
				[ (o.model || 'ONU') + ' · ' + pwrTxt ])
		]);
		if (typeof onSelectOnu === 'function') {
			g.addEventListener('click', function() { onSelectOnu(o); });
		}
		svg.appendChild(g);
	});

	return svg;
}

function confirmModal(title, message, confirmLabel, onConfirm, onCancel) {
	var errEl = E('div', { 'class': 'alert-message danger', 'style': 'display:none;margin-bottom:10px;' });
	var cancelBtn = E('button', {
		'type': 'button',
		'class': 'btn zfttr-btn',
		'click': function() {
			if (typeof onCancel === 'function')
				onCancel();
			else
				ui.hideModal();
		}
	}, '取消');
	var okBtn = E('button', {
		'type': 'button',
		'class': 'btn zfttr-btn zfttr-btn-danger',
		'click': function() {
			errEl.style.display = 'none';
			okBtn.disabled = true;
			cancelBtn.disabled = true;
			var ret;
			try {
				ret = (typeof onConfirm === 'function') ? onConfirm() : null;
			} catch (e) {
				okBtn.disabled = false;
				cancelBtn.disabled = false;
				errEl.textContent = (e && e.message) ? e.message : String(e);
				errEl.style.display = '';
				return;
			}
			Promise.resolve(ret).then(function(res) {
				if (res && res.ok === false) {
					okBtn.disabled = false;
					cancelBtn.disabled = false;
					errEl.textContent = res.error || '操作失败';
					errEl.style.display = '';
					return;
				}
				ui.hideModal();
			}).catch(function(err) {
				okBtn.disabled = false;
				cancelBtn.disabled = false;
				errEl.textContent = (err && err.message) ? err.message : String(err);
				errEl.style.display = '';
			});
		}
	}, confirmLabel || '确认');

	ui.showModal(title || '操作确认', [
		E('div', { 'class': 'zfttr-modal' }, [
			errEl,
			E('p', { 'style': 'margin:0 0 14px;white-space:pre-line;line-height:1.55;' }, message || ''),
			E('div', { 'class': 'zfttr-actions button-row', 'style': 'justify-content:flex-end;margin-top:14px;' }, [
				cancelBtn,
				okBtn
			])
		])
	], 'cbi-modal');
}

return baseclass.extend({
	ensureCss: ensureCss,
	getDashboard: callGetDashboard,
	setGlobal: callSetGlobal,
	setLoid: callSetLoid,
	setReceiver: callSetReceiver,
	getMgmtLeases: callGetMgmtLeases,
	setMgmt: callSetMgmt,
	saveOnu: callSaveOnu,
	deleteOnu: callDeleteOnu,
	oltAction: callOltAction,
	validDbm: validDbm,
	fmtDbm: fmtDbm,
	rxPowerStatus: rxPowerStatus,
	fmtPonMode: fmtPonMode,
	fmtUptime: fmtUptime,
	fmtOnuState: fmtOnuState,
	fmtBytes: fmtBytes,
	pill: pill,
	opticalFixMark: opticalFixMark,
	fmtTripTime: fmtTripTime,
	hwGuardTrips: hwGuardTrips,
	hwGuardHeldText: hwGuardHeldText,
	confirmModal: confirmModal,
	renderTopologySvg: renderTopologySvg
});
