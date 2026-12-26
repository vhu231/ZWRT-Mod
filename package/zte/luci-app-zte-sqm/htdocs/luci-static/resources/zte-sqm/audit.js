'use strict';
'require baseclass';
'require uci';
'require fs';
'require ui';

/*
 * Change-audit / rollback / alert-history panel and its label helpers.
 * Methods are mixed into the zte-sqm view prototype by the main view.
 */

var AUDIT_ACTION_META = {
	'apply':            { label: '保存并应用',       cls: 'zsqm-tag-info' },
	'set-weights':      { label: '热调队列权重',     cls: 'zsqm-tag-purple' },
	'history-rollback': { label: '回滚配置',         cls: 'zsqm-tag-warn' },
	'flow-limit':       { label: '流控硬件限速',     cls: 'zsqm-tag-teal' },
	'host-limit':       { label: '整机硬件限速',     cls: 'zsqm-tag-teal' },
	'app-limit':        { label: '应用硬件限速',     cls: 'zsqm-tag-teal' },
	'oaf-install':      { label: '安装外部规则库',   cls: 'zsqm-tag-info' },
	'oaf-reload':       { label: '重载规则库',       cls: 'zsqm-tag-info' },
	'whitelist-add':    { label: '新增白名单',       cls: 'zsqm-tag-neutral' },
	'whitelist-del':    { label: '移除白名单',       cls: 'zsqm-tag-neutral' },
	'unlearn':          { label: '清空学习缓存',     cls: 'zsqm-tag-neutral' },
	'reset-stats':      { label: '重置统计计数',     cls: 'zsqm-tag-neutral' },
	'alerts-ack':       { label: '确认告警',         cls: 'zsqm-tag-warn' },
	'mac-clear':        { label: '清空终端统计',     cls: 'zsqm-tag-neutral' },
	'hist-clear':       { label: '清空行为归档',     cls: 'zsqm-tag-neutral' }
};

var AUDIT_KEY_LABELS = {
	'wan.enabled': '启用 SQM',
	'wan.upload': '上行限速 (kbit/s)',
	'wan.download': '下行限速 (kbit/s)',
	'wan.profile': '优先模式',
	'wan.wan_ifname': 'WAN 接口',
	'wan.wan_weights': 'Q0–Q7 DWRR 权重',
	'wan.strict_mask': 'SP 严格优先掩码',
	'wan.ds_bt_mode': '下行 BT 模式',
	'wan.ds_bt_percent': 'Q7 BT 共享上限 (%)',
	'wan.ds_bulk_percent': 'Q6 Bulk 共享上限 (%)',
	'wan.autorate': '动态调速 (Autorate)',
	'wan.autorate_reflectors': '延迟探测目标',
	'wan.autorate_inc_ms': '延迟安全上限 (ms)',
	'wan.autorate_dec_ms': '拥塞延迟下限 (ms)',
	'wan.autorate_min_pct': '最小速率比例 (%)',
	'wan.autorate_max_pct': '最大速率比例 (%)',
	'wan.ecn_ce_mark': 'L4S ECN 标记',
	'wan.ecn_cir_pct': 'ECN CIR 阈值 (%)',
	'wan.dl_pipe_mode': '下行整形管道',
	'wan.q0_cap_percent': 'Q0 安全上限 (%)',
	'wan.wan_q_caps_pct': '各队列上行上限 (%)',
	'wan.enable_oaf_db': '启用外部 oaf.db',
	'wan.enable_custom_oaf': '启用自定义规则',
	'wan.enable_dns_sets': 'dnsmasq nftset 加速',
	'wan.history_enabled': '终端行为历史',
	'wan.history_flush_min': '历史落盘间隔 (分钟)',
	'wan.history_retain_days': '历史保留天数',
	'wan.trust_dscp': 'LAN DSCP 信任策略',
	'wan.wash_dscp_up': '上行 DSCP 清洗',
	'wan.wash_dscp_down': '下行 DSCP 清洗',
	'wan.whitelist_ip': '白名单 IP/CIDR',
	'wan.pcq_up_cir_kbps': '单终端上行保底 CIR',
	'wan.pcq_up_pir_kbps': '单终端上行峰值 PIR',
	'wan.pcq_down_cir_kbps': '单终端下行保底 CIR',
	'wan.pcq_down_pir_kbps': '单终端下行峰值 PIR',
	'wan.pon_secsch_enable': 'PON 二级调度',
	'wan.pon_sp_qmask': 'PON SP 队列掩码',
	'wan.pon_wrr_weights': 'PON WRR 权重'
};

function auditKeyLabel(key) {
	var k = String(key || '');
	if (Object.prototype.hasOwnProperty.call(AUDIT_KEY_LABELS, k))
		return AUDIT_KEY_LABELS[k];
	var m = /^([a-z]{2}_[^.]*)\.(.+)$/.exec(k);
	if (m) {
		var sub = m[2];
		var subMap = {
			'up_kbps': '上行限速 (kbit/s)',
			'down_kbps': '下行限速 (kbit/s)',
			'mac': 'MAC',
			'ip': 'IP',
			'app_id': '应用 ID',
			'cat_id': '分类 ID',
			'name': '名称',
			'enabled': '启用',
			'up': '上行 (kbit/s)',
			'down': '下行 (kbit/s)'
		};
		return (m[1] + ' · ' + (subMap[sub] || sub));
	}
	return k;
}

function fmtAuditTime(tsSec) {
	var t = Number(tsSec);
	if (!isFinite(t) || t <= 0) return '-';
	var d = new Date(t * 1000);
	var pad = function(x) { return (x < 10 ? '0' : '') + x; };
	return pad(d.getMonth() + 1) + '-' + pad(d.getDate()) + ' ' +
		pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds());
}

function auditValText(v) {
	var s = String(v == null ? '' : v);
	return s === '' ? '（空）' : s;
}

var methods = {
	confirmRollback: function(entry) {
		var self = this;
		if (!entry || !entry.id || !entry.snapshot)
			return;
		if (self.isReadOnly()) {
			ui.addNotification(null, E('p', {}, ['当前账号只有只读权限，无法执行回滚。']), 'warning');
			return;
		}
		var meta = AUDIT_ACTION_META[entry.action] || { label: entry.action || '操作', cls: 'zsqm-tag-neutral' };
		var changes = Array.isArray(entry.changes) ? entry.changes : [];
		var errEl = E('div', { 'class': 'zsqm-guide-err', 'role': 'alert' });
		var showErr = function(msg) {
			errEl.textContent = msg || '';
			errEl.style.display = msg ? 'block' : 'none';
		};
		var cancelBtn = E('button', {
			'type': 'button', 'class': 'btn cbi-button',
			'click': function() { ui.hideModal(); }
		}, _('Cancel'));
		var okBtn = E('button', {
			'type': 'button', 'class': 'btn cbi-button cbi-button-action',
			'click': function() {
				showErr('');
				okBtn.disabled = true;
				cancelBtn.disabled = true;
				okBtn.textContent = '正在回滚…';
				return fs.exec('/usr/sbin/sqm-npu-ctl', self.withSession(['history-rollback', String(entry.id)])).then(function(res) {
					if (res && res.code !== 0)
						throw new Error((res.stderr || res.stdout || '').trim() || ('exit ' + res.code));
					ui.hideModal();
					ui.addTimeLimitedNotification(null, E('p', {},
						['已回滚到该操作之前的配置，并重新下发 NPU 硬件流控。']), 4000, 'notice');
					self.weightDraft = null;
					self.activePanel = 'audit';
					uci.unload('sqm-npu');
					return L.resolveDefault(uci.load('sqm-npu'), null).then(function() {
						self.syncAllFormFieldsFromUci();
					});
				}).then(function() {
					return self.fetchPanelData();
				}).catch(function(err) {
					okBtn.disabled = false;
					cancelBtn.disabled = false;
					okBtn.textContent = '确认回滚';
					showErr('回滚失败：' + (err && err.message ? err.message : String(err)));
				});
			}
		}, '确认回滚');

		ui.showModal('确认回滚配置', [
			E('div', { 'class': 'zsqm-modal-body' }, [
				E('div', { 'class': 'zsqm-guide-step' }, [
					E('div', { 'class': 'zsqm-audit-head' }, [
						E('span', { 'class': 'zsqm-tag ' + meta.cls }, meta.label),
						E('span', { 'class': 'zsqm-audit-time' }, fmtAuditTime(entry.ts))
					]),
					E('div', { 'class': 'zsqm-guide-note' },
						'将恢复到该操作之前的完整 sqm-npu 配置（含共 ' + changes.length + ' 项变更' +
						(entry.changes_truncated ? '，差异列表已截断' : '') + '），并立即重新下发 NPU 硬件流控。')
				]),
				E('div', { 'class': 'zsqm-guide-note' },
					'当前配置会自动保留为一条新的历史记录，回滚后仍可在「变更审计」中再次回滚撤销。' +
					'主机/应用限速等已持久化到 UCI 的规则随快照一起恢复；仅在硬件层的临时流控限速不在 UCI 快照内。'),
				errEl
			]),
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, [
				cancelBtn,
				E('button', {
					'type': 'button', 'class': 'btn cbi-button',
					'title': '关闭弹窗并刷新审计记录',
					'click': function() {
						ui.hideModal();
						return self.fetchPanelData();
					}
				}, '刷新记录'),
				okBtn
			])
		], 'cbi-modal', 'zsqm-modal');
	},

	renderAuditPanel: function() {
		var self = this;
		var hist = self.lastHistory || {};
		var entries = Array.isArray(hist.entries) ? hist.entries : [];
		var capacity = Number(hist.capacity) || 60;
		var unavailable = hist.available === false;
		var ro = self.isReadOnly();
		var alertsData = self.lastAlerts || {};
		var alertEntries = Array.isArray(alertsData.entries) ? alertsData.entries : [];

		var alertRows = alertEntries.map(function(a) {
			var active = (a.active !== false);
			var acked = !!a.acked;
			var tags = [
				E('span', { 'class': 'zsqm-tag ' + (active ? 'zsqm-tag-warn' : 'zsqm-tag-ok') },
					active ? '活动中' : '已恢复')
			];
			if (acked)
				tags.push(E('span', { 'class': 'zsqm-tag zsqm-tag-ok' }, '已确认'));
			else if (active)
				tags.push(E('span', { 'class': 'zsqm-tag zsqm-tag-err' }, '未确认'));
			var ackMeta = acked
				? ('确认于 ' + fmtAuditTime(a.acked_ts) + (a.acked_by ? (' · ' + a.acked_by) : ''))
				: '';
			var metaText = '首次 ' + fmtAuditTime(a.ts) + ' · 最近 ' + fmtAuditTime(a.last_ts) +
				(Number(a.count) > 1 ? (' · 累计 ' + Number(a.count) + ' 次') : '');
			if (a.resolved_ts)
				metaText += ' · 恢复 ' + fmtAuditTime(a.resolved_ts);
			if (ackMeta)
				metaText += ' · ' + ackMeta;
			return E('div', { 'class': 'zsqm-alert-history-row' + (active ? ' is-active' : '') }, [
				E('div', { 'class': 'zsqm-alert-history-main' }, [
					E('div', { 'class': 'zsqm-audit-head' }, tags),
					E('div', { 'class': 'zsqm-alert-history-msg' }, String(a.message || '')),
					E('div', { 'class': 'zsqm-alert-history-meta' }, metaText)
				]),
				(!ro && !acked) ? E('button', {
					'type': 'button', 'class': 'cbi-button',
					'title': '确认该条告警并记录操作者',
					'click': function() {
						return self.runCtlAndRefresh(['alerts-ack', String(a.id)],
							'已确认告警：' + String(a.message || ''));
					}
				}, '确认告警') : (ro && !acked ? E('span', { 'class': 'zsqm-muted' }, '只读权限') : '')
			]);
		});

		var alertCard = E('div', { 'class': 'zsqm-card', 'style': 'margin-bottom:14px;' }, [
			E('div', { 'class': 'zsqm-sec-hd' }, [
				E('div', {}, [
					E('div', { 'class': 'zsqm-sec-title' }, '告警历史与确认'),
					E('div', { 'class': 'zsqm-muted' },
						'自动记录 NPU 不可用、外部规则库未安装、硬件流控桶 ≥80% 等告警并持久化确认状态；' +
						'当前活动 ' + (Number(alertsData.active) || 0) + ' 条，待确认 ' + (Number(alertsData.unacked) || 0) + ' 条。')
				]),
				E('div', { 'class': 'zsqm-btn-row' }, [
					(Number(alertsData.unacked) > 0 && !ro) ? E('button', {
						'type': 'button', 'class': 'cbi-button cbi-button-action',
						'title': '确认全部未确认告警',
						'click': function() {
							return self.runCtlAndRefresh(['alerts-ack', 'all'], '已确认全部告警。');
						}
					}, '全部确认') : '',
					E('button', {
						'type': 'button', 'class': 'cbi-button',
						'title': '重新读取告警记录',
						'click': function() { return self.fetchPanelData(false); }
					}, '刷新告警')
				])
			]),
			alertsData.available === false
				? E('div', { 'class': 'zsqm-guide-err', 'style': 'display:block;', 'role': 'alert' },
					'无法读取告警历史：sqm-npu-ctl alerts 调用失败或缺少只读 ACL。')
				: (alertRows.length
					? E('div', { 'class': 'zsqm-audit-list' }, alertRows)
					: E('div', { 'class': 'zsqm-muted' }, '暂无告警记录。'))
		]);

		var header = E('div', { 'class': 'zsqm-card', 'style': 'margin-bottom:14px;' }, [
			E('div', { 'class': 'zsqm-sec-hd' }, [
				E('div', {}, [
					E('div', { 'class': 'zsqm-sec-title' }, '操作审计与配置变更历史'),
					E('div', { 'class': 'zsqm-muted' },
						'记录经 sqm-npu-ctl 执行的保存/应用、热调权重、硬件限速与规则库操作，保留最近 ' + capacity +
						' 条；带快照的记录可恢复到该操作之前的完整配置（含权重与上下行/主机/应用限速）。')
				]),
				E('div', { 'class': 'zsqm-btn-row' }, [
					E('button', {
						'type': 'button', 'class': 'cbi-button',
						'title': '重新读取变更历史',
						'click': function() { return self.fetchPanelData(false); }
					}, '刷新记录')
				])
			])
		]);

		if (unavailable) {
			return E('div', {}, [
				header,
				alertCard,
				E('div', { 'class': 'zsqm-card' }, [
					E('div', { 'class': 'zsqm-guide-err', 'style': 'display:block;', 'role': 'alert' },
						'无法读取变更历史：sqm-npu-ctl history 调用失败，或当前 LuCI 用户组缺少只读 ACL。'),
					E('div', { 'class': 'zsqm-btn-row', 'style': 'margin-top:10px;' }, [
						E('button', {
							'type': 'button', 'class': 'cbi-button cbi-button-action',
							'click': function() { return self.fetchPanelData(false); }
						}, '重试读取')
					])
				])
			]);
		}

		if (!entries.length) {
			return E('div', {}, [
				header,
				alertCard,
				E('div', { 'class': 'zsqm-card' }, [
					E('div', { 'class': 'zsqm-sec-title', 'style': 'margin-bottom:6px;' }, '暂无变更记录'),
					E('div', { 'class': 'zsqm-muted' },
						'在「参数配置」保存并应用、在流控总览热调权重，或执行主机/应用/流控限速后，' +
						'这里会出现带配置差异和时间戳的审计条目，并可一键回滚。')
				])
			]);
		}

		var rows = entries.map(function(e) {
			var meta = AUDIT_ACTION_META[e.action] || { label: e.action || '操作', cls: 'zsqm-tag-neutral' };
			var changes = Array.isArray(e.changes) ? e.changes : [];
			var isRollback = (e.action === 'history-rollback');
			var detailText = String(e.detail || '').trim();
			var failed = (e.ok === false);

			var changeNodes = changes.map(function(c) {
				var before = String(c.before == null ? '' : c.before);
				var after = String(c.after == null ? '' : c.after);
				return E('div', { 'class': 'zsqm-audit-change' }, [
					E('span', { 'class': 'zsqm-audit-k', 'title': String(c.key || '') }, auditKeyLabel(c.key)),
					before !== '' ? E('span', { 'class': 'zsqm-audit-v zsqm-audit-old', 'title': before }, before) : '',
					E('span', { 'class': 'zsqm-muted' }, '→'),
					E('span', { 'class': 'zsqm-audit-v zsqm-audit-new', 'title': after }, auditValText(after))
				]);
			});

			var changeArea;
			if (changeNodes.length) {
				var changeChildren = changeNodes.slice();
				if (e.changes_truncated || changes.length > 6)
					changeChildren.push(E('div', { 'class': 'zsqm-muted' },
						'共 ' + changes.length + ' 项差异' + (e.changes_truncated ? '（仅展示前 60 项）' : '')));
				changeArea = E('div', { 'class': 'zsqm-audit-changes' }, changeChildren);
			} else {
				changeArea = E('div', { 'class': 'zsqm-muted' },
					e.snapshot ? '配置内容无差异' : '运行时操作，无 UCI 配置差异');
			}

			var actionNode;
			if (e.snapshot && !ro) {
				actionNode = E('button', {
					'type': 'button', 'class': 'cbi-button',
					'title': '恢复到该操作之前的完整配置并重新下发 NPU 硬件流控',
					'click': function() { self.confirmRollback(e); }
				}, '回滚到此前配置');
			} else if (e.snapshot) {
				actionNode = E('span', { 'class': 'zsqm-muted', 'title': '只读权限无法回滚' }, '只读权限');
			} else {
				actionNode = E('span', { 'class': 'zsqm-muted' }, '不可回滚');
			}

			var headChildren = [
				E('span', { 'class': 'zsqm-tag ' + meta.cls }, meta.label)
			];
			if (failed)
				headChildren.push(E('span', { 'class': 'zsqm-tag zsqm-tag-err' }, '执行失败'));
			headChildren.push(E('span', { 'class': 'zsqm-audit-time' }, fmtAuditTime(e.ts)));

			var leftChildren = [
				E('div', { 'class': 'zsqm-audit-head' }, headChildren)
			];
			if (detailText)
				leftChildren.push(E('div', { 'class': 'zsqm-audit-detail', 'title': detailText },
					(e.action === 'history-rollback' ? '目标条目 #' : '参数：') + detailText));
			leftChildren.push(E('div', { 'class': 'zsqm-audit-detail' },
				'操作者：' + String(e.actor || '未归属') + ' · 记录 #' + String(e.id || '-')));

			return E('div', { 'class': 'zsqm-audit-row' + (isRollback ? ' is-rollback' : '') }, [
				E('div', {}, leftChildren),
				changeArea,
				E('div', { 'class': 'zsqm-audit-actions' }, [actionNode])
			]);
		});

		return E('div', {}, [header, alertCard, E('div', { 'class': 'zsqm-audit-list' }, rows)]);
	},

	renderGlossaryCard: function() {
		var items = [
			['DWRR', 'Deficit Weighted Round Robin，八队列按权重分配发送机会；未划分队列时固定 4096 B 均匀轮询。'],
			['Q0–Q7 队列划分', '需外部 OAF 规则 > 0 条且优先模式为智能优先才会激活；规则库/规则内容不随固件提供。'],
			['OAF / oaf.db', '外部 ZOAF 规则库（非内置）；也可在应用规则中心自行编写 custom_oaf.cfg。'],
			['L4S / ECN', '低延迟低损耗队列；PLCR Yellow 区间对支持 ECN 的报文硬件打 CE 标记，降低排队时延与重传。'],
			['H-QoS / CIR / PIR', '分层 QoS：CIR 为保底承诺速率，PIR 为峰值上限；PLCR 4K/4095 为硬件令牌桶。'],
			['Autorate', '依据 RTT 增量与队列水位自动伸缩上下行限速，空闲时休眠。'],
			['流控桶容量', '硬件流控桶上限约 1024；≥80% 会触发状态告警并记入告警历史，建议清理过期临时限速或规划扩容。'],
		];
		return E('details', { 'class': 'zsqm-glossary' }, [
			E('summary', {}, '术语与口径说明（DWRR / L4S / H-QoS / CIR / PIR / PLCR / OAF）'),
			E('div', { 'class': 'zsqm-glossary-grid' }, items.map(function(it) {
				return E('div', { 'class': 'zsqm-glossary-item' }, [
					E('strong', {}, it[0] + '：'), it[1]
				]);
			}))
		]);
	},
};

return baseclass.extend({ methods: methods });
