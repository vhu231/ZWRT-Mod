'use strict';
'require view';
'require dom';
'require ui';
'require zte-fttr.api as api';

return view.extend({
	load: function() {
		api.ensureCss();
		return this.loadAll();
	},

	/* Leases are optional: an older backend must not break the page */
	loadAll: function() {
		return Promise.all([
			api.getDashboard(),
			api.getMgmtLeases().catch(function() { return null; })
		]);
	},

	reloadView: function(container) {
		var self = this;
		return this.loadAll().then(function(r) {
			dom.content(container, self.renderBody(r[0], container, r[1]));
		});
	},

	renderBody: function(data, container, mgmtData) {
		var self = this;
		if (!data || !data.supported) {
			return E('div', { 'class': 'zfttr-card' }, [
				E('h3', { 'class': 'zfttr-title' }, '当前机型未检测到 FTTR 下行伴随光模块'),
				E('p', { 'class': 'zfttr-sub' }, '本功能需要搭载 ZX279201 伴随 mini-OLT 与下行 BOSA 的 FTTR 主网关硬件（如 ZTE G7615AV5、G100P-17N3 等）。')
			]);
		}
		var cfg = data.config || {};
		var olt = data.olt || {};
		var onus = data.onus || [];

		var enInput = E('input', { 'type': 'checkbox', 'checked': cfg.enabled === true ? 'checked' : null });
		var brInput = E('input', { 'type': 'checkbox', 'checked': cfg.auto_bridge !== false ? 'checked' : null });
		var hpInput = E('input', { 'type': 'checkbox', 'checked': cfg.hairpin !== false ? 'checked' : null });
		var upInput = E('input', { 'type': 'checkbox', 'checked': cfg.hw_upstream !== false ? 'checked' : null });
		var rgInput = E('input', { 'type': 'checkbox', 'checked': cfg.rogue_detect !== false ? 'checked' : null });
		var ofInput = E('input', { 'type': 'checkbox', 'checked': cfg.onu_optical_fix !== false ? 'checked' : null });
		var authSel = E('select', { 'class': 'zfttr-select' }, [
			E('option', { 'value': 'auto', 'selected': cfg.auth_mode !== 'whitelist' ? 'selected' : null }, '自动准入（即插即用自动测距上线）'),
			E('option', { 'value': 'whitelist', 'selected': cfg.auth_mode === 'whitelist' ? 'selected' : null }, '严格 SN 白名单准入')
		]);
		/* 0 = 原厂默认值，必须原样保留（不能用 || 兜底） */
		var mbpsVal = function(v) { return (v === null || v === undefined || v === '') ? '0' : String(v); };
		var mbpsOut = function(el) { var v = String(el.value).trim(); return v === '' ? 0 : Number(v); };
		var dbaMode = (cfg.dba_mode === 'static') ? 'static' : 'hw';
		var dbaSel = E('select', { 'class': 'zfttr-select' }, [
			E('option', { 'value': 'hw', 'selected': dbaMode === 'hw' ? 'selected' : null }, '硬件 DBA（原厂方式，按从光猫上报的需求分配，默认）'),
			E('option', { 'value': 'static', 'selected': dbaMode === 'static' ? 'selected' : null }, '静态平分（每帧固定平分给各从光猫）')
		]);
		var gMbps = E('input', { 'class': 'zfttr-input', 'type': 'number', 'min': '0', 'max': '2488', 'value': mbpsVal(cfg.guaranteed_mbps), 'placeholder': '0 = 原厂默认' });
		var mMbps = E('input', { 'class': 'zfttr-input', 'type': 'number', 'min': '0', 'max': '2488', 'value': mbpsVal(cfg.max_mbps), 'placeholder': '0 = 原厂默认' });
		var dbaReasons = {
			'config': '配置为静态平分',
			'start_guard': '前几次以硬件 DBA 启动都没有完成，保存一次配置后再试',
			'bwmap_not_ready': '带宽图引擎未就绪',
			'start_failed': '硬件 DBA 启动失败',
			'no_grants': '没有从光猫能发上行',
			'no_grants_provisional': '在线从光猫同时静默（暂定：约 1 分钟内没有从光猫回来就重新启用硬件 DBA）',
			'sn_window_stuck': '注册窗口发不出去',
			'table_write_timeout': 'T-CONT 表写入无应答',
			'engine_stalled': '带宽图引擎停止',
			'manual': '手动切换'
		};
		var dbaActive = olt.dba_mode_active === 'hw' ? '硬件 DBA' :
			olt.dba_mode_active === 'static' ? '静态平分' : '未运行';
		var dbaReason = (olt.dba_mode_active === 'static' && olt.dba_fallback_reason) ?
			(dbaReasons[olt.dba_fallback_reason] || olt.dba_fallback_reason) : '';
		var dbaStatus = E('span', { 'style': 'font-size:12.5px;color:var(--zfttr-muted);' },
			'当前生效：' + dbaActive + (dbaReason ? '（' + dbaReason + '）' : '') +
			((olt.dba_fallbacks > 0) ? '，运行中已回退 ' + olt.dba_fallbacks + ' 次' : ''));
		var t3rMax = (dbaMode === 'hw') ? 117 : 133;
		var iptvVid = E('input', { 'class': 'zfttr-input', 'type': 'number', 'min': '0', 'max': '4094', 'value': String(cfg.iptv_vlan || 0) });

		/* LOID 认证 */
		var loidMode = cfg.loid_auth || 'legacy';
		var mkOpts = function(list, cur) {
			return list.map(function(o) {
				return E('option', { 'value': o[0], 'selected': cur === o[0] ? 'selected' : null }, o[1]);
			});
		};
		var laSel = E('select', { 'class': 'zfttr-select' }, mkOpts([
			['legacy', '关闭（只按 SN 准入，默认）'],
			['loid', '校验 LOID'],
			['loid_pw', '校验 LOID 和密码'],
			['accept_any', '读取 LOID，全部放行']
		], loidMode));
		var lpSel = E('select', { 'class': 'zfttr-select' }, mkOpts([
			['ct_fttr', '电信 FTTR 预设（LOID subGateway，密码 0000000000）'],
			['custom', '自定义 LOID 与密码']
		], cfg.loid_profile || 'ct_fttr'));
		var lmSel = E('select', { 'class': 'zfttr-select' }, mkOpts([
			['auto', '自动（先 CTC ME 65530，再 ITU ONU-G）'],
			['ctc_65530', '只用 CTC ME 65530'],
			['itu_256', '只用 ITU ONU-G (ME 256)']
		], cfg.loid_me || 'auto'));
		var loidIn = E('input', { 'class': 'zfttr-input', 'maxlength': '24', 'value': cfg.loid || '', 'placeholder': '最长 24 个字符' });
		/* Stored password shown as it is (plain text field); saving it empty clears it */
		var lpwIn = E('input', { 'class': 'zfttr-input', 'type': 'text', 'maxlength': '12', 'autocomplete': 'off',
			'value': cfg.loid_password || '',
			'placeholder': '未设置，最长 12 个字符；清空后保存即删除密码' });
		var ldInput = E('input', { 'type': 'checkbox', 'checked': cfg.loid_dup_check ? 'checked' : null });
		var lrIn = E('input', { 'class': 'zfttr-input', 'type': 'number', 'min': '5', 'max': '600', 'value': String(cfg.loid_retry_sec || 30) });

		/* 普通 GPON 光猫兼容与接收诊断（高级） */
		var dbgInput = E('input', { 'type': 'checkbox', 'checked': cfg.debug ? 'checked' : null });
		var unSel = E('select', { 'class': 'zfttr-select' }, mkOpts([
			['legacy', 'legacy（沿用原有写法，默认）'],
			['stock', 'stock（原厂驱动推算值：wincfg/ponrst/hunt_time/nbcdr）'],
			['stock_full', 'stock_full（另加原厂位序组合与 plo_byte_g）']
		], cfg.urx_native_profile || 'legacy'));
		var unWin = E('input', { 'class': 'zfttr-input', 'maxlength': '10', 'value': cfg.urx_native_wincfg || '', 'placeholder': '留空 = 跟随配置档，例如 0x00041f1b' });
		var unRst = E('input', { 'class': 'zfttr-input', 'maxlength': '10', 'value': cfg.urx_native_ponrst || '', 'placeholder': '留空 = 跟随配置档，例如 0x902c8300' });
		var t3pIn = E('input', { 'class': 'zfttr-input', 'type': 'number', 'min': '1', 'max': '255', 'value': cfg.t3_preranged || '', 'placeholder': '留空 = 默认 40' });
		var t3rIn = E('input', { 'class': 'zfttr-input', 'type': 'number', 'min': '1', 'max': String(t3rMax), 'value': cfg.t3_ranged || '', 'placeholder': '留空 = 默认 32，最大 ' + t3rMax + (dbaMode === 'hw' ? '（硬件 DBA）' : '') });
		var kaInput = E('input', { 'type': 'checkbox', 'checked': cfg.keepalive_by_burst ? 'checked' : null });
		var pwInput = E('input', { 'type': 'checkbox', 'checked': cfg.request_password ? 'checked' : null });
		var wdInput = E('input', { 'type': 'checkbox', 'checked': cfg.o5_burst_watchdog !== false ? 'checked' : null });
		var rxModeText = olt.urx_rx_mode === 'native' ?
			('本机上行为原生 1.244G 接收，下面的原生接收项生效；当前配置档：' + (olt.urx_native_profile || 'legacy')) :
			olt.urx_rx_mode === '2x' ? '本机上行为 2 倍过采样接收（如 G7615AV5、G100P），下面标注“仅原生 1.244G”的项不生效' :
			'守护进程未运行，无法判断上行接收方式';
		var mkCheck = function(input, text) {
			return E('label', { 'style': 'display:flex;align-items:center;gap:8px;font-size:12.5px;color:var(--zfttr-muted);' }, [ input, ' ' + text ]);
		};

		var authText = function(o) {
			var why = { 1: '认证成功', 2: 'LOID 不符', 3: '密码错误', 4: 'LOID 重复' };
			var st = o.auth_state || 'open';
			var tail = (o.loid ? (' · ' + o.loid) : '') +
				(o.loid_password != null ? (' · 密码 ' + o.loid_password) : '');
			if (!o.online)
				return api.pill('muted', '离线');
			if (st === 'open')
				return api.pill('muted', '未启用');
			if (st === 'ok')
				return api.pill('ok', '已通过' + tail);
			if (st === 'pending')
				return api.pill('warn', (olt.loid_invalid ? '设置无效，暂停放行' : '认证中') + tail);
			return api.pill('err', '已拒绝：' + (why[o.auth_status] || '无结果（未应答或不支持）') + tail +
				(o.auth_retry_s ? ('，' + o.auth_retry_s + ' 秒后重试') : ''));
		};

		/* 管理 VLAN（zte_fttr.mgmt） */
		var mg = data.mgmt || {};
		var mgPresent = mg.present === true;
		var mgEn = E('input', { 'type': 'checkbox', 'checked': mg.enabled === true ? 'checked' : null });
		var mgVid = E('input', { 'class': 'zfttr-input', 'type': 'number', 'min': '2', 'max': '4094', 'value': String(mg.vid || 4000) });
		var mgIp = E('input', { 'class': 'zfttr-input', 'maxlength': '15', 'value': mg.ipaddr || '172.31.254.1', 'placeholder': '例如 172.31.254.1' });
		var mgMaskCur = mg.netmask || '255.255.255.0';
		var mgMasks = [
			['255.255.255.0', '255.255.255.0 (/24)'],
			['255.255.254.0', '255.255.254.0 (/23)'],
			['255.255.252.0', '255.255.252.0 (/22)'],
			['255.255.0.0', '255.255.0.0 (/16)']
		];
		if (!mgMasks.some(function(o) { return o[0] === mgMaskCur; }))
			mgMasks.push([mgMaskCur, mgMaskCur]);
		var mgMask = E('select', { 'class': 'zfttr-select' }, mkOpts(mgMasks, mgMaskCur));
		var mgLan = E('input', { 'type': 'checkbox', 'checked': mg.lan_access !== false ? 'checked' : null });

		var ml = mgmtData || {};
		var mlIf = ml.iface || {};
		var mlLeases = Array.isArray(ml.leases) ? ml.leases : [];
		var mgIfText = !mgmtData ? '无法读取管理口状态' :
			!mlIf.present ? '主光猫管理口未创建（启用并保存后由 zte-fttrd 创建）' :
			mlIf.up ? ('主光猫管理口已启用：' + (mlIf.address || '-') + (mlIf.device ? (' · ' + mlIf.device) : '')) :
			'主光猫管理口未启用' + (mlIf.device ? (' · ' + mlIf.device) : '');
		var validIp = function(ip) {
			return /^(0|[1-9]\d{0,2})(\.(0|[1-9]\d{0,2})){3}$/.test(ip || '') &&
				String(ip).split('.').every(function(o) { return Number(o) <= 255; });
		};
		var mlRows = mlLeases.map(function(l) {
			var url = 'http://' + l.ip + '/';
			return E('tr', {}, [
				E('td', {}, l.hostname || '-'),
				E('td', { 'style': 'font-family:var(--zfttr-mono);' }, l.ip),
				E('td', { 'style': 'font-family:var(--zfttr-mono);' }, l.mac || '-'),
				E('td', {}, validIp(l.ip) ? E('a', { 'href': url, 'target': '_blank', 'rel': 'noopener noreferrer' }, url) : '-')
			]);
		});

		/* 各从光猫的管理地址（ZWRT：管理子网租约；原厂：局域网租约，尽力匹配） */
		var mlSlaves = Array.isArray(ml.slaves) ? ml.slaves : null;
		var aliasBySn = {};
		onus.forEach(function(o) { if (o.sn) aliasBySn[o.sn] = o.alias; });
		var ipLink = function(ip, text) {
			if (!validIp(ip))
				return E('span', {}, text || '-');
			var url = 'http://' + ip + '/';
			return E('a', { 'href': url, 'target': '_blank', 'rel': 'noopener noreferrer', 'style': 'font-family:var(--zfttr-mono);' }, text || url);
		};
		var mgStateText = function(s) {
			switch (s.mgmt_state) {
			case 'off': return api.pill('muted', '管理 VLAN 未启用');
			case 'probing': return api.pill('warn', '识别中');
			case 'stock': return api.pill('muted', '原厂从光猫，不下发');
			case 'declined': return api.pill('muted', '从光猫关闭了管理 VLAN');
			case 'no-iphost': return api.pill('warn', '从光猫不支持 IP host');
			case 'provisioned': return api.pill('ok', '已下发');
			case 'failed': return api.pill('err', '下发失败');
			}
			return api.pill('muted', '未知');
		};
		/* 转发表里最后一次见到的时间（只有经过 CPU 的帧会刷新） */
		var seenText = function(age) {
			if (typeof age !== 'number' || age <= 300)
				return '';
			return ' · ' + (age < 3600 ? Math.floor(age / 60) + ' 分钟前见过' : Math.floor(age / 3600) + ' 小时前见过');
		};
		var lanAddr = function(lan) {
			lan = lan || {};
			if (lan.state === 'found')
				return E('div', {}, [ '局域网地址：', ipLink(lan.address), E('span', { 'style': 'color:var(--zfttr-muted);' }, [ (lan.hostname ? ' · ' + lan.hostname : '') + seenText(lan.age) ]) ]);
			if (lan.state === 'candidates') {
				var list = (lan.candidates || []).map(function(c) {
					return E('div', {}, [ ipLink(c.ip), E('span', { 'style': 'color:var(--zfttr-muted);' }, [ ' · ' + (c.hostname || c.mac || '-') + seenText(c.age) ]) ]);
				});
				return E('div', {}, [
					E('div', { 'style': 'color:var(--zfttr-muted);' }, '该从光猫下的设备（局域网租约）：')
				].concat(list, lan.more ? [ E('div', { 'style': 'color:var(--zfttr-muted);' }, '……只显示前 8 个') ] : []));
			}
			if (lan.state === 'none')
				return E('span', { 'style': 'color:var(--zfttr-muted);' }, '未找到该从光猫下设备的 DHCP 租约');
			return E('span', { 'style': 'color:var(--zfttr-muted);' }, '未知（读不到 FTTR 转发表）');
		};
		var slaveAddr = function(s) {
			if (!s.zwrt)
				return lanAddr(s.lan);
			if (s.address)
				return E('div', {}, [ ipLink(s.address), s.hostname ? E('span', { 'style': 'color:var(--zfttr-muted);' }, [ ' · ' + s.hostname ]) : '' ]);
			/* 没有管理地址：说明原因，再给局域网查找的结果 */
			var pending = !s.mgmt_state || s.mgmt_state === 'provisioned' || s.mgmt_state === 'probing';
			var why = !pending ? '' : !s.mgmt_mac ? '从光猫未上报 PON MAC' :
				s.mgmt_state === 'provisioned' ? '已下发，等待管理子网 DHCP 租约' : '管理子网内暂无租约';
			return E('div', {}, [
				why ? E('div', { 'style': 'color:var(--zfttr-muted);' }, why) : '',
				s.lan ? lanAddr(s.lan) : ''
			]);
		};
		var slRows = (mlSlaves || []).map(function(s) {
			var name = (s.onu_id >= 0 ? ('#' + s.onu_id + ' ') : '') + (aliasBySn[s.sn] || s.sn || '-');
			return E('tr', {}, [
				E('td', {}, [ E('div', {}, [ String(name) ]), E('div', { 'style': 'color:var(--zfttr-muted);font-size:12px;' }, [ String(s.model || '-') ]) ]),
				E('td', {}, s.zwrt ? api.pill('ok', 'ZWRT') : (s.kind === 'stock' ? api.pill('muted', '原厂') : api.pill('muted', '未识别'))),
				E('td', {}, s.online ? mgStateText(s) : api.pill('muted', '离线')),
				E('td', {}, slaveAddr(s))
			]);
		});

		var newSn = E('input', { 'class': 'zfttr-input', 'placeholder': '例如 ZTEG1A2B3C4D' });
		var newAlias = E('input', { 'class': 'zfttr-input', 'placeholder': '例如 主卧从光猫' });

		var wlRows = onus.map(function(o) {
			return E('tr', {}, [
				E('td', { 'style': 'font-family:var(--zfttr-mono);' }, o.sn),
				E('td', {}, o.alias || '-'),
				E('td', {}, o.whitelisted ? api.pill('ok', '已授权') : api.pill('warn', '未授权')),
				E('td', {}, authText(o)),
				E('td', {}, [ (o.online && o.onu_id >= 0 && loidMode !== 'legacy') ? E('button', {
					'type': 'button',
					'class': 'zfttr-btn',
					'style': 'margin-right:6px;',
					'click': function(ev) {
						var btn = ev.currentTarget;
						if (btn) btn.disabled = true;
						api.oltAction({ cmd: 'reauth', onu_id: o.onu_id }).then(function(res) {
							if (btn) btn.disabled = false;
							if (res && res.ok === false)
								ui.addTimeLimitedNotification(null, E('p', {}, res.error || '重新认证失败'), 4500, 'danger');
							else
								ui.addTimeLimitedNotification(null, E('p', {}, '已重新发起 LOID 认证'), 3000, 'notice');
							self.reloadView(container);
						});
					}
				}, '重新认证') : '', E('button', {
					'type': 'button',
					'class': 'zfttr-btn zfttr-btn-danger',
					'click': function() {
						api.confirmModal('移除白名单记录', '确认移除从光猫 [' + (o.alias || o.sn) + '] 的登记与白名单记录？', '确认移除', function() {
							return api.deleteOnu({ sn: o.sn }).then(function(res) {
								if (!res || res.ok !== false) {
									ui.addTimeLimitedNotification(null, E('p', {}, '已移除白名单记录'), 3000, 'notice');
									self.reloadView(container);
								}
								return res;
							});
						});
					}
				}, '移除记录') ])
			]);
		});

		var heldBanner = (olt.hw_upstream === 'held') ? E('div', {
			'class': 'zfttr-card',
			'style': 'border-left:4px solid #d97706;background:rgba(217,119,6,0.08);padding:12px 16px;margin-bottom:14px;'
		}, [
			E('strong', {}, '光口硬件转发已由重启保护暂停（held）：'),
			E('span', {}, api.hwGuardHeldText(olt))
		]) : '';

		return E('div', { 'class': 'zfttr-root' }, [
			heldBanner,
			E('div', { 'class': 'zfttr-card' }, [
				E('div', { 'class': 'zfttr-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zfttr-title' }, 'FTTR 下行全局业务与准入配置'),
						E('div', { 'class': 'zfttr-sub' }, '配置下行伴随 OLT 开关、硬件转发、从光猫准入认证及业务透传参数')
					])
				]),
				E('div', { 'class': 'zfttr-form' }, [
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '启用 FTTR 下行光口'), enInput ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '自动桥接 fttr0 至 br-lan'), brInput ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '允许不同从光猫间二层互访'), hpInput ]),
					E('div', { 'class': 'zfttr-row' }, [
						E('label', {}, '光口硬件转发'),
						E('label', { 'style': 'display:flex;align-items:center;gap:8px;font-size:12.5px;color:var(--zfttr-muted);' }, [
							upInput,
							' 由 NPU 直接硬件转发上行单播与下行组播（组播硬件复制需开启 IGMP Snooping）；启用后 3 分钟内若异常硬复位将自动暂停保护'
						])
					]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '流氓常发光光猫自动隔离'), rgInput ]),
					E('div', { 'class': 'zfttr-row' }, [
						E('label', {}, '自动纠正第三方光猫光功率'),
						E('label', { 'style': 'display:flex;align-items:center;gap:8px;font-size:12.5px;color:var(--zfttr-muted);' }, [
							ofInput,
							' 部分第三方光猫（YHTC）上报的收发光功率偏高 30 dB，检测到读数异常时自动纠正，并在光功率旁标注“已纠偏”'
						])
					]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '从光猫准入认证模式'), authSel ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '上行带宽分配（DBA，修改后重启 FTTR 服务）'), E('div', {}, [ dbaSel, E('br'), dbaStatus ]) ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '每个从光猫保证上行带宽 (Mbps，仅硬件 DBA，0 = 原厂 1.6)'), gMbps ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '每个从光猫上行带宽上限 (Mbps，仅硬件 DBA，0 = 原厂 1230 / 2460)'), mMbps ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, 'IPTV 组播 VLAN (0=全透明透传，预留)'), iptvVid ]),
					E('div', { 'class': 'zfttr-actions' }, [
						E('button', {
							'type': 'button',
							'class': 'zfttr-btn zfttr-btn-primary',
							'click': function(ev) {
								var btn = ev.currentTarget;
								if (btn) btn.disabled = true;
								api.setGlobal({
									enabled: enInput.checked,
									auto_bridge: brInput.checked,
									hairpin: hpInput.checked,
									hw_upstream: upInput.checked,
									rogue_detect: rgInput.checked,
									onu_optical_fix: ofInput.checked,
									auth_mode: authSel.value,
									dba_mode: dbaSel.value,
									guaranteed_mbps: mbpsOut(gMbps),
									max_mbps: mbpsOut(mMbps),
									iptv_vlan: Number(iptvVid.value)
								}).then(function(res) {
									if (btn) btn.disabled = false;
									if (res && res.ok === false)
										ui.addTimeLimitedNotification(null, E('p', {}, res.error || '配置保存失败'), 4500, 'danger');
									else {
										ui.addTimeLimitedNotification(null, E('p', {}, (res && res.restarted) ?
											'DBA 模式已更改，FTTR 服务正在重启，从光猫会重新注册' : 'FTTR 全局业务配置已生效'), 3000, 'notice');
										self.reloadView(container);
									}
								}).catch(function(err) {
									if (btn) btn.disabled = false;
									ui.addTimeLimitedNotification(null, E('p', {}, (err && err.message) ? err.message : String(err)), 4500, 'danger');
								});
							}
						}, '保存并应用')
					])
				])
			]),
			E('div', { 'class': 'zfttr-card' }, [
				E('div', { 'class': 'zfttr-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zfttr-title' }, 'LOID 认证'),
						E('div', { 'class': 'zfttr-sub' }, '通过 SN 准入后，再按从光猫上报的 LOID（逻辑标识）和密码决定是否放行业务。认证通过前，从光猫只保留 OMCI 管理通道，不转发任何数据。')
					])
				]),
				(olt.loid_invalid || cfg.loid_auth === 'invalid') ? E('div', {
					'style': 'border-left:4px solid #dc2626;background:rgba(220,38,38,0.08);padding:10px 14px;margin-bottom:12px;'
				}, 'LOID 认证设置无效：新接入的从光猫只保留管理通道，不会放行业务。请检查后重新保存下面的设置。') : '',
				E('div', { 'class': 'zfttr-form' }, [
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '认证模式'), laSel ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, 'LOID 预设'), lpSel ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, 'LOID（自定义预设时使用）'),
						cfg.loid_valid === false ? E('div', {}, [ loidIn,
							E('div', { 'style': 'font-size:12.5px;color:var(--zfttr-muted);' },
								'已保存的 LOID 不合法（最长 24 个可打印 ASCII 字符），保存前请改正') ]) : loidIn ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, 'LOID 密码（自定义预设时使用，留空保存即清除）'), lpwIn ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '读取 LOID 的实体'), lmSel ]),
					E('div', { 'class': 'zfttr-row' }, [
						E('label', {}, '拒绝重复的 LOID'),
						E('label', { 'style': 'display:flex;align-items:center;gap:8px;font-size:12.5px;color:var(--zfttr-muted);' }, [ ldInput, ' 同一个 LOID 只放行一台从光猫（电信 FTTR 预设下所有从光猫的 LOID 相同，此项不生效）' ])
					]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '被拒绝后的重试间隔（秒，每次加倍，最长 600）'), lrIn ]),
					E('div', { 'class': 'zfttr-sub', 'style': 'margin:6px 0 10px;' }, 'ZWRT 从光猫默认上报 LOID subGateway、密码 0000000000，可在从光猫上用 pon.main.fttr_loid / fttr_loid_password 修改。只有确认上级是 ZWRT 主光猫时才上报这组值，运营商 OLT 下仍上报运营商 LOID。开启 LOID 认证后，主光猫在读取前先表明身份，看不到从光猫的运营商 LOID。保存后，已在线的从光猫会重新注册，并按新规则认证。'),
					E('div', { 'class': 'zfttr-actions' }, [
						E('button', {
							'type': 'button',
							'class': 'zfttr-btn zfttr-btn-primary',
							'click': function(ev) {
								var btn = ev.currentTarget;
								if (btn) btn.disabled = true;
								api.setLoid({
									loid_auth: laSel.value,
									loid_profile: lpSel.value,
									loid: loidIn.value,
									loid_password: lpwIn.value,
									loid_me: lmSel.value,
									loid_dup_check: ldInput.checked,
									loid_retry_sec: Number(lrIn.value)
								}).then(function(res) {
									if (btn) btn.disabled = false;
									if (res && res.ok === false)
										ui.addTimeLimitedNotification(null, E('p', {}, res.error || 'LOID 认证设置保存失败'), 4500, 'danger');
									else {
										ui.addTimeLimitedNotification(null, E('p', {}, 'LOID 认证设置已生效'), 3000, 'notice');
										self.reloadView(container);
									}
								}).catch(function(err) {
									if (btn) btn.disabled = false;
									ui.addTimeLimitedNotification(null, E('p', {}, (err && err.message) ? err.message : String(err)), 4500, 'danger');
								});
							}
						}, '保存 LOID 设置')
					])
				])
			]),
			E('div', { 'class': 'zfttr-card' }, [
				E('div', { 'class': 'zfttr-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zfttr-title' }, '管理 VLAN'),
						E('div', { 'class': 'zfttr-sub' }, '主光猫通过 OMCI 向从光猫下发一个管理 VLAN，并在该 VLAN 上提供独立的小子网和 DHCP。ZWRT 从光猫在这个 VLAN 上获取管理地址，可直接 ssh 或打开网页管理，与用户局域网隔离。')
					])
				]),
				mgPresent ? '' : E('div', { 'class': 'zfttr-sub', 'style': 'margin:0 0 10px;' }, '当前配置中还没有管理 VLAN 设置，下面显示的是默认值，保存后创建。'),
				E('div', { 'class': 'zfttr-form' }, [
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '启用管理 VLAN'), mkCheck(mgEn, '向从光猫下发管理 VLAN，并在主光猫上提供管理子网') ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '管理 VLAN ID (2..4094)'), mgVid ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '主光猫管理地址'), mgIp ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '子网掩码'), mgMask ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '允许局域网访问'), mkCheck(mgLan, '局域网电脑可打开从光猫的管理网页（经主光猫转发并做地址转换）') ]),
					E('div', { 'class': 'zfttr-sub', 'style': 'margin:6px 0 10px;' }, '管理 VLAN ID 不能是局域网已在使用的 VLAN，也不能是系统保留的 59..62。DHCP 地址池为子网内的 .100 到 .199，所以掩码最长 /24。修改 VLAN ID 或开关后，在线的从光猫会重新下发配置。'),
					E('div', { 'class': 'zfttr-actions' }, [
						E('button', {
							'type': 'button',
							'class': 'zfttr-btn zfttr-btn-primary',
							'click': function(ev) {
								var btn = ev.currentTarget;
								var vid = Number(mgVid.value);
								if (!(vid >= 2 && vid <= 4094 && Math.floor(vid) === vid)) {
									ui.addTimeLimitedNotification(null, E('p', {}, '管理 VLAN ID 需为 2..4094 的整数'), 4500, 'danger');
									return;
								}
								if (!validIp(mgIp.value.trim())) {
									ui.addTimeLimitedNotification(null, E('p', {}, '主光猫管理地址不是有效的 IPv4 地址'), 4500, 'danger');
									return;
								}
								if (btn) btn.disabled = true;
								api.setMgmt({
									enabled: mgEn.checked,
									vid: vid,
									ipaddr: mgIp.value.trim(),
									netmask: mgMask.value,
									lan_access: mgLan.checked
								}).then(function(res) {
									if (btn) btn.disabled = false;
									if (res && res.ok === false)
										ui.addTimeLimitedNotification(null, E('p', {}, res.error || '管理 VLAN 设置保存失败'), 4500, 'danger');
									else {
										ui.addTimeLimitedNotification(null, E('p', {}, '管理 VLAN 设置已保存'), 3000, 'notice');
										self.reloadView(container);
									}
								}).catch(function(err) {
									if (btn) btn.disabled = false;
									ui.addTimeLimitedNotification(null, E('p', {}, (err && err.message) ? err.message : String(err)), 4500, 'danger');
								});
							}
						}, '保存管理 VLAN 设置')
					])
				]),
				E('div', { 'class': 'zfttr-sub', 'style': 'margin:14px 0 8px;' }, mgIfText),
				E('div', { 'class': 'zfttr-table-wrap' }, [
					E('table', { 'class': 'zfttr-table' }, [
						E('thead', {}, E('tr', {}, [ E('th', {}, '主机名'), E('th', {}, 'IP 地址'), E('th', {}, 'MAC 地址'), E('th', {}, '管理网页') ])),
						E('tbody', {}, mlRows.length ? mlRows : [
							E('tr', {}, E('td', { 'colspan': 4, 'style': 'text-align:center;color:var(--zfttr-muted);padding:16px;' }, '管理子网内暂无 DHCP 租约'))
						])
					])
				]),
				mlSlaves ? E('div', { 'class': 'zfttr-sub', 'style': 'margin:14px 0 8px;' }, '各从光猫的管理地址：ZWRT 从光猫在管理 VLAN 上获取地址；原厂从光猫不下发管理 VLAN（ZWRT 从光猫没有管理地址时也一样），按主光猫学到的该从光猫下的 MAC 从局域网 DHCP 租约中尽力匹配，主机名含型号的作为其地址。') : '',
				mlSlaves ? E('div', { 'class': 'zfttr-table-wrap' }, [
					E('table', { 'class': 'zfttr-table' }, [
						E('thead', {}, E('tr', {}, [ E('th', {}, '从光猫'), E('th', {}, '类型'), E('th', {}, '管理 VLAN 状态'), E('th', {}, '地址') ])),
						E('tbody', {}, slRows.length ? slRows : [
							E('tr', {}, E('td', { 'colspan': 4, 'style': 'text-align:center;color:var(--zfttr-muted);padding:16px;' }, '暂无从光猫，或 FTTR 下行光口未启用'))
						])
					])
				]) : ''
			]),
			E('div', { 'class': 'zfttr-card' }, [
				E('div', { 'class': 'zfttr-head' }, [
					E('div', {}, [
						E('h3', { 'class': 'zfttr-title' }, '普通 GPON 光猫兼容与接收诊断（高级）'),
						E('div', { 'class': 'zfttr-sub' }, '用于排查非 ZTE FTTR 的普通 GPON 光猫接不上的问题。默认值与原来的行为相同，不了解时请保持默认。诊断计数可用 ubus call zte.fttr status 查看（urx 一项）。')
					])
				]),
				E('div', { 'class': 'zfttr-sub', 'style': 'margin:0 0 10px;' }, rxModeText),
				E('div', { 'class': 'zfttr-form' }, [
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '调试日志'), mkCheck(dbgInput, '记录 CRC 错误 PLOAMu 的原始 info3/info4，以及每轮的上行接收计数') ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '原生接收配置档（仅原生 1.244G）'), unSel ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, 'wincfg 覆盖值（仅原生 1.244G）'), unWin ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, 'ponrst 覆盖值（仅原生 1.244G）'), unRst ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '测距前 T3 前导字节（仅原生 1.244G）'), t3pIn ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '测距后 T3 前导字节（仅原生 1.244G）'), t3rIn ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '按收到的 burst 保活'), mkCheck(kaInput, '没有 PLOAMu 和 OMCI 时，接收端计到从光猫的 burst 也算在线；回过 OMCI 的从光猫若在 O5 里 120 秒没有 OMCI 应答，仍会下线（默认关闭）') ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, '测距后请求密码'), mkCheck(pwInput, '发送 Request_Password，从光猫回的密码原样写入日志和 ubus 状态（默认关闭）') ]),
					E('div', { 'class': 'zfttr-row' }, [ E('label', {}, 'O5 无上行提前去激活（仅原生 1.244G）'), mkCheck(wdInput, '进入 O5 后 10 秒内既没有 burst，也没有 PLOAM/OMCI 应答时，提前让其重新注册（默认开启）') ]),
					E('div', { 'class': 'zfttr-sub', 'style': 'margin:6px 0 10px;' }, '原生接收配置档和 wincfg/ponrst 覆盖值只在 zte-fttrd 启动时写入，改动这三项后保存会重启服务，已在线的从光猫会重新注册；其余选项保存后直接生效，不会重启。改回 legacy 即可恢复原来的寄存器值。'),
					E('div', { 'class': 'zfttr-actions' }, [
						E('button', {
							'type': 'button',
							'class': 'zfttr-btn zfttr-btn-primary',
							'click': function(ev) {
								var btn = ev.currentTarget;
								if (btn) btn.disabled = true;
								api.setReceiver({
									debug: dbgInput.checked,
									urx_native_profile: unSel.value,
									urx_native_wincfg: unWin.value.trim(),
									urx_native_ponrst: unRst.value.trim(),
									t3_preranged: String(t3pIn.value || '').trim(),
									t3_ranged: String(t3rIn.value || '').trim(),
									keepalive_by_burst: kaInput.checked,
									request_password: pwInput.checked,
									o5_burst_watchdog: wdInput.checked
								}).then(function(res) {
									if (btn) btn.disabled = false;
									if (res && res.ok === false)
										ui.addTimeLimitedNotification(null, E('p', {}, res.error || '接收诊断设置保存失败'), 4500, 'danger');
									else {
										ui.addTimeLimitedNotification(null, E('p', {}, (res && res.restarted) ? '接收诊断设置已保存，zte-fttrd 正在重启' : '接收诊断设置已生效'), 3000, 'notice');
										self.reloadView(container);
									}
								}).catch(function(err) {
									if (btn) btn.disabled = false;
									ui.addTimeLimitedNotification(null, E('p', {}, (err && err.message) ? err.message : String(err)), 4500, 'danger');
								});
							}
						}, '保存接收诊断设置')
					])
				])
			]),
			E('div', { 'class': 'zfttr-card' }, [
				E('div', { 'class': 'zfttr-head' }, [ E('h3', { 'class': 'zfttr-title' }, '预设从光猫白名单与房间别名') ]),
				E('div', { 'class': 'zfttr-actions', 'style': 'margin-bottom:12px;' }, [
					E('div', { 'style': 'flex:1;min-width:180px;' }, newSn),
					E('div', { 'style': 'flex:1;min-width:160px;' }, newAlias),
					E('button', {
						'type': 'button',
						'class': 'zfttr-btn zfttr-btn-primary',
						'click': function(ev) {
							var btn = ev.currentTarget;
							if (btn) btn.disabled = true;
							api.saveOnu({ sn: newSn.value, alias: newAlias.value, whitelisted: true }).then(function(res) {
								if (btn) btn.disabled = false;
								if (res && res.ok === false) {
									ui.addTimeLimitedNotification(null, E('p', {}, res.error || '添加白名单失败'), 4500, 'danger');
								} else {
									newSn.value = '';
									newAlias.value = '';
									ui.addTimeLimitedNotification(null, E('p', {}, '已添加白名单节点'), 3000, 'notice');
									self.reloadView(container);
								}
							}).catch(function(err) {
								if (btn) btn.disabled = false;
								ui.addTimeLimitedNotification(null, E('p', {}, (err && err.message) ? err.message : String(err)), 4500, 'danger');
							});
						}
					}, '添加白名单节点')
				]),
				E('div', { 'class': 'zfttr-table-wrap' }, [
					E('table', { 'class': 'zfttr-table' }, [
						E('thead', {}, E('tr', {}, [ E('th', {}, '序列号 (SN)'), E('th', {}, '房间别名'), E('th', {}, '白名单状态'), E('th', {}, 'LOID 认证'), E('th', {}, '操作') ])),
						E('tbody', {}, wlRows.length ? wlRows : [
							E('tr', {}, E('td', { 'colspan': 5, 'style': 'text-align:center;color:var(--zfttr-muted);padding:16px;' }, '暂无白名单登记记录'))
						])
					])
				])
			])
		]);
	},

	render: function(r) {
		var container = E('div');
		dom.content(container, this.renderBody(r[0], container, r[1]));
		return container;
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
