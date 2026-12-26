'use strict';
'require baseclass';
'require uci';
'require fs';
'require ui';
'require zte-sqm.common as common';

/*
 * First-run setup wizard and persistent action feedback.
 * These methods are mixed into the zte-sqm view prototype by the main
 * view; `this` always refers to the live view instance.
 */

var describeOafDb = common.describeOafDb;
var fmtKbps = common.fmtKbps;
var fmtClock = common.fmtClock;

var methods = {
	renderGuideCallout: function() {
		var self = this;
		if (self.guideDismissed) return '';
		var st = self.lastStatus || {};
		var cfg = st.config || {};
		var hwActive = (st.experimental_sqm === 'Y');
		var enabled = hwActive || !!cfg.enabled;
		var totalOaf = (Number(cfg.domain_rules) || 0) + (Number(cfg.sig_rules) || 0);
		var profile = String(cfg.profile || uci.get('sqm-npu', 'wan', 'profile') || 'smart');
		if (enabled && (totalOaf > 0 || profile === 'balanced')) return '';
		var dbInfo = describeOafDb(cfg);
		var title, desc;
		if (!enabled) {
			title = '尚未启用 SQM · 3 步完成首次配置';
			desc = '填写运营商签约带宽、确认优先模式并启用。当前规则库：' + dbInfo.shortText + '，OAF 规则 ' + totalOaf + ' 条。' +
				'没有规则时 SQM 仍可做总带宽整形与主机/应用限速，但 Q0–Q7 保持均匀队列。';
		} else if (!hwActive) {
			title = '启用配置已保存，尚未应用到 NPU 硬件';
			desc = '当前 UCI 已保存 enabled=1（下行 ' + fmtKbps(cfg.download || 0) + ' · 上行 ' + fmtKbps(cfg.upload || 0) +
				'），但硬件流控尚未激活。请打开配置向导确认并应用，或到「参数配置」页点击「保存并应用」。';
		} else {
			title = 'SQM 已启用，但 Q0–Q7 队列尚未划分';
			desc = '当前 OAF 规则为 ' + totalOaf + ' 条，Q0–Q7 保持均匀 4096 B，仅总带宽整形与主机/应用限速生效。' +
				'队列划分需要自行准备并加载规则（本插件不内置规则库或规则内容）。';
		}
		return E('div', { 'class': 'zsqm-guide' + (!enabled ? '' : ' is-warn'), 'role': 'region', 'aria-label': 'SQM 配置引导' }, [
			E('div', { 'class': 'zsqm-guide-main' }, [
				E('div', { 'class': 'zsqm-guide-title' }, title),
				E('div', { 'class': 'zsqm-guide-desc' }, desc)
			]),
			E('div', { 'class': 'zsqm-btn-row' }, [
				E('button', {
					'type': 'button', 'class': 'cbi-button cbi-button-action',
					'click': function() { self.openSetupGuide(); }
				}, '打开配置向导'),
				E('button', {
					'type': 'button', 'class': 'cbi-button',
					'title': '前往应用规则中心查看当前规则库状态与说明',
					'click': function() {
						self.guideDismissed = true;
						self.activePanel = 'rules';
						self.ensureCustomOafLoaded();
						self.refreshActiveView();
					}
				}, '应用规则中心'),
				E('button', {
					'type': 'button', 'class': 'cbi-button',
					'title': '暂时隐藏此提示（刷新页面后重新显示）',
					'click': function() { self.guideDismissed = true; self.refreshActiveView(); }
				}, '稍后')
			])
		]);
	},

	openSetupGuide: function() {
		var self = this;
		var st = self.lastStatus || {};
		var cfg = st.config || {};
		var dbInfo = describeOafDb(cfg);
		var totalOaf = (Number(cfg.domain_rules) || 0) + (Number(cfg.sig_rules) || 0);
		var curUp = Number(uci.get('sqm-npu', 'wan', 'upload')) || 0;
		var curDown = Number(uci.get('sqm-npu', 'wan', 'download')) || 0;
		var curProfile = String(uci.get('sqm-npu', 'wan', 'profile') || 'smart') === 'balanced' ? 'balanced' : 'smart';
		var wanText = (cfg.wan_dev && cfg.wan_dev !== 'auto')
			? (cfg.wan_dev + (cfg.wan_phys && cfg.wan_dev !== cfg.wan_phys ? ('（' + cfg.wan_phys + '）') : ''))
			: ('自动探测' + (cfg.wan_phys ? ('（当前 ' + cfg.wan_phys + '）') : ''));

		var parseLimit = function(raw) {
			var v = String(raw == null ? '' : raw).trim();
			if (!/^\d+$/.test(v)) return null;
			var n = Number(v);
			return (isFinite(n) && n >= 0 && n <= 2500000) ? n : null;
		};
		var parseSigned = function(raw) {
			var v = String(raw == null ? '' : raw).trim();
			if (!/^\d+(\.\d+)?$/.test(v)) return null;
			var n = Number(v);
			return (isFinite(n) && n > 0 && n <= 10000) ? n : null;
		};

		var signedDownIn = E('input', {
			'type': 'number', 'min': '0', 'step': '1', 'class': 'cbi-input-text',
			'placeholder': '例如 1000', 'aria-label': '签约下行带宽（Mbps）',
			'autocomplete': 'off', 'inputmode': 'decimal'
		});
		var signedUpIn = E('input', {
			'type': 'number', 'min': '0', 'step': '1', 'class': 'cbi-input-text',
			'placeholder': '例如 100', 'aria-label': '签约上行带宽（Mbps）',
			'autocomplete': 'off', 'inputmode': 'decimal'
		});
		var downIn = E('input', {
			'type': 'number', 'min': '0', 'max': '2500000', 'step': '1', 'class': 'cbi-input-text',
			'aria-label': '下行限速（kbit/s）', 'autocomplete': 'off',
			'value': curDown > 0 ? String(curDown) : ''
		});
		var upIn = E('input', {
			'type': 'number', 'min': '0', 'max': '2500000', 'step': '1', 'class': 'cbi-input-text',
			'aria-label': '上行限速（kbit/s）', 'autocomplete': 'off',
			'value': curUp > 0 ? String(curUp) : ''
		});
		var profileSel = E('select', { 'class': 'cbi-input-select', 'aria-label': '流量优先模式' }, [
			E('option', { 'value': 'smart', 'selected': curProfile === 'smart' ? 'selected' : null },
				'智能队列优先（推荐：加载 OAF 规则后自动按 Q0–Q7 调度）'),
			E('option', { 'value': 'balanced', 'selected': curProfile === 'balanced' ? 'selected' : null },
				'均衡直通（保留规则库，强制八队列 4096 B 均匀）')
		]);
		var summary = E('div', { 'class': 'zsqm-guide-summary', 'aria-live': 'polite' });
		var errEl = E('div', { 'class': 'zsqm-guide-err', 'role': 'alert' });

		var showErr = function(msg) {
			errEl.textContent = msg || '';
			/* The stylesheet defaults this block to display:none; an empty
			 * inline value would fall back to that rule. */
			errEl.style.display = msg ? 'block' : 'none';
		};
		var refreshSummary = function() {
			var down = parseLimit(downIn.value), up = parseLimit(upIn.value);
			var parts = [];
			if (down == null || up == null) {
				parts.push('限速值需为 0–2500000 的整数（单位 kbit/s）；0 表示不限。');
			} else {
				parts.push('将写入并启用：' + (down > 0 ? ('下行 ' + fmtKbps(down) + '（' + down + ' kbit/s）') : '下行不限') +
					' · ' + (up > 0 ? ('上行 ' + fmtKbps(up) + '（' + up + ' kbit/s）') : '上行不限'));
				if (down > 0 && down < 1000)
					parts.push('下行低于 1 Mbps，请确认数值。');
				if (up > 0 && up < 500)
					parts.push('上行低于 0.5 Mbps，请确认数值。');
			}
			summary.textContent = parts.join(' ');
		};
		downIn.addEventListener('input', function() { showErr(''); refreshSummary(); });
		upIn.addEventListener('input', function() { showErr(''); refreshSummary(); });

		var fillFromSigned = function() {
			var sd = parseSigned(signedDownIn.value), su = parseSigned(signedUpIn.value);
			if (sd == null && su == null) {
				showErr('请先填写至少一项签约带宽（Mbps，大于 0），再点击计算。');
				return false;
			}
			showErr('');
			if (sd != null) downIn.value = String(Math.max(1, Math.round(sd * 1000 * 0.94)));
			if (su != null) upIn.value = String(Math.max(1, Math.round(su * 1000 * 0.92)));
			refreshSummary();
			return true;
		};

		refreshSummary();

		var rulesNote = totalOaf > 0
			? ('已加载 ' + totalOaf + ' 条 OAF 规则；智能优先模式下将按 Q0–Q7 权重调度。')
			: ('当前没有可用规则：Q0–Q7 不会划分，仅总带宽整形与主机/应用限速生效。为尊重软件版权，本插件不内置规则库或规则内容；' +
				'如需按应用/分类调度，请先自行准备规则并在应用规则中心导入。');

		var body = E('div', { 'class': 'zsqm-modal-body' }, [
			E('div', { 'class': 'zsqm-guide-steps' }, [
				E('div', { 'class': 'zsqm-guide-step' }, [
					E('div', { 'class': 'zsqm-guide-step-h' }, '① 带宽与限速（WAN：' + wanText + '）'),
					E('div', { 'class': 'zsqm-guide-note' },
						'填写运营商签约带宽（Mbps），点击「按 94% / 92% 计算并填入」得到推荐限速；也可以直接填写限速值（kbit/s）。'),
					E('div', { 'class': 'zsqm-guide-calc' }, [
						E('label', { 'class': 'zsqm-field' }, [
							E('span', {}, '签约下行 (Mbps)'), signedDownIn
						]),
						E('label', { 'class': 'zsqm-field' }, [
							E('span', {}, '签约上行 (Mbps)'), signedUpIn
						]),
						E('button', {
							'type': 'button', 'class': 'cbi-button cbi-button-action',
							'title': '下行按签约带宽 94%、上行按 92% 计算推荐限速并填入下方输入框',
							'click': fillFromSigned
						}, '按 94% / 92% 计算并填入')
					]),
					E('div', { 'class': 'zsqm-form-grid-2' }, [
						E('label', { 'class': 'zsqm-field' }, [
							E('span', {}, '下行限速 (kbit/s)'), downIn
						]),
						E('label', { 'class': 'zsqm-field' }, [
							E('span', {}, '上行限速 (kbit/s)'), upIn
						])
					]),
					summary
				]),
				E('div', { 'class': 'zsqm-guide-step' }, [
					E('div', { 'class': 'zsqm-guide-step-h' }, '② 流量优先模式'),
					profileSel,
					E('div', { 'class': 'zsqm-guide-note' },
						'智能优先：加载 OAF 规则后按 Q0–Q7 权重调度（无规则时仍为均匀队列）；均衡直通：保留规则但强制均匀 4096 B。')
				]),
				E('div', { 'class': 'zsqm-guide-step' }, [
					E('div', { 'class': 'zsqm-guide-step-h' }, '③ 规则库与队列状态'),
					E('div', { 'class': 'zsqm-btn-row' }, [
						E('span', { 'class': 'zsqm-tag ' + (dbInfo.tagCls || 'zsqm-tag-neutral') }, dbInfo.tagText || '未安装'),
						E('span', { 'class': 'zsqm-guide-note' }, dbInfo.shortText + ' · OAF 规则 ' + totalOaf + ' 条')
					]),
					E('div', { 'class': 'zsqm-guide-note' }, rulesNote)
				])
			]),
			errEl
		]);

		var applyBtn = E('button', {
			'type': 'button', 'class': 'btn cbi-button cbi-button-action',
			'click': function() {
				var down = parseLimit(downIn.value), up = parseLimit(upIn.value);
				if ((down == null || up == null) &&
				    (parseSigned(signedDownIn.value) != null || parseSigned(signedUpIn.value) != null)) {
					fillFromSigned();
					down = parseLimit(downIn.value);
					up = parseLimit(upIn.value);
				}
				if (down == null || up == null) {
					showErr('限速值无效：请填写 0–2500000 的整数（单位 kbit/s），或填写签约带宽后点击自动计算。');
					return;
				}
				if (down === 0 && up === 0) {
					showErr('下行与上行同时为 0 时 SQM 不会整形带宽。请至少填写一个大于 0 的限速值；如只想按规则调度，请关闭向导后在参数配置中手动启用。');
					return;
				}
				showErr('');
				applyBtn.disabled = true;
				applyBtn.textContent = '正在应用…';
				var profile = profileSel.value === 'balanced' ? 'balanced' : 'smart';
				uci.set('sqm-npu', 'wan', 'enabled', '1');
				uci.set('sqm-npu', 'wan', 'upload', String(up));
				uci.set('sqm-npu', 'wan', 'download', String(down));
				uci.set('sqm-npu', 'wan', 'profile', profile);
				/* Keep the configuration form in sync so a later manual save
				 * writes the same values the wizard applied. */
				self.syncFormMapField('enabled', '1', true, true);
				self.syncFormMapField('upload', String(up), false, true);
				self.syncFormMapField('download', String(down), false, true);
				self.syncFormMapField('profile', profile, false, true);
				return self.commitSqmUci().then(function() {
					return fs.exec('/usr/sbin/sqm-npu-ctl', self.withSession(['apply']));
				}).then(function(res) {
					if (res && res.code !== 0)
						throw new Error((res.stderr || res.stdout || '').trim() || ('exit ' + res.code));
					ui.hideModal();
					var msg = '快速配置已应用：启用 SQM，下行 ' + (down > 0 ? fmtKbps(down) : '不限') +
						' / 上行 ' + (up > 0 ? fmtKbps(up) : '不限') + '，优先模式：' +
						(profile === 'balanced' ? '均衡直通' : '智能优先') + '。';
					if (profile !== 'balanced' && totalOaf === 0)
						msg += ' 当前 OAF 规则为 0：Q0–Q7 仍为均匀队列，仅带宽整形/限速生效。';
					ui.addTimeLimitedNotification(null, E('p', {}, [msg]), 8000, 'notice');
					self.activePanel = 'overview';
					self.guideDismissed = false;
					return self.fetchPanelData();
				}).catch(function(err) {
					applyBtn.disabled = false;
					applyBtn.textContent = '保存并应用';
					showErr('应用失败：' + (err && err.message ? err.message : String(err)));
				});
			}
		}, '保存并应用');
		if (self.isReadOnly()) {
			applyBtn.disabled = true;
			applyBtn.title = '当前账号只有只读权限，无法保存配置';
			applyBtn.textContent = '只读权限（不可应用）';
		}

		ui.showModal('首次配置向导', [
			body,
			E('div', { 'class': 'zsqm-modal-foot button-row right' }, [
				E('button', {
					'type': 'button', 'class': 'btn cbi-button',
					'click': function() { ui.hideModal(); }
				}, _('Cancel')),
				E('button', {
					'type': 'button', 'class': 'btn cbi-button',
					'title': '关闭向导并前往应用规则中心查看规则库与自定义规则',
					'click': function() {
						ui.hideModal();
						self.activePanel = 'rules';
						self.ensureCustomOafLoaded();
						self.refreshActiveView();
					}
				}, '前往应用规则中心'),
				applyBtn
			])
		], 'cbi-modal', 'zsqm-modal', 'zsqm-modal-wide');
	},

	syncAllFormFieldsFromUci: function() {
		if (typeof document === 'undefined')
			return;
		var nodes = document.querySelectorAll('[name^="cbid.sqm-npu.wan."], [id^="widget.cbid.sqm-npu.wan."]');
		for (var i = 0; i < nodes.length; i++) {
			var el = nodes[i];
			var tag = el.tagName;
			if (tag !== 'INPUT' && tag !== 'SELECT' && tag !== 'TEXTAREA')
				continue;
			if (el.type === 'hidden' || el.type === 'file')
				continue;
			var key = '';
			var nm = el.getAttribute('name');
			if (nm && nm.indexOf('cbid.sqm-npu.wan.') === 0)
				key = nm.slice('cbid.sqm-npu.wan.'.length);
			else {
				var id = el.getAttribute('id') || '';
				if (id.indexOf('widget.cbid.sqm-npu.wan.') === 0)
					key = id.slice('widget.cbid.sqm-npu.wan.'.length);
			}
			if (!key || key.indexOf('.') >= 0)
				continue;
			var val = uci.get('sqm-npu', 'wan', key);
			if (val == null)
				continue;
			if (el.type === 'checkbox')
				el.checked = (String(val) === '1' || val === true);
			else
				el.value = String(val);
		}
	},

	/*
	 * Persistent action feedback: survives the 3 s poll redraw so an
	 * operator can still read what the last mutation reported.
	 */
	setFeedback: function(level, title, detail) {
		this.lastFeedback = {
			level: level || 'info',
			title: String(title == null ? '' : title),
			detail: String(detail == null ? '' : detail),
			ts: Date.now()
		};
	},

	describeCtlAction: function(args) {
		var cmd = (args && args[0]) ? String(args[0]) : '';
		var sub = (args && args[1]) ? String(args[1]) : '';
		var map = {
			'set-weights': '应用队列权重',
			'flow-limit': (sub === 'clear' ? '清除单流限速' : '更新单流限速'),
			'host-limit': (sub === 'clear' || sub === 'del' ? '移除终端限速' : '更新终端限速'),
			'app-limit': (sub === 'clear' || sub === 'del' ? '移除应用限速' : '更新应用限速'),
			'whitelist-add': '添加白名单',
			'whitelist-del': '移除白名单',
			'reset-stats': '重置统计计数',
			'hist-flush': '归档行为历史',
			'hist-clear': '清理行为历史',
			'mac-clear': '清理终端记录',
			'sync-mac-policy': '同步终端策略',
			'apply': '应用 NPU 流控配置',
			'start': '启动 NPU 流控',
			'stop': '停止 NPU 流控',
			'oaf-reload': '重载规则库',
			'oaf-install': '安装外部规则库',
			'unlearn': '清空学习缓存',
			'history-rollback': '回滚配置',
			'alerts-ack': '确认告警'
		};
		return map[cmd] || ('执行 ' + cmd);
	},

	renderFeedbackBar: function() {
		var self = this;
		var fb = this.lastFeedback;
		if (!fb) return '';
		var clsMap = { ok: 'is-ok', warn: 'is-warn', danger: 'is-err', info: '' };
		var glyphMap = { ok: '✓', warn: '⚠', danger: '✕', info: 'ⓘ' };
		var cls = clsMap[fb.level] == null ? '' : clsMap[fb.level];
		var glyph = glyphMap[fb.level] || glyphMap.info;
		return E('div', {
			'class': ('zsqm-feedback ' + cls).trim(),
			'role': 'status',
			'data-feedback-level': fb.level
		}, [
			E('span', { 'class': 'zsqm-feedback-glyph', 'aria-hidden': 'true' }, glyph),
			E('div', { 'class': 'zsqm-feedback-body' }, [
				E('div', { 'class': 'zsqm-feedback-title' }, fb.title),
				fb.detail ? E('div', { 'class': 'zsqm-feedback-detail' }, fb.detail) : null
			].filter(function(x) { return x != null; })),
			fb.ts ? E('span', { 'class': 'zsqm-feedback-ts' }, fmtClock(fb.ts)) : null,
			E('button', {
				'type': 'button',
				'class': 'zsqm-feedback-close',
				'title': '关闭提示',
				'aria-label': '关闭提示',
				'click': function() {
					self.lastFeedback = null;
					self.refreshActiveView(true);
				}
			}, '×')
		].filter(function(x) { return x != null; }));
	},

	/*
	 * A failed poll keeps the last good snapshot on screen; say so
	 * explicitly instead of letting stale numbers look live.
	 */
	renderStaleBar: function() {
		var self = this;
		if (!this.pollError || this.pollPaused) return '';
		return E('div', { 'class': 'zsqm-feedback is-warn', 'role': 'alert' }, [
			E('span', { 'class': 'zsqm-feedback-glyph', 'aria-hidden': 'true' }, '⚠'),
			E('div', { 'class': 'zsqm-feedback-body' }, [
				E('div', { 'class': 'zsqm-feedback-title' }, '状态刷新失败，当前显示的是上次成功读取的数据'),
				E('div', { 'class': 'zsqm-feedback-detail' }, this.pollError)
			]),
			E('button', {
				'type': 'button',
				'class': 'cbi-button zsqm-btn-sm zsqm-feedback-action',
				'click': function() { self.fetchPanelData(false); }
			}, '立即重试')
		]);
	},
};

return baseclass.extend({ methods: methods });
