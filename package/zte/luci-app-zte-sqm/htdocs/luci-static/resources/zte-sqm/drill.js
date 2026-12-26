'use strict';
'require baseclass';
'require uci';
'require ui';
'require zte-sqm.common as common';

/*
 * Exercise (drill) capture / compare / replay panel.
 * Snapshots live in browser localStorage only; the device configuration
 * is never changed by a capture.
 */

var fmtBytes = common.fmtBytes;
var fmtKbps = common.fmtKbps;
var fmtLiveRateKbps = common.fmtLiveRateKbps;
var WEIGHT_PRESETS = common.WEIGHT_PRESETS;
var QUEUE_META = common.QUEUE_META;
var matchWeightPreset = common.matchWeightPreset;
var localTodayYmd = common.localTodayYmd;
var fmtClock = common.fmtClock;
var fmtDateTimeShort = common.fmtDateTimeShort;

/*
 * Drill (exercise) snapshots: capture the live state a few times while
 * different traffic scenarios run, then compare the captures side by
 * side and replay a captured weight set.  Records stay in the browser
 * (localStorage) and can be exported/imported as JSON so an exercise
 * can be reproduced on another workstation.  Capturing never touches
 * the device configuration.
 */
var DRILL_STORAGE_KEY = 'zte-sqm-drill-snapshots-v1';
var DRILL_MAX_SNAPS = 12;
var DRILL_COMPARE_MAX = 3;
var DRILL_SCENES = [
	{ id: 'baseline', label: '日常轻载基线', tag: 'zsqm-tag-neutral', hint: '网页/办公等常规流量，作为对照基线' },
	{ id: 'gaming', label: '游戏低延迟', tag: 'zsqm-tag-info', hint: '小包实时流量，重点看 RTT 与 Q0/Q1 权重' },
	{ id: 'download', label: '大文件下载', tag: 'zsqm-tag-purple', hint: '持续大流，重点看 Q6/Q7 是否被压制' },
	{ id: 'stress', label: '高载拥塞', tag: 'zsqm-tag-warn', hint: '接近链路上限，观察排队、丢包与 Autorate' },
	{ id: 'custom', label: '自定义场景', tag: 'zsqm-tag-teal', hint: '按实际演练填写备注' }
];

function drillSceneMeta(id) {
	for (var i = 0; i < DRILL_SCENES.length; i++)
		if (DRILL_SCENES[i].id === id) return DRILL_SCENES[i];
	return DRILL_SCENES[0];
}

function drillSceneLabel(id) {
	return drillSceneMeta(id).label;
}

function drillLoadSnaps() {
	try {
		if (typeof localStorage === 'undefined') return [];
		var raw = localStorage.getItem(DRILL_STORAGE_KEY);
		if (!raw) return [];
		var arr = JSON.parse(raw);
		if (!Array.isArray(arr)) return [];
		return arr.filter(function(s) {
			return s && typeof s === 'object' && s.id && s.ts && s.data && typeof s.data === 'object';
		}).slice(-DRILL_MAX_SNAPS);
	} catch (e) {
		return [];
	}
}

function drillSaveSnaps(snaps) {
	try {
		if (typeof localStorage === 'undefined') return false;
		localStorage.setItem(DRILL_STORAGE_KEY, JSON.stringify(snaps || []));
		return true;
	} catch (e) {
		return false;
	}
}

function drillNormalizeWeights(raw) {
	var out = [];
	var arr = Array.isArray(raw) ? raw : String(raw == null ? '' : raw).trim().split(/[\s,]+/);
	for (var i = 0; i < 8; i++) {
		var n = parseInt(arr[i], 10);
		out.push(isFinite(n) && n >= 0 ? n : 16384);
	}
	return out;
}

var methods = {
	/* ---------------- Drill (exercise) capture / replay ---------------- */

	drillStatusMeta: function(d) {
		d = d || {};
		if (d.available === false)
			return { text: 'NPU 不可用', tag: 'zsqm-tag-err', hint: 'sqm-npu-ctl 报告 NPU QoS 控制不可用' };
		if (!d.enabled)
			return { text: '已停用', tag: 'zsqm-tag-neutral', hint: 'SQM 未启用：八队列 4096 B 均匀直通' };
		if (d.queue_split)
			return { text: '运行中 · 队列已划分', tag: 'zsqm-tag-ok', hint: 'OAF 规则已生效，Q0–Q7 按权重调度' };
		if (d.profile === 'balanced')
			return { text: '运行中 · 均衡直通', tag: 'zsqm-tag-info', hint: '均衡直通模式：规则库保留但不参与队列划分' };
		return { text: '运行中 · 均匀队列', tag: 'zsqm-tag-warn', hint: '已启用但未加载 OAF 规则，队列仍均匀 4096 B' };
	},

	drillWeightLabel: function(d) {
		var ws = drillNormalizeWeights(d && d.weights);
		var pid = matchWeightPreset(ws, Number(d && d.strict_mask) || 0);
		for (var i = 0; i < WEIGHT_PRESETS.length; i++)
			if (WEIGHT_PRESETS[i].id === pid) return WEIGHT_PRESETS[i].label;
		return '自定义权重';
	},

	drillTopQueue: function(d) {
		var total = Number(d && d.qtotal) || 0;
		if (total <= 0) return null;
		var best = -1, bestBytes = 0;
		for (var i = 0; i < 8; i++) {
			var b = Number((d.qbytes || [])[i]) || 0;
			if (b > bestBytes) { bestBytes = b; best = i; }
		}
		if (best < 0) return null;
		return { q: best, pct: (bestBytes * 100) / total };
	},

	drillQueueSummary: function(d) {
		var total = Number(d && d.qtotal) || 0;
		if (total <= 0) return '暂无累计流量';
		var parts = [];
		for (var i = 0; i < 8; i++) {
			var b = Number((d.qbytes || [])[i]) || 0;
			if (b > 0) parts.push({ q: i, pct: (b * 100) / total });
		}
		parts.sort(function(a, b) { return b.pct - a.pct; });
		var out = parts.slice(0, 2).map(function(p) { return 'Q' + p.q + ' ' + p.pct.toFixed(0) + '%'; });
		if (parts.length > 2) {
			var rest = 0;
			for (var j = 2; j < parts.length; j++) rest += parts[j].pct;
			out.push('其他 ' + rest.toFixed(0) + '%');
		}
		return out.join(' · ');
	},

	drillQueueTooltip: function(d) {
		var total = Number(d && d.qtotal) || 0;
		var lines = ['Q0–Q7 累计队列字节（合计 ' + fmtBytes(total) + '）：'];
		for (var i = 0; i < 8; i++) {
			var b = Number((d.qbytes || [])[i]) || 0;
			var meta = QUEUE_META[i] || { name: 'Q' + i };
			lines.push(meta.name + '：' + fmtBytes(b) + (total > 0 ? (' (' + (b * 100 / total).toFixed(1) + '%)') : ''));
		}
		return lines.join('\n');
	},

	drillQueueBar: function(d) {
		var total = Number(d && d.qtotal) || 0;
		var segs = [];
		for (var i = 0; i < 8; i++) {
			var b = Number((d.qbytes || [])[i]) || 0;
			if (total <= 0 || b <= 0) continue;
			var col = (QUEUE_META[i] && QUEUE_META[i].color) || '#64748b';
			segs.push(E('span', { 'style': 'width:' + ((b * 100) / total).toFixed(2) + '%;background:' + col + ';' }));
		}
		return E('div', { 'class': 'zsqm-miniq', 'role': 'img', 'aria-label': 'Q0–Q7 流量构成：' + this.drillQueueSummary(d), 'title': this.drillQueueTooltip(d) }, segs);
	},

	drillSignedKbps: function(diffKbps) {
		var n = Number(diffKbps) || 0;
		if (!n) return '0';
		return (n > 0 ? '+' : '-') + fmtKbps(Math.abs(n));
	},

	buildDrillData: function() {
		var st = this.lastStatus || {};
		var cfg = st.config || {};
		var ar = st.autorate || {};
		var qs = Array.isArray(st.queues) ? st.queues : [];
		var rates = this.resolveShaperRates(st);
		var qB = [], qF = [], liveW = [];
		for (var i = 0; i < 8; i++) {
			var q = qs[i] || {};
			qB.push(Number(q.bytes) || 0);
			qF.push(Number(q.flows) || 0);
			liveW.push(Number(q.weight) || 4096);
		}
		var totalQ = 0;
		for (var j = 0; j < qB.length; j++) totalQ += qB[j];
		var weights = drillNormalizeWeights(
			Array.isArray(cfg.uci_weights) ? cfg.uci_weights
				: (uci.get('sqm-npu', 'wan', 'wan_weights') || ''));
		var strictMask = (cfg.strict_mask != null ? Number(cfg.strict_mask) : (cfg.strict_q0 ? 1 : 0)) || 0;
		var enabled = (st.experimental_sqm === 'Y') || !!cfg.enabled;
		var up = Number(uci.get('sqm-npu', 'wan', 'upload')) || 0;
		var down = Number(uci.get('sqm-npu', 'wan', 'download')) || 0;
		return {
			v: 1,
			available: st.available !== false,
			enabled: !!enabled,
			profile: String(cfg.profile || uci.get('sqm-npu', 'wan', 'profile') || 'smart'),
			queue_split: !!(enabled && cfg.queue_split),
			strict_mask: strictMask,
			weights: weights,
			live_weights: liveW,
			up_kbps: up,
			down_kbps: down,
			run_ul_kbps: Number(rates.ul) || 0,
			run_dl_kbps: Number(rates.dl) || 0,
			wan_phys: String(cfg.wan_phys || ''),
			qbytes: qB,
			qflows: qF,
			qtotal: totalQ,
			autorate_running: !!ar.running,
			autorate_rtt_ms: Number(ar.rtt_ms) || 0,
			autorate_delta_ms: Number(ar.delta_ms) || 0,
			autorate_state: String(ar.state || ''),
			oaf_rules: (Number(cfg.domain_rules) || 0) + (Number(cfg.sig_rules) || 0),
			oaf_present: !!cfg.oaf_db_present,
			cap_buckets: Number(cfg.cap_buckets) || 0,
			cap_buckets_max: Number(cfg.cap_buckets_max) || 0,
			host_limits: Array.isArray(st.host_limits) ? st.host_limits.length : 0,
			app_limits: Array.isArray(st.app_limits) ? st.app_limits.length : 0,
			flow_caps: Array.isArray(st.flow_caps) ? st.flow_caps.length : 0,
			policy_gen: Number(cfg.policy_gen) || 0
		};
	},

	resolveDrillSelection: function() {
		var snaps = (this.drillSnaps || []).slice().sort(function(a, b) { return (Number(a.ts) || 0) - (Number(b.ts) || 0); });
		var sel = (this.drillSelected || []).filter(function(id) {
			return snaps.some(function(s) { return s.id === id; });
		});
		if (!this.drillSelectionInit) {
			if (snaps.length)
				sel = snaps.slice(-Math.min(2, snaps.length)).map(function(s) { return s.id; });
			this.drillSelectionInit = true;
		}
		this.drillSelected = sel;
		return sel;
	},

	captureDrillSnapshot: function() {
		var self = this;
		var st = self.lastStatus || {};
		if (!st || typeof st !== 'object' || !Object.keys(st).length) {
			self.setFeedback('warn', '无法捕获：尚未读取到设备状态', '请先点击「刷新当前」，等待状态读取成功后重试。');
			self.refreshActiveView(true);
			return;
		}
		var scene = (self.drillForm && self.drillForm.scene) || 'baseline';
		if (drillSceneMeta(scene).id !== scene) scene = 'baseline';
		var note = String((self.drillForm && self.drillForm.note) || '').trim();
		var snaps = (self.drillSnaps || []).slice();
		var fallbackName = '演习 #' + (snaps.length + 1);
		var snap = {
			id: 's' + Date.now().toString(36) + Math.random().toString(36).slice(2, 6).toLowerCase(),
			ts: Date.now(),
			scene: scene,
			name: note ? note.slice(0, 48) : fallbackName,
			data: self.buildDrillData()
		};
		snaps.push(snap);
		var dropped = 0;
		if (snaps.length > DRILL_MAX_SNAPS) {
			dropped = snaps.length - DRILL_MAX_SNAPS;
			snaps = snaps.slice(snaps.length - DRILL_MAX_SNAPS);
		}
		self.drillSnaps = snaps;
		var stored = drillSaveSnaps(snaps);
		var sel = (self.drillSelected || []).filter(function(id) {
			return snaps.some(function(s) { return s.id === id; });
		});
		if (sel.indexOf(snap.id) < 0) sel.push(snap.id);
		while (sel.length > DRILL_COMPARE_MAX) sel.shift();
		self.drillSelected = sel;
		self.drillSelectionInit = true;
		self.drillForm = { scene: scene, note: '' };
		if (stored) {
			self.setFeedback('ok', '已捕获演习快照：' + snap.name,
				'场景：' + drillSceneLabel(scene) + ' · 已选中用于对比' + (dropped ? (' · 超出上限，最早的 ' + dropped + ' 条已移除') : ''));
		} else {
			self.setFeedback('warn', '快照已捕获（仅本次会话有效）', '浏览器本地存储不可用，刷新页面后记录会丢失；可改用「导出 JSON」保存。');
		}
		self.refreshActiveView(true);
	},

	toggleDrillSelect: function(id) {
		var self = this;
		var snaps = self.drillSnaps || [];
		var sel = (self.drillSelected || []).slice();
		var idx = sel.indexOf(id);
		if (idx >= 0) {
			sel.splice(idx, 1);
		} else {
			if (sel.length >= DRILL_COMPARE_MAX) {
				self.setFeedback('warn', '最多同时对比 ' + DRILL_COMPARE_MAX + ' 条快照', '先取消勾选一条，再选择新的快照。');
				self.refreshActiveView(true);
				return;
			}
			sel.push(id);
		}
		self.drillSelected = sel.filter(function(x) {
			return snaps.some(function(s) { return s.id === x; });
		});
		self.drillSelectionInit = true;
		self.refreshActiveView(true);
	},

	deleteDrillSnapshot: function(id) {
		var snaps = (this.drillSnaps || []).filter(function(s) { return s.id !== id; });
		this.drillSnaps = snaps;
		this.drillSelected = (this.drillSelected || []).filter(function(x) { return x !== id; });
		if (!this.drillSelected.length)
			this.drillSelectionInit = false;
		drillSaveSnaps(snaps);
		this.setFeedback('info', '已删除 1 条演习快照', '其余 ' + snaps.length + ' 条仍保存在本浏览器。');
		this.refreshActiveView(true);
	},

	confirmDeleteDrillSnapshot: function(snap) {
		var self = this;
		ui.showModal('删除演习快照', [
			E('div', { 'class': 'zsqm-modal-body' }, [
				E('p', { 'style': 'margin:0;' }, '删除快照「' + snap.name + '」（' + fmtDateTimeShort(snap.ts) + ' · ' + drillSceneLabel(snap.scene) + '）？'),
				E('div', { 'class': 'zsqm-muted', 'style': 'margin:0;' }, '仅删除本浏览器中的记录，不影响设备当前配置。')
			]),
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, [
				E('button', { 'type': 'button', 'class': 'btn cbi-button', 'click': ui.hideModal }, _('Cancel')),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-remove',
					'click': function() {
						ui.hideModal();
						self.deleteDrillSnapshot(snap.id);
					}
				}, '删除')
			])
		], 'cbi-modal', 'zsqm-modal');
	},

	confirmClearDrillSnaps: function() {
		var self = this;
		var snaps = self.drillSnaps || [];
		if (!snaps.length) {
			self.setFeedback('info', '当前没有可清空的快照', '');
			self.refreshActiveView(true);
			return;
		}
		ui.showModal('清空演习快照', [
			E('div', { 'class': 'zsqm-modal-body' }, [
				E('p', { 'style': 'margin:0;' }, '将删除本浏览器保存的全部 ' + snaps.length + ' 条演习快照。'),
				E('div', { 'class': 'zsqm-muted', 'style': 'margin:0;' }, '此操作不可撤销；如需保留，请先点击「导出 JSON」。不会影响设备当前配置。')
			]),
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, [
				E('button', { 'type': 'button', 'class': 'btn cbi-button', 'click': ui.hideModal }, _('Cancel')),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-remove',
					'click': function() {
						ui.hideModal();
						self.drillSnaps = [];
						self.drillSelected = [];
						self.drillSelectionInit = false;
						drillSaveSnaps([]);
						self.setFeedback('info', '已清空全部演习快照', '');
						self.refreshActiveView(true);
					}
				}, '清空全部')
			])
		], 'cbi-modal', 'zsqm-modal');
	},

	confirmReplayDrillWeights: function(snap) {
		var self = this;
		if (!snap || !snap.data) return;
		var ws = drillNormalizeWeights(snap.data.weights);
		var cfg = (self.lastStatus && self.lastStatus.config) || {};
		var cur = drillNormalizeWeights(Array.isArray(cfg.uci_weights)
			? cfg.uci_weights : (uci.get('sqm-npu', 'wan', 'wan_weights') || ''));
		var same = ws.every(function(v, i) { return Number(v) === Number(cur[i]); });
		if (same) {
			self.setFeedback('info', '该快照的队列权重与当前配置一致', '无需复现。');
			self.refreshActiveView(true);
			return;
		}
		var splitLive = !!cfg.queue_split;
		ui.showModal('复现演习权重', [
			E('div', { 'class': 'zsqm-modal-body' }, [
				E('p', { 'style': 'margin:0;' }, '将把快照「' + snap.name + '」的 Q0–Q7 队列权重写入当前配置并下发给 NPU。'),
				E('p', { 'class': 'zsqm-muted', 'style': 'margin:0;' }, '仅恢复队列权重（写入 sqm-npu.wan.wan_weights），不会修改启用状态、上下行限速、OAF 规则或时段策略。'),
				E('div', { 'class': 'zsqm-subpanel', 'style': 'font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;font-size:12px;line-height:1.6;' },
					'Q0–Q7: ' + ws.join(' ')),
				E('div', { 'class': 'zsqm-muted', 'style': 'margin:0;' },
					splitLive ? '当前队列划分已生效，权重会立即热生效。' : '当前队列未划分，权重会保存并在队列划分生效时自动应用。')
			]),
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, [
				E('button', { 'type': 'button', 'class': 'btn cbi-button', 'click': ui.hideModal }, _('Cancel')),
				E('button', {
					'type': 'button',
					'class': 'btn cbi-button cbi-button-action',
					'click': function() {
						ui.hideModal();
						self.weightDraft = ws.slice();
						self.refreshActiveView(true);
						self.applyWeightsHot(ws);
					}
				}, '应用权重')
			])
		], 'cbi-modal', 'zsqm-modal');
	},

	exportDrillSnaps: function() {
		var self = this;
		var snaps = self.drillSnaps || [];
		if (!snaps.length) {
			self.setFeedback('warn', '没有可导出的快照', '先捕获至少一次演习状态。');
			self.refreshActiveView(true);
			return;
		}
		var payload = {
			app: 'zte-sqm-drill',
			version: 1,
			exported_at: new Date().toISOString(),
			snapshots: snaps
		};
		try {
			var blob = new Blob([JSON.stringify(payload, null, 2)], { type: 'application/json' });
			var url = URL.createObjectURL(blob);
			var a = document.createElement('a');
			a.href = url;
			a.download = 'zte-sqm-drill-' + localTodayYmd() + '-' + fmtClock(Date.now()).replace(/:/g, '') + '.json';
			document.body.appendChild(a);
			a.click();
			document.body.removeChild(a);
			setTimeout(function() { try { URL.revokeObjectURL(url); } catch (e) {} }, 1000);
			self.setFeedback('ok', '已导出 ' + snaps.length + ' 条演习快照', '文件名：' + a.download + '（仅含队列/限速/规则等指标摘要）');
		} catch (e) {
			self.setFeedback('danger', '导出失败', (e && e.message) ? e.message : String(e));
		}
		self.refreshActiveView(true);
	},

	importDrillFile: function(file) {
		var self = this;
		if (!file) return;
		var reader = new FileReader();
		reader.onload = function() {
			var parsed;
			try {
				parsed = JSON.parse(String(reader.result || ''));
			} catch (e) {
				self.setFeedback('danger', '导入失败：不是有效的 JSON 文件', (e && e.message) ? e.message : String(e));
				self.refreshActiveView(true);
				return;
			}
			var incoming = Array.isArray(parsed) ? parsed : (parsed && Array.isArray(parsed.snapshots) ? parsed.snapshots : null);
			if (!incoming) {
				self.setFeedback('danger', '导入失败：文件缺少 snapshots 数组', '请使用本页「导出 JSON」生成的格式。');
				self.refreshActiveView(true);
				return;
			}
			var existing = (self.drillSnaps || []).slice();
			var added = 0, replaced = 0, skipped = 0;
			incoming.forEach(function(raw) {
				if (!raw || typeof raw !== 'object' || !raw.data || typeof raw.data !== 'object' || !raw.ts) {
					skipped++;
					return;
				}
				var id = raw.id ? String(raw.id) : ('s' + Date.now().toString(36) + Math.random().toString(36).slice(2, 6).toLowerCase());
				var scene = (raw.scene && drillSceneMeta(raw.scene).id === raw.scene) ? raw.scene : 'custom';
				var item = {
					id: id,
					ts: Number(raw.ts) || Date.now(),
					scene: scene,
					name: String(raw.name || '导入快照').slice(0, 48),
					data: raw.data
				};
				var existingIdx = -1;
				for (var i = 0; i < existing.length; i++) {
					if (existing[i].id === id) { existingIdx = i; break; }
				}
				if (existingIdx >= 0) {
					existing[existingIdx] = item;
					replaced++;
				} else {
					existing.push(item);
					added++;
				}
			});
			existing.sort(function(a, b) { return (Number(a.ts) || 0) - (Number(b.ts) || 0); });
			var trimmed = 0;
			if (existing.length > DRILL_MAX_SNAPS) {
				trimmed = existing.length - DRILL_MAX_SNAPS;
				existing = existing.slice(existing.length - DRILL_MAX_SNAPS);
			}
			self.drillSnaps = existing;
			self.drillSelected = [];
			self.drillSelectionInit = false;
			var stored = drillSaveSnaps(existing);
			var details = [];
			if (replaced) details.push('覆盖 ' + replaced + ' 条同 ID 快照');
			if (skipped) details.push('跳过 ' + skipped + ' 条无效条目');
			if (trimmed) details.push('超出上限移除最早 ' + trimmed + ' 条');
			if (!stored) details.push('浏览器本地存储不可用，刷新后不会保留');
			if (added || replaced) {
				self.setFeedback('ok', '已导入演习快照：新增 ' + added + ' 条' + (replaced ? ('，覆盖 ' + replaced + ' 条') : ''),
					details.join(' · '));
			} else {
				self.setFeedback('warn', '没有导入任何快照', details.join(' · ') || '文件内容为空或格式不受支持。');
			}
			self.refreshActiveView(true);
		};
		reader.onerror = function() {
			self.setFeedback('danger', '导入失败：无法读取文件', '');
			self.refreshActiveView(true);
		};
		reader.readAsText(file);
	},

	renderDrillPanel: function() {
		var self = this;
		var snaps = (this.drillSnaps || []).slice().sort(function(a, b) { return (Number(a.ts) || 0) - (Number(b.ts) || 0); });
		this.resolveDrillSelection();
		var selIds = this.drillSelected || [];
		var selSnaps = snaps.filter(function(s) { return selIds.indexOf(s.id) >= 0; });
		var cur = {
			id: 'current',
			ts: Date.now(),
			scene: 'current',
			name: '当前实时',
			data: this.buildDrillData()
		};
		var columns = selSnaps.map(function(s) {
			return { kind: 'snap', ref: s, data: s.data, ts: s.ts, name: s.name, scene: s.scene };
		});
		columns.push({ kind: 'current', data: cur.data, ts: cur.ts, name: '当前实时', scene: 'current' });

		var baseline = null, latest = null;
		if (selSnaps.length >= 2) {
			baseline = selSnaps[0].data;
			latest = selSnaps[selSnaps.length - 1].data;
		} else if (selSnaps.length === 1) {
			baseline = selSnaps[0].data;
			latest = cur.data;
		}

		var rows = [
			{
				label: '运行状态',
				hint: '队列划分需同时满足：已启用、智能优先、已加载 OAF 规则。',
				cell: function(d) {
					var m = self.drillStatusMeta(d);
					return { main: m.text, tag: m.tag, title: m.hint };
				},
				delta: function(a, b) {
					var ma = self.drillStatusMeta(a), mb = self.drillStatusMeta(b);
					if (ma.text === mb.text) return null;
					var good = (mb.tag === 'zsqm-tag-ok' && ma.tag !== 'zsqm-tag-ok');
					var bad = (ma.tag === 'zsqm-tag-ok' && mb.tag !== 'zsqm-tag-ok');
					return { text: '状态变更', cls: good ? 'is-good' : (bad ? 'is-bad' : '') };
				}
			},
			{
				label: '流量优先模式',
				hint: '智能优先：加载 OAF 规则后自动划分 Q0–Q7；均衡直通：保留规则但强制均匀 4096 B。',
				cell: function(d) {
					return {
						main: d.profile === 'balanced' ? '均衡直通' : '智能队列优先',
						sub: d.queue_split ? '队列按权重调度' : (d.enabled ? (d.profile === 'balanced' ? '强制均匀' : '等待 OAF 规则') : '未启用')
					};
				},
				delta: function(a, b) { return a.profile === b.profile ? null : { text: '模式变更', cls: '' }; }
			},
			{
				label: '上下行限速（配置）',
				hint: 'UCI 中 upload / download 的配置值（0 = 不限）；第二行为运行时实际整形速率。',
				cell: function(d) {
					var up = Number(d.up_kbps) || 0, dn = Number(d.down_kbps) || 0;
					var sub = '';
					if (d.enabled && (d.run_ul_kbps || d.run_dl_kbps)) {
						sub = '运行时 ↑ ' + fmtLiveRateKbps(d.run_ul_kbps) + ' · ↓ ' + fmtLiveRateKbps(d.run_dl_kbps);
						if (d.autorate_running) sub += ' · Autorate';
					}
					return {
						main: '↑ ' + (up > 0 ? fmtKbps(up) : '不限') + ' · ↓ ' + (dn > 0 ? fmtKbps(dn) : '不限'),
						sub: sub
					};
				},
				delta: function(a, b) {
					var parts = [];
					var du = (Number(b.up_kbps) || 0) - (Number(a.up_kbps) || 0);
					var dd = (Number(b.down_kbps) || 0) - (Number(a.down_kbps) || 0);
					if (du) parts.push('↑ ' + self.drillSignedKbps(du));
					if (dd) parts.push('↓ ' + self.drillSignedKbps(dd));
					return parts.length ? { text: parts.join(' · '), cls: '' } : null;
				}
			},
			{
				label: '队列权重',
				hint: 'Q0–Q7 DWRR 权重（配置值）；队列未划分时仅保存配置，不参与调度。悬停查看完整 8 个权重。',
				cell: function(d) {
					var ws = drillNormalizeWeights(d.weights);
					return {
						main: self.drillWeightLabel(d),
						sub: d.queue_split ? '当前已生效' : '当前未生效',
						title: 'Q0–Q7 权重：' + ws.join(' ')
					};
				},
				delta: function(a, b) {
					var wa = drillNormalizeWeights(a.weights).join(',');
					var wb = drillNormalizeWeights(b.weights).join(',');
					return wa === wb ? null : { text: '权重已变更', cls: '' };
				}
			},
			{
				label: '队列流量构成',
				hint: 'Q0–Q7 累计字节占比（按队列归类，不是瞬时队列深度）；悬停查看 8 个队列明细。',
				cell: function(d) {
					var total = Number(d.qtotal) || 0;
					return {
						main: total > 0 ? self.drillQueueSummary(d) : '暂无累计流量',
						bar: self.drillQueueBar(d),
						sub: '累计合计 ' + fmtBytes(total),
						muted: total <= 0
					};
				},
				delta: function(a, b) {
					var ta = self.drillTopQueue(a), tb = self.drillTopQueue(b);
					if (!ta && !tb) return null;
					var sa = ta ? ('Q' + ta.q + ' ' + ta.pct.toFixed(0) + '%') : '—';
					var sb = tb ? ('Q' + tb.q + ' ' + tb.pct.toFixed(0) + '%') : '—';
					if (sa === sb) return null;
					return { text: '主队列 ' + sa + ' → ' + sb, cls: '' };
				}
			},
			{
				label: '队列累计流量',
				hint: 'Q0–Q7 累计字节合计，随运行时长增长；重置计数后归零。',
				cell: function(d) {
					return { main: fmtBytes(d.qtotal), sub: d.qtotal > 0 ? '累计口径' : '尚未有流量' };
				},
				delta: function(a, b) {
					var diff = (Number(b.qtotal) || 0) - (Number(a.qtotal) || 0);
					if (!diff) return null;
					return { text: (diff > 0 ? '+' : '-') + fmtBytes(Math.abs(diff)), cls: '' };
				}
			},
			{
				label: 'Autorate RTT',
				hint: '仅自动调速运行时有值；越低越好，Δ 为相对基线的延迟增量。',
				cell: function(d) {
					if (!d.autorate_running)
						return { main: '未运行', sub: '自动调速未启用或空闲', muted: true };
					var delta = Number(d.autorate_delta_ms) || 0;
					return {
						main: (Number(d.autorate_rtt_ms) || 0).toFixed(1) + ' ms',
						sub: 'Δ ' + (delta >= 0 ? '+' : '') + delta.toFixed(1) + ' ms' + (d.autorate_state ? (' · ' + d.autorate_state) : '')
					};
				},
				delta: function(a, b) {
					if (!a.autorate_running || !b.autorate_running) return null;
					var diff = (Number(b.autorate_rtt_ms) || 0) - (Number(a.autorate_rtt_ms) || 0);
					if (Math.abs(diff) < 0.05) return null;
					return { text: (diff > 0 ? '▲ +' : '▼ ') + diff.toFixed(1) + ' ms', cls: diff > 0 ? 'is-bad' : 'is-good' };
				}
			},
			{
				label: 'OAF 规则与规则库',
				hint: '队列划分依赖 OAF 规则 > 0；规则库未安装时应用识别回退为端口/协议分类。',
				cell: function(d) {
					return {
						main: (Number(d.oaf_rules) || 0) + ' 条规则',
						sub: (d.oaf_present ? '规则库已安装' : '规则库未安装') +
							(d.enabled && d.profile !== 'balanced' && !d.queue_split && d.oaf_rules > 0 ? ' · 未参与划分' : '')
					};
				},
				delta: function(a, b) {
					var diff = (Number(b.oaf_rules) || 0) - (Number(a.oaf_rules) || 0);
					if (!diff) return null;
					return { text: (diff > 0 ? '+' : '') + diff + ' 条', cls: '' };
				}
			},
			{
				label: '硬件限速规则',
				hint: '主机限速 + 应用限速（PLCR-4K）；单流限速单独统计。',
				cell: function(d) {
					var hl = Number(d.host_limits) || 0, al = Number(d.app_limits) || 0, fl = Number(d.flow_caps) || 0;
					return {
						main: (hl + al) + ' 条主机/应用',
						sub: '主机 ' + hl + ' · 应用 ' + al + (fl ? (' · 单流 ' + fl) : '')
					};
				},
				delta: function(a, b) {
					var x = (Number(a.host_limits) || 0) + (Number(a.app_limits) || 0);
					var y = (Number(b.host_limits) || 0) + (Number(b.app_limits) || 0);
					if (x === y) return null;
					return { text: (y - x > 0 ? '+' : '') + (y - x) + ' 条', cls: '' };
				}
			},
			{
				label: '硬件流表桶占用',
				hint: 'PLCR-4K 流表桶已用 / 上限。',
				cell: function(d) {
					return { main: (Number(d.cap_buckets) || 0) + ' / ' + (Number(d.cap_buckets_max) || 0) };
				},
				delta: function(a, b) {
					var diff = (Number(b.cap_buckets) || 0) - (Number(a.cap_buckets) || 0);
					if (!diff) return null;
					return { text: (diff > 0 ? '+' : '') + diff + ' 桶', cls: '' };
				}
			}
		];

		var cellNode = function(c) {
			if (!c) return E('span', { 'class': 'zsqm-muted' }, '—');
			var kids = [];
			if (c.tag) {
				kids.push(E('span', { 'class': 'zsqm-tag ' + c.tag }, c.main));
			} else {
				kids.push(E('span', { 'class': 'zsqm-drill-cell-main' + (c.muted ? ' zsqm-muted' : '') }, c.main));
			}
			if (c.bar) kids.push(c.bar);
			if (c.sub) kids.push(E('span', { 'class': 'zsqm-drill-cell-sub' }, c.sub));
			var attrs = { 'class': 'zsqm-drill-cell' };
			if (c.title) attrs.title = c.title;
			return E('div', attrs, kids);
		};

		var fileInput = E('input', {
			'type': 'file',
			'accept': '.json,application/json',
			'style': 'display:none;',
			'change': function(ev) {
				var f = ev && ev.target && ev.target.files ? ev.target.files[0] : null;
				if (f) self.importDrillFile(f);
				if (ev && ev.target) ev.target.value = '';
			}
		});

		var toolbar = E('div', { 'class': 'zsqm-drill-toolbar' }, [
			E('label', { 'class': 'zsqm-drill-field' }, [
				E('span', {}, '演习场景'),
				E('select', {
					'class': 'cbi-input-select',
					'aria-label': '演习场景',
					'change': function(ev) { self.drillForm.scene = ev.target.value; }
				}, DRILL_SCENES.map(function(sc) {
					var attrs = { 'value': sc.id };
					if ((self.drillForm && self.drillForm.scene) === sc.id) attrs.selected = 'selected';
					return E('option', attrs, sc.label);
				}))
			]),
			E('label', { 'class': 'zsqm-drill-field zsqm-drill-grow' }, [
				E('span', {}, '备注名称（可选）'),
				E('input', {
					'type': 'text',
					'class': 'cbi-input-text',
					'maxlength': '48',
					'placeholder': '例如：游戏限速 20 Mbps 后',
					'value': (self.drillForm && self.drillForm.note) || '',
					'input': function(ev) { self.drillForm.note = ev.target.value; }
				})
			]),
			E('div', { 'class': 'zsqm-drill-actions' }, [
				E('button', {
					'type': 'button',
					'class': 'cbi-button cbi-button-add',
					'title': '把当前设备状态固化为一条快照，不修改设备配置',
					'click': function() { self.captureDrillSnapshot(); }
				}, '捕获当前快照'),
				E('button', {
					'type': 'button',
					'class': 'cbi-button',
					'title': '重新读取设备状态（本页不自动轮询，避免打断填写与勾选）',
					'click': function() { self.fetchPanelData(false); }
				}, '刷新当前'),
				E('button', {
					'type': 'button',
					'class': 'cbi-button',
					'title': '把全部快照导出为 JSON 文件，便于归档或在其他设备导入复现',
					'click': function() { self.exportDrillSnaps(); }
				}, '导出 JSON'),
				E('button', {
					'type': 'button',
					'class': 'cbi-button',
					'title': '从 JSON 文件合并快照（同 ID 覆盖）',
					'click': function() { fileInput.click(); }
				}, '导入 JSON'),
				E('button', {
					'type': 'button',
					'class': 'cbi-button cbi-button-remove',
					'title': '删除本浏览器保存的全部快照',
					'click': function() { self.confirmClearDrillSnaps(); }
				}, '清空'),
				fileInput
			])
		]);

		var snapRows = snaps.slice().reverse().map(function(s) {
			var isSel = selIds.indexOf(s.id) >= 0;
			var sm = self.drillStatusMeta(s.data);
			return E('tr', { 'data-snap-id': s.id }, [
				E('td', {}, [
					E('label', { 'class': 'zsqm-drill-pick', 'title': '加入或移出下方对比表' }, [
						E('input', {
							'type': 'checkbox',
							'checked': isSel ? 'checked' : null,
							'aria-label': '选择快照用于对比：' + s.name,
							'change': function() { self.toggleDrillSelect(s.id); }
						}),
						E('span', {}, isSel ? '已选' : '选择')
					])
				]),
				E('td', {}, [E('span', { 'class': 'zsqm-tag ' + drillSceneMeta(s.scene).tag }, drillSceneLabel(s.scene))]),
				E('td', { 'style': 'font-weight:600;word-break:break-word;' }, s.name),
				E('td', { 'style': 'white-space:nowrap;font-variant-numeric:tabular-nums;' }, fmtDateTimeShort(s.ts)),
				E('td', {}, [E('span', { 'class': 'zsqm-tag ' + sm.tag }, sm.text)]),
				E('td', { 'style': 'font-size:12px;white-space:nowrap;' },
					(Number(s.data.oaf_rules) || 0) + ' 规则 · ' + (s.data.queue_split ? '队列已划分' : (s.data.enabled ? '队列未划分' : '已停用'))),
				E('td', {}, [
					E('div', { 'class': 'zsqm-btn-row' }, [
						E('button', {
							'type': 'button',
							'class': 'cbi-button zsqm-btn-sm',
							'title': '把该快照的 Q0–Q7 权重应用到当前设备（执行前会确认）',
							'click': function() { self.confirmReplayDrillWeights(s); }
						}, '复现权重'),
						E('button', {
							'type': 'button',
							'class': 'cbi-button zsqm-btn-sm',
							'title': '删除该快照',
							'click': function() { self.confirmDeleteDrillSnapshot(s); }
						}, '删除')
					])
				])
			]);
		});

		var compareThs = [
			E('th', { 'class': 'zsqm-drill-metric' }, [
				E('span', {}, '演习指标'),
				E('span', { 'class': 'zsqm-drill-metric-hint' }, '多次演练流程：捕获 → 调整策略/负载 → 再捕获 → 在此对比')
			])
		];
		columns.forEach(function(col) {
			var meta = col.kind === 'current'
				? { tag: 'zsqm-tag-ok', label: '当前实时' }
				: { tag: drillSceneMeta(col.scene).tag, label: drillSceneLabel(col.scene) };
			compareThs.push(E('th', { 'class': 'is-snap-col' }, [
				E('div', { 'class': 'zsqm-drill-col-head' }, [
					E('span', { 'class': 'zsqm-tag ' + meta.tag }, meta.label),
					E('span', { 'class': 'zsqm-drill-col-name' }, col.kind === 'current' ? '当前设备状态' : col.name),
					E('span', { 'class': 'zsqm-drill-col-sub' }, fmtDateTimeShort(col.ts))
				])
			]));
		});
		if (baseline && latest) {
			compareThs.push(E('th', { 'style': 'min-width:140px;' }, [
				E('div', { 'class': 'zsqm-drill-col-head' }, [
					E('span', { 'class': 'zsqm-drill-col-name' }, '变化'),
					E('span', { 'class': 'zsqm-drill-col-sub' },
						selSnaps.length >= 2 ? '最新快照 − 最早快照' : '当前实时 − 该快照')
				])
			]));
		}

		var compareTrs = rows.map(function(row) {
			var tds = [
				E('td', { 'class': 'zsqm-drill-metric' }, [
					E('span', {}, row.label),
					row.hint ? E('span', { 'class': 'zsqm-drill-metric-hint' }, row.hint) : null
				].filter(function(x) { return x != null; }))
			];
			columns.forEach(function(col) {
				tds.push(E('td', {}, [cellNode(row.cell(col.data))]));
			});
			if (baseline && latest) {
				var dlt = row.delta ? row.delta(baseline, latest) : null;
				tds.push(E('td', {}, [
					dlt
						? E('span', { 'class': ('zsqm-delta ' + (dlt.cls || '')).trim() }, dlt.text)
						: E('span', { 'class': 'zsqm-muted' }, '—')
				]));
			}
			return E('tr', {}, tds);
		});

		var listCard = snaps.length
			? E('div', { 'class': 'zsqm-card', 'style': 'margin-bottom:14px;' }, [
				E('div', { 'class': 'zsqm-sec-hd' }, [
					E('div', { 'class': 'zsqm-sec-title' }, '已捕获快照（' + snaps.length + ' / ' + DRILL_MAX_SNAPS + '）'),
					E('span', { 'class': 'zsqm-muted' }, '勾选 2–' + DRILL_COMPARE_MAX + ' 条进行多次对比；未勾选时默认对比最近两次')
				]),
				E('div', { 'class': 'zsqm-drill-table-wrap' }, [
					E('table', { 'class': 'zsqm-table zsqm-drill-table' }, [
						E('thead', {}, [
							E('tr', {}, ['对比', '场景', '名称', '捕获时间', '运行状态', '规则 / 队列', '操作'].map(function(h) {
								return E('th', {}, h);
							}))
						]),
						E('tbody', {}, snapRows)
					])
				])
			])
			: E('div', { 'class': 'zsqm-card', 'style': 'margin-bottom:14px;' }, [
				E('div', { 'class': 'zsqm-drill-empty' }, [
					E('strong', {}, '还没有演习快照。'),
					E('div', {}, '复现步骤：① 在上方选择演习场景并运行对应业务流量 → ② 点击「捕获当前快照」记录基线 → ③ 调整权重/限速或更换负载后再次捕获 → ④ 在下方对比多次演习的差异，必要时点击「复现权重」。'),
					E('div', {}, '快照仅保存在本浏览器（可导出 JSON），记录队列构成、限速、权重、Autorate RTT 与规则/流表状态，不会修改设备配置。')
				])
			]);

		var compareCard = E('div', { 'class': 'zsqm-card' }, [
			E('div', { 'class': 'zsqm-sec-hd' }, [
				E('div', { 'class': 'zsqm-sec-title' },
					'多次演习对比' + (selSnaps.length ? ('（' + selSnaps.length + ' 条快照 + 当前）') : '（仅当前状态）')),
				E('span', { 'class': 'zsqm-muted' },
					selSnaps.length >= 2
						? '变化列 = 最新快照 − 最早快照；颜色仅对 RTT/状态标注优劣'
						: (selSnaps.length === 1
							? '变化列 = 当前实时 − 该快照；颜色仅对 RTT/状态标注优劣'
							: '勾选上方快照后，可对比多次演习与当前实时的差异'))
			]),
			snaps.length
				? E('div', { 'class': 'zsqm-drill-table-wrap' }, [
					E('table', { 'class': 'zsqm-table zsqm-drill-table zsqm-drill-compare' }, [
						E('thead', {}, [E('tr', {}, compareThs)]),
						E('tbody', {}, compareTrs)
					])
				])
				: E('div', { 'class': 'zsqm-muted' }, '捕获至少 1 条快照后，此处会显示与当前实时的指标对比。')
		]);

		return E('div', {}, [
			E('div', { 'class': 'zsqm-card', 'style': 'margin-bottom:14px;' }, [
				E('div', { 'class': 'zsqm-sec-hd' }, [
					E('div', { 'class': 'zsqm-sec-title' }, '演习场景捕获与回放'),
					E('span', { 'class': 'zsqm-muted' }, '快照保存在本浏览器 · 仅记录指标摘要，不修改设备配置 · 上限 ' + DRILL_MAX_SNAPS + ' 条')
				]),
				toolbar
			]),
			listCard,
			compareCard
		]);
	},
};

return baseclass.extend({ methods: methods, loadSnaps: drillLoadSnaps });
