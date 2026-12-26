'use strict';
'require baseclass';

/*
 * Shared presentation helpers for the zte-sqm view modules.
 * Kept in one module so the main view, wizard, audit and drill panels
 * cannot drift apart on formatting or queue metadata.
 */

var QUEUE_META = [
	{ q: 0, name: 'Q0 · 控制与实时通话', short: '控制/通话', color: '#ef4444' },
	{ q: 1, name: 'Q1 · 游戏对战与会议', short: '游戏/会议', color: '#f97316' },
	{ q: 2, name: 'Q2 · 即时社交通讯',   short: '社交通讯', color: '#eab308' },
	{ q: 3, name: 'Q3 · 直播与优先网页', short: '直播/网页', color: '#10b981' },
	{ q: 4, name: 'Q4 · 影音流媒与常规', short: '影音流媒', color: '#06b6d4' },
	{ q: 5, name: 'Q5 · 长视频缓冲流',   short: '视频缓冲', color: '#3b82f6' },
	{ q: 6, name: 'Q6 · 云盘与高速下载', short: '高速下载', color: '#6366f1' },
	{ q: 7, name: 'Q7 · BT/P2P 后台让路', short: 'P2P后台', color: '#94a3b8' }
];

var WEIGHT_PRESETS = [
	{ id: 'smart',   label: '智能均衡推荐', weights: [245760, 65536, 65536, 16384, 16384, 16384, 4096, 1536] },
	{ id: 'esports', label: '电竞超低延迟', weights: [262143, 131072, 65536, 16384, 16384, 8192, 3072, 1536] },
	{ id: 'stream',  label: '直播影音优先', weights: [196608, 65536, 49152, 32768, 32768, 24576, 4096, 1536] },
	{ id: 'equal',   label: '八队列均分',   weights: [16384,  16384, 16384, 16384, 16384, 16384, 16384, 16384] }
];

function matchWeightPreset(weightsArr, strictMaskOrBool) {
	if (!Array.isArray(weightsArr) || weightsArr.length < 8)
		return null;
	var sMask = (typeof strictMaskOrBool === 'number') ? (strictMaskOrBool & 0xff) : (strictMaskOrBool ? 1 : 0);
	for (var i = 0; i < WEIGHT_PRESETS.length; i++) {
		var pr = WEIGHT_PRESETS[i];
		var ok = true;
		for (var q = 0; q < 8; q++) {
			if ((sMask & (1 << q)) !== 0)
				continue;
			if (Number(weightsArr[q]) !== Number(pr.weights[q])) {
				ok = false;
				break;
			}
		}
		if (ok)
			return pr.id;
	}
	return null;
}

function fmtBytes(b) {
	var n = Number(b) || 0;
	if (n >= 1073741824) return (n / 1073741824).toFixed(2) + ' GB';
	if (n >= 1048576)    return (n / 1048576).toFixed(1) + ' MB';
	if (n >= 1024)       return (n / 1024).toFixed(1) + ' KB';
	return n + ' B';
}

function fmtKbps(kbps) {
	var k = Number(kbps) || 0;
	if (k <= 0) return _('Unlimited');
	if (k >= 1000000) return (k / 1000000).toFixed(2) + ' Gbps';
	if (k >= 1000)    return (k / 1000).toFixed(k % 1000 === 0 ? 0 : 1) + ' Mbps';
	return Math.round(k) + ' kbps';
}

function fmtLiveRateKbps(kbps) {
	var k = Number(kbps) || 0;
	if (k <= 0) return '0 kbps';
	if (k >= 1000000) return (k / 1000000).toFixed(2) + ' Gbps';
	if (k >= 1000)    return (k / 1000).toFixed(1) + ' Mbps';
	return Math.round(k) + ' kbps';
}

function fmtCompactNum(n) {
	var v = Number(n) || 0;
	if (v >= 1000000) return (v / 1000000).toFixed(1) + 'M';
	if (v >= 1000)    return (v / 1000).toFixed(1) + 'K';
	return String(v);
}

function localTodayYmd() {
	var d = new Date();
	var pad = function(x) { return (x < 10 ? '0' : '') + x; };
	return d.getFullYear() + '-' + pad(d.getMonth() + 1) + '-' + pad(d.getDate());
}

function describeOafDb(cfg) {
	var present = !!cfg.oaf_db_present;
	var valid = present && (cfg.oaf_db_valid !== false);
	var enabled = cfg.oaf_db_enabled !== false;
	var ver = Number(cfg.oaf_db_ver) || 0;
	var size = Number(cfg.oaf_db_size) || 0;
	var apps = Number(cfg.oaf_db_apps) || 0;
	var domains = Number(cfg.oaf_db_domains) || 0;
	var sigs = Number(cfg.oaf_db_sigs) || 0;
	var rules = domains + sigs;
	var hasIcons = !!(valid && cfg.oaf_db_icons === true);
	var iconBytes = Number(cfg.oaf_db_icon_bytes) || 0;
	var iconNote = hasIcons ? (' · 含图标包' + (iconBytes ? (' (' + fmtBytes(iconBytes) + ')') : '')) : '';
	var verLabel = ver ? ('ZOAF v' + ver) : 'ZOAF';
	var info = {
		present: present,
		valid: valid,
		enabled: enabled,
		ver: ver,
		size: size,
		apps: apps,
		domains: domains,
		sigs: sigs,
		rules: rules,
		hasIcons: hasIcons,
		iconBytes: iconBytes
	};

	if (!present) {
		info.pillCls = 'zsqm-pill-off';
		info.boxCls = '';
		info.tagCls = 'zsqm-tag-neutral';
		info.tagText = '未安装';
		info.shortText = 'oaf.db · 未安装';
		info.kpiText = 'oaf.db 未安装';
		info.detailText = '未检测到外部编译规则库 /etc/sqm-npu/oaf.db；可点击「上传 oaf.db」导入 ZOAF v2/v3 规则包（v3 可含应用图标包），或在下方编写 custom_oaf.cfg。';
	} else if (!valid) {
		info.pillCls = 'zsqm-pill-warn';
		info.boxCls = 'is-err';
		info.tagCls = 'zsqm-tag-err';
		info.tagText = '校验失败';
		info.shortText = 'oaf.db · 格式异常';
		info.kpiText = 'oaf.db 校验失败 (' + fmtBytes(size) + ')';
		info.detailText = '文件存在（' + fmtBytes(size) + '），但 ZOAF 头部或 CRC32 校验未通过，请重新上传合法 oaf.db 或点击移除。';
	} else if (!enabled) {
		info.pillCls = 'zsqm-pill-warn';
		info.boxCls = 'is-warn';
		info.tagCls = 'zsqm-tag-warn';
		info.tagText = verLabel + ' · 已禁用';
		info.shortText = 'oaf.db · 已禁用 (' + fmtBytes(size) + ')';
		info.kpiText = 'oaf.db 已禁用 · ' + fmtBytes(size);
		info.detailText = verLabel + ' · ' + fmtBytes(size) + ' · ' + apps + ' 应用 / ' + domains + ' 域名 / ' + sigs + ' 特征' + iconNote + '（已在高级参数中关闭加载）。';
	} else {
		info.pillCls = 'zsqm-pill-ok';
		info.boxCls = 'is-ok';
		info.tagCls = 'zsqm-tag-ok';
		info.tagText = verLabel + ' · 已就绪';
		info.shortText = 'oaf.db · ' + (apps ? (apps + ' 应用') : (rules + ' 规则')) + ' (' + fmtBytes(size) + ')';
		info.kpiText = 'oaf.db ' + verLabel + ' · ' + fmtBytes(size) + ' (' + apps + ' 应用/' + rules + ' 规则)';
		info.detailText = verLabel + ' · 体积 ' + fmtBytes(size) + ' · 收录 ' + apps + ' 款应用 · ' + domains + ' 条域名规则 · ' + sigs + ' 条七层特征' + iconNote + '（升级保留）。';
	}
	return info;
}

function fmtClock(ts) {
	var d = new Date(Number(ts) || 0);
	if (isNaN(d.getTime())) return '—';
	function p2(n) { return (n < 10 ? '0' : '') + n; }
	return p2(d.getHours()) + ':' + p2(d.getMinutes()) + ':' + p2(d.getSeconds());
}

function fmtDateTimeShort(ts) {
	var d = new Date(Number(ts) || 0);
	if (isNaN(d.getTime())) return '—';
	function p2(n) { return (n < 10 ? '0' : '') + n; }
	return p2(d.getMonth() + 1) + '-' + p2(d.getDate()) + ' ' + p2(d.getHours()) + ':' + p2(d.getMinutes()) + ':' + p2(d.getSeconds());
}

return baseclass.extend({
	fmtClock: fmtClock,
	fmtDateTimeShort: fmtDateTimeShort,
	QUEUE_META: QUEUE_META,
	WEIGHT_PRESETS: WEIGHT_PRESETS,
	matchWeightPreset: matchWeightPreset,
	fmtBytes: fmtBytes,
	fmtKbps: fmtKbps,
	fmtLiveRateKbps: fmtLiveRateKbps,
	fmtCompactNum: fmtCompactNum,
	localTodayYmd: localTodayYmd,
	describeOafDb: describeOafDb
});
