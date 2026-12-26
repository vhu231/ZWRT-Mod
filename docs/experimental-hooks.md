# 默认关闭的实验性口子（只展示接口，不实际使用）

本文列出 ZWRT-Mod 里所有"留了口子、默认不启用"的自研硬件路径。

规则（用户 2026-12-19 定）：原厂固件里没有对应硬件路径的自研功能，代码照常编译进固件，但默认不武装：

- 不手动打开就不生效；
- 关闭时不往 PPU 写任何东西；
- 槽位照样登记保留，以后有人要用可以自己接着做。

这些口子都**没有上台架验证**。验收只检查一件事：**关闭状态下没有任何效果**（PPU 镜像、流表行为、计数都和没有这个补丁时一样）。验收时不会打开它们。

下文的开关都是内核模块参数，没有 uci 选项，也没有 LuCI 界面。用 `echo` 写 sysfs 只在本次开机有效，重启后回到默认值。

本轮有三项从口子转成了默认开启的正式功能：FTTR 硬件 DBA、有线同口路由回环、带标签 LAN/PON 转 Wi-Fi（D-21 tagged）。它们不再属于"关闭 = 无影响"的口子，说明见文末[《已转为正式功能（本轮）》](#已转为正式功能本轮)。

## 一览

| 口子 | 补丁 | 开关（默认值） | PPU 槽位 | 状态 |
|---|---|---|---|---|
| 路由组播硬件复制 `zfp-mcast-route` | 751 | `npu.mcast_route_hw`（0） | Zone E2A `11680..11703`；OEM `PC 1662`、`1837` 挂钩，`PC 1714` 改 clr=1 | 未实机验证，默认不启用，仅展示接口 |
| 6in4 / 6rd 双向硬件转发 `zfp-6in4` | 762 + 763 | `nf_flow_table.hw_6in4`（N）+ `fnoffload.tun_6in4_offload`（N，仅 ZX279133） | Zone E2A `11448..11563`（登记 `11448..11575`）；挂钩 `PC 42`、`591`、`288`、`5718` | 未实机验证，默认不启用，仅展示接口 |
| USB WAN 经 vport 47 直出 | 771 | `npu.usb_wan_egress`（`loop`） | `zfp-usb` Zone E2A `11136..11163`、Disp1936 `PC 5317` 槽；vport 47 保留 | 未实机验证，默认不启用，仅展示接口 |
| 隔离 Wi-Fi VAP 留在硬件桥（D-21 isolated） | 797-01 | `npu.wifi_d21_isolated`（N） | Zone E2A `11608..11627`（登记 `11608..11671`）；改 `zfp-l2b-wifi` 第 11 字（`PC 11111`） | 未实机验证，默认不启用，仅展示接口 |

## 751 `zfp-mcast-route`：路由组播硬件复制

- **做什么**：对 ipmr 默认表里的路由组播（例如 `zte-iptv-omcproxy` 建的 MFC），用 740/750 的原生组播复制在 PPU 里转发。每个副本都做单播快转对路由帧做的事：SMAC 换成路由器 MAC，IPv4 TTL 减 1，更新头校验和。这几条指令照抄单播快转的 OEM `PC 187/188`、`235..242`。TTL ≤ 1 的副本走 OEM 例外出口 `PC 4226`。
- **为什么只是口子**：原厂没有路由组播卸载。原厂 `igmp_proxy` / `mld_proxy` 只用软件 MFC；原厂各 `.ko` 都不碰 ipmr；原厂组播出口 ACL 改不了 SMAC 和 TTL。这是自研路径，没有上台架验证。默认情况下路由组播留在 CPU。
- **开 / 关**：
  - 开：`echo 1 > /sys/module/npu/parameters/mcast_route_hw`
  - 关：`echo 0 > /sys/module/npu/parameters/mcast_route_hw`。最后一个路由组移除后摘钩；PPU 重载时也会清掉。
  - 查看：debugfs `mcast` 里的 `route=`、`hooked=`、`events=`、`skipped_route=`，路由组会单独标出。
- **PPU 槽位**：Zone E2A `11680..11703`，在组播块 `11672..11703` 里面。其它模块不得再改 OEM 块 `1660..1663`、`1712..1715`、`1836..1839`。
- **打开后写什么**：
  - 先写 `11680..11703` 的程序，路由器 MAC 作为立即数写在程序里；
  - 确认 `PC 1662`、`1714`、`1837` 还是 OEM 原字之后，把 `1662`、`1837` 改成跳到程序，`1714` 改成 clr=1；
  - 硬件组的成员字带 bit 31（SDT `0x03`），标记"这个副本要做路由改写"；
  - 注册 ipmr FIB notifier；已进硬件的 MFC 置 `MFC_OFFLOAD`，每 2 s 刷新 lastuse 和包计数，防止 `zte-iptv-omcproxy` 的 300 s 空闲检查误删。
  - 为 0 时 notifier 都不注册，PPU 里什么都不写。
- **已知限制**：
  - 只做 IPv4；ip6mr 路由留在 CPU。
  - 入口 VIF 必须是 WAN/PON 网卡，而且不是网桥成员；所有出口 VIF 的 TTL 阈值为 1，并且 MAC 相同。PPU 只放得下一个路由器 MAC，从别的 MAC 出去的路由留在 CPU。
  - 出口网桥要开 snooping 并且有 querier；本机加入、源过滤的组不做。
  - 入口接口上还有第二个本地监听者（msd、udpxy）时，这条路由留在 CPU。
- **状态**：未实机验证，默认不启用，仅展示接口。

## 762 / 763 `zfp-6in4`：6in4 / 6rd（sit）双向硬件转发

- **做什么**：
  - 762 让 `nf_flow_table` 把经过 sit 网卡的流交给硬件驱动：封装方向带 IPv4 `TUNNEL_ENCAP`，解封装方向带外层端点的 `ENC_IPV4_ADDRS` 精确匹配键。
  - 763 让 fnoffload 接收这两类规则，并按需装载 `zfp-6in4` PPU 程序。
  - 入口：认 protocol 41、IHL 5、不分片、外层 tot_len ≥ 60、已武装的外层端点，跳过外层头后进原厂内层 IPv6 路径 `PC 2920`（查表；未命中经例外 `0x54` 上送 CPU）。
  - 出口：WANID 4in6 模式 3，借用原厂 4in6 插头序列（`3080..3094`）腾出 20 字节，写入外层 IPv4 模板和目的地址，用原厂 VXLAN-WAN 封装的增量校验和指令（`3730..3738`）补 tot_len 和头校验和。
  - 方向按 WANID 判断（上行 0..15、下行 16..31，即 `r38[28]`）：下行（解封装）表项从不封装，入口解过封装的帧只改以太类型，其他命中它的帧（例如 WAN 来的原生 IPv6）原样发出；上行表项一律封装，入口解过封装的帧（LAN 发给隧道端点的 proto 41）也重新封装回隧道，并清掉 `r10[26]`，和软件 sit 的结果一致。
- **为什么只是口子**：原厂微码不查 6RD 表、不比较 IP proto 41，原厂驱动也不写这些表，所以原厂没有 6in4 / IPIP 硬件卸载（评估见 [`tunnel-and-cpu-paths.md`](tunnel-and-cpu-paths.md#原厂隧道硬件卸载评估g262026-12-19)）。按规则这类隧道只走软件快转。双向代码已经写好，保留成默认关闭的口子，没有上台架验证。
- **开 / 关**：两个参数都置 1 才启用，任一为 0 就不下发：
  - 开：
    `echo 1 > /sys/module/nf_flow_table/parameters/hw_6in4`
    `echo 1 > /sys/module/fnoffload/parameters/tun_6in4_offload`
  - 只支持 ZX279133：程序的指令字只对 ZX279133 有效。在 ZX279132 上把 `tun_6in4_offload` 写成 1 会返回 `EOPNOTSUPP`（`Operation not supported`），内核日志记一行，参数保持 N（797-27）。只用上面的 sysfs 开关，不要写成 fnoffload 的加载参数：在 ZX279132 上被拒的加载参数会让整个 `fnoffload.ko` 加载失败，所有流表硬件卸载都没有了。
  - 关：把任一参数写回 0。之后不再接收新的 6in4 规则；已经在硬件里的 6in4 规则要等对应的流删除，最后一条删除时摘钩，范围回到 IDLE。
  - 查看：fnoffload CTL 摘要里的 `tun6in4 enc_flows= dec_flows= enc_pkts= dec_pkts= armed= users= arms= disarms= refused_stale= refused_busy= hook_lost=` 一行，以及 `/proc/net/nf_flowtable_hw` 里的拒绝原因。
- **PPU 槽位**：程序在 Zone E2A `11448..11563`，登记范围 `11448..11575`，`11564..11575` 保留。挂钩点 `PC 42`、`591`、`288`、`5718`。`591` 只把带 WAN 口标志（`r11.17`）的帧送进程序：多口机型上 LAN、Wi-Fi、UNI 56/57 的帧也经过 591，不匹配的帧会从原厂 `PC 2977` 回到 43 而不是 592，绕过 `zfp-l2b`（797-23）。
- **打开后写什么**：第一条 6in4 规则下发时，先把每个挂钩点、以及程序要复制或跳入的每个原厂字和原厂镜像比对，任何一处不同就拒绝（计 `refused_stale`）；比对通过才写 `11448..11563` 并挂钩。另外写这条隧道的 WANID（SDT `0x02`，模式 3）、SDT `0x14` 外层 IPv4 模板（含预算好的头校验和）和 SDT `0x15` 目的地址，以及流表项。关闭时每条 6in4 规则在写表之前就被拒绝，挂钩点保持原厂字，范围保持 IDLE。
- **已知限制**：
  - 同一时间只支持一条隧道（第二条计 `refused_busy`）。
  - PPPoE WAN 和带 VLAN 的 WAN 不卸载：程序没有 PPPoE 分支，只剥 14 字节二层头。
  - 除 591 的 WAN 口标志外，不检查外层帧从哪个口进来（PON、USB、GE WAN 的入口口号没有台架数据，无法写死），也不检查外层头校验和（这份微码里没找到硬件校验和有效位）。按上面的方向规则，LAN 发来的 proto 41 最后的去向与软件 sit 相同。
  - 内核的硬件流是双向的（`NF_FLOW_HW_BIDIRECTIONAL`），任一方向下发失败，整条流都留在软件。
  - **PC 2958 检查**：4-Bulk DDR Miss-Chain 会改写 `PC 2958` 的未命中目标。763 对这个字同时接受原厂字和 DDR 链改写后的字（按芯片现算，并用 `static_assert` 钉在 741 的值上），所以 DDR 链装载时也能武装。分析和实现见 [`tunnel-and-cpu-paths.md` 的"6in4 与 PC 2958"一节](tunnel-and-cpu-paths.md#6in4-与-pc-2958)。打开时要补测：表项落在 DDR bulk 里的解封装流应计为硬件命中，而不是上送 CPU。
  - 微码复位（`mcode_restore`）整块写回 block 588 时会连带抹掉 `PC 591` 的挂钩。763 在已武装状态下每次下发新规则时检查全部四个挂钩点（`42`、`591`、`288`、`5718`），任何一处丢了就计 `hook_lost`、摘掉剩下的挂钩，再重新比对、武装。正常拆除路径会先清空流表（先摘钩），下次准备时全量重载。
- **状态**：未实机验证，默认不启用，仅展示接口。

## 771：USB WAN 经 vport 47 直出

- **做什么**：USB WAN 出方向（LAN → USB）原来走 SMAC0，进内部 GE PHY 10 环回，由端口 0 的 SSCH 整形，速率封顶约 940 Mbit/s。GE 口占着 SMAC0 的板子（例如 G100P 的 lan5）原来整个 USB 卸载都跳过，USB WAN 走 CPU。直出模式让流以 vport 47 为出口，像 Wi-Fi WAN vport 那样由 `zfp-wifi-tx` 打 `WF` 标记后经 IDM 交给 USB 网卡。WOE 占着 `PC 4842` 时，PPU 会把它当 Wi-Fi TX 未命中（trap `0x64`）上送，驱动同样接住。
- **为什么只是口子**：原厂固件没有 USB WAN；直出路径没有上台架验证。用户决定"不需要 USB 接网卡，留着、注释掉、留个口子"。
- **开 / 关**：`/sys/module/npu/parameters/usb_wan_egress` 取以下四个值之一：
  - `loop`（默认）：SMAC0 空闲的板子走 SMAC0 环回，和加这个补丁之前一样；其余板子 USB WAN 走 CPU；
  - `auto`：SMAC0 空闲时环回，否则直出；
  - `direct`：直出（实验）；
  - `off`：USB WAN 一律走 CPU。
  - 开：`echo direct > /sys/module/npu/parameters/usb_wan_egress`；关：`echo loop > /sys/module/npu/parameters/usb_wan_egress`。
  - 查看：debugfs `zx279133-usb` 里的 `egress=`、`mode=`、`direct_active=`、`smac0_free=`、`d22_loaded=`、`direct_wf_pkts=`、`direct_trap_pkts=`。
- **PPU 槽位**：`zfp-usb` Zone E2A `11136..11163`（D22 程序，没有空闲 SMAC0 的板子只跑入口那一半 `11148..11163`），Disp1936 的 `PC 5317` 槽改为 USB CBR；vport 47 保留给 USB WAN。没有新增 E2A 槽位。
- **打开后写什么**：USB WAN 流的硬件表项以 vport 47 为出口；`zfp-usb` 程序和 `PC 5317` 槽见上。
- **已知限制**：
  - 直出没有环回，也就没有 940 Mbit/s 上限，但也没有端口 0 的硬件整形，改由 USB 网卡的软件 qdisc 管速率。
  - **关闭时是否写 PPU**：D22 程序的装载条件是 `zx279133_usb_ppu_wanted()`：板子支持 USB 卸载，并且 SMAC0 空闲（和加这个补丁之前一样）或模式为 `auto` / `direct`。所以没有空闲 SMAC0 的板子（G100P）在默认 `loop`（以及 `off`）下不写 `11136..11163`，也不改 `PC 5317` 槽，PPU 镜像和不打这个补丁时一样。
  - 这类板子上运行时改成 `auto` / `direct`，要到下次微码装载才生效（或者作为模块参数在加载时传入）；在那之前 USB WAN 仍走 CPU。运行时从 `direct` 切回 `loop`，已经写进去的 D22 字留到下次装载。
- **状态**：未实机验证，默认不启用，仅展示接口。

## 797-01 `zfp-l2b-wifi-iso`：隔离 Wi-Fi VAP 留在硬件桥

- **做什么**：同一个网桥里有两个及以上 `isolate 1`（`BR_ISOLATED`）的 MT7916 WOE VAP 时，让它们留在硬件二层桥里。`zfp-l2b-wifi` 第 11 字从 `JMP 4842` 改成跳到 `11608`，在那里按原厂 `PC 4737..4741` / `4864..4868` 的写法查 SDT `0x65` 的源、目的 VAP：两边都带隔离位 r36[24] 就在 PPU 里丢弃（`4256`），查不到上送 CPU，其余回到 `4842`。
- **为什么只是口子**：原厂把隔离站点的 Wi-Fi 入口交给 CPU（`PC 4745 → 4774 → trap 0x21`，WorkMode 3 除外）。这是自研路径，没有上台架验证。默认隔离 VAP 不进硬件二层桥。
- **开 / 关**：`echo 1 > /sys/module/npu/parameters/wifi_d21_isolated` 打开，写 0 关闭。写参数会触发 l2br 重新发现。查看：debugfs `zx279133_wifi` 的 policy 行里的 `d21_isolated` 和 `iso_drop_hw`。
- **PPU 槽位**：Zone E2A `11608..11627`，登记 `11608..11671`（`11628..11671` 保留）；另改 `zfp-l2b-wifi` 第 11 字（`PC 11111`）。
- **打开后写什么**：l2br 发现、端口解析和学习路径都会接纳隔离的 MT7916 WOE VAP（动态 vport 16..46，不含 Mesh 回程），每个槽位统计自己的隔离 VAP 数；同桥有两个及以上隔离 VAP 时写 `11608..11627` 并改第 11 字。摘钩时每次重编程都先恢复 `PC 607`，第 11 字先回到 `JMP 4842` 再清块；只有写过才清，微码重载会清掉状态。关闭时 `11608..11627` 从不写入，驱动和 PPU 镜像与没有这个补丁时一样。
- **已知限制**：
  - 只对 MT7916 WOE VAP 有效（AV5），其它隔离端口仍不进硬件桥。
  - 同 VAP 流量仍被 `zfp-l2b` 的同口检查上送；泛洪和未知 DA 仍走 CPU。所以隔离↔隔离在硬件里永远不会转发。
- **状态**：未实机验证，默认不启用，仅展示接口。

## 看过但不算口子的默认关闭开关

下面这些开关默认也是关闭（或者只在特定配置下打开），但不属于"原厂没有、留口子"这一类，列在这里，方便核对"全部"是否列全。

| 开关 | 补丁 / 来源 | 为什么不算口子 |
|---|---|---|
| `fnoffload.experimental_nat66`、`fnoffload.experimental_police`、`fnoffload.experimental_mac_limits`、`npu.experimental_sqm` | 380 / 360（本轮之前已有） | 本轮之前就有的可选功能，模块参数默认 N。SQM 和客户端限速由 `sqm-npu-policy`、`zte-core` 在用户启用功能时经 NPU ioctl 打开对应的标志（`ZTE_NPU_QOS_F_SQM_ENABLED`、`ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED`）；`experimental_nat66`、`experimental_police` 没有软件包去设。不是本轮的口子 |
| `npu.tun_classify`（`zfp-tun-class`，Zone E2B `11868..11879`） | 737（本轮之前已有） | 本轮之前就有的 TUN 旁路预分类，权限 0444，只能在加载时设置，默认关闭；`npu.tun_dport_hw`（默认 Y）启用时由 `zfp-tun-dport` 代替；不是本轮的口子 |
| `police_burst_unit`、`experimental_vid_key`、`experimental_vlan`、`experimental_4in6_pppoe` | 380 / 340 / 737 | 一个是限速令牌单位的取值参数，其余是旧名字的兼容别名，不是独立功能 |
| `fnoffload.zcam_first` | 746 | 4-Bulk 放置顺序（ZCAM 先 / DDR 先）的 A/B 开关，用于验收对比，不是新硬件路径 |
| `npu.l2br_punt_stats` | 746 | L2B 上送原因计数，纯驱动侧诊断，不占 PPU 槽位 |
| `npu.wifi_hairpin_cpu` | 780 | 默认 N 就是原厂行为（同 VAP 单播硬件转发）；置 Y 是退回 CPU 的兜底 |
| `npu.mcast_fttr` | 740 | 由 `zte-fttrd` 按 FTTR 状态写入，不是手动口子 |
| `npu.mcast_cpu_copy` | 750 | 默认 1（用户决定"开着去验收"），自研但默认开启 |
| `fnoffload.tunnel_sw_members`、firewall4 `flow_offloading_tunnels`；`nf_flow_table.tun_fastpath`、`fnoffload.tun_sw_members` | 319 / 736 / 737 / 741 / fw4 007（上游实现） | 前两个默认开启：内核隧道网卡作为 flowtable 纯软件成员，不是硬件路径；后两个管用户态 `/dev/net/tun` 网卡，上游默认关闭 |
| uci `zte_fttr.global.omci_model`（`auto`） | `zte-fttrd`（`omci_olt.c`） | 诊断开关，给"上线正常但不通数据"的原厂从猫用。`stock`：只对 MIB 里有原厂私有 ME 的从猫，按原厂主猫的内容和顺序下发 PLOAM / OMCI，另加本机内核固定要用的 GEM `0x0ffd`、`0x0ffe`（原厂没有）；ZWRT 从猫和判断不了的从猫 OMCI 内容不变，只是数据 Alloc-ID（和数据授权）推迟到 MIB 上传之后，没有应答时补发两次。`/etc/init.d/zte-fttrd reload` 生效，已确认的原厂从猫会重新下发一次业务。生效情况看 `ubus call zte.fttr status` 里每台从猫的 `omci_model`、`stock_slave`、`mib_data_sync`。G1615 用它能正常收发数据（G7615AV5 主猫实测）；有没有用，还没在有问题的从猫上证实 |
| `ubus call zte.fttr omci_get`、`omci_pm` | `zte-fttrd`（`omci_olt.c`） | 诊断方法，不调用就没有影响。`omci_get {onu_id, me, inst, mask[, action]}` 只读：发一条 Get（`action` 73，默认）或 Get current data（92），参数都用十进制。`omci_pm {onu_id[, enable]}`：`enable:true` 在从猫里只新建 ME 341（数据 GEM）和 ME 296（LAN1）两个计数实例并读数，不带 `enable` 只读数，`false` 删除；重新下发业务后实例就没了，`state` 会说明。G1615 约 30 秒才刷新一次计数（按固件分析，其他从猫未知），两次读数隔 70 秒以上；有的从猫对不支持的 ME 也回 `result` 0，计数全是 0 时不能当作没有流量。下发业务期间返回 busy |
| `npu.woe_tcf_mode` | 428 | 默认 `-1`（按 DT `zte,woe-tcf-queue-mode` 决定：G100P 启用原厂 TCF 队列模式，AV5 保持 EXT 模式）；`0`/`1` 供台架强制切换 A/B 对比，不是未验证口子 |
| `npu_pon.l2br_gpon_untagged_auto` | 770 | 默认 `Y`（原厂同款无标签 GPON L2 桥自动发现开关，另有旧用户态强制开关 `npu_pon.l2br_gpon_untagged` 默认 `N`、补丁 `737`/`770`），供排障关闭回退，不是留口子 |

另外，下面这些自研功能经用户决定**默认开启**，不在本文范围，说明见 [README](../README.md)：

- FTTR mini-OLT 一组：反射保护、配置了才生效的从猫隔离、Q5 优先队列（`fttr_prio=2`，只放 SQM Q0 和未分类的 DSCP ≥ CS5 / PCP ≥ 5 CPU 帧，限速 50 Mbit/s）、OMCI 走 Q7、CPU 帧分类；
- 组播：snooping、querier 门控、mrouter 不阻塞、mcgem 按 DA 分流、CPU 副本投递；
- WOE 重排序自动回到硬件和看门狗；
- 有线 G19 / G22 / G23；
- FTTR FDB 1024。

## 已转为正式功能（本轮）

下面三项以前列在本文的口子清单里（D-21 tagged、同口 LAN 回环默认关闭；DBA 只有设计方向），用户决定转为正式功能，**默认开启**；其中硬件 DBA 随上游（#502）改为默认关闭（`static`）。台架情况：测试版上 G7615AV5 和 G100P 两台主光猫都在用硬件 DBA 运行，没有退回静态平分，但多台从光猫之间的带宽分配没有专项测过；同口路由回环和 D-21 tagged 随固件默认开启，都**没有专项实测**。各功能"验收"一条列的项目还没有逐项做完。三项都保留了关闭开关，关掉后回到以前的行为。

| 功能 | 补丁 / 包 | 开关（默认值） | 原厂 | 验收 |
|---|---|---|---|---|
| FTTR mini-OLT 硬件 DBA（ZX201 SR-DBA） | `zte-fttrd`（`zx201_dba.c`、`zx201_olt.c`），`luci-app-zte-fttr` | uci `zte_fttr.global.dba_mode`（`static`） | **照原厂** | 统一验收：门槛 0 + T1..T8 |
| 有线同口路由回环（NAT loopback、单口多子网 / 多 VLAN） | 746（参数）、755（UNI 56 例外；UNI 57 跟参数走） | `fnoffload.lan_hairpin`（Y），旧名 `experimental_lan_hairpin` 是别名 | **偏离原厂（自研）** | 统一验收：B1..B7 |
| 带标签 LAN/PON 转无标签 Wi-Fi（D-21 tagged） | 737（模板 `PC 5464`、`zfp-l2b-tpid`）、428、797-01 | `npu.wifi_d21_tagged`（Y） | **照原厂** | 统一验收：第 0..8 项，第 6、7 项必过 |

### FTTR mini-OLT 硬件 DBA（`dba_mode`，默认 `static`）

默认是静态平分，要用硬件 DBA 需设成 `hw` 或 `auto`。旧版本保留的配置里如果写明了 `auto`，升级后仍按 `auto` 运行。

- **`auto`**：2 倍过采样接收的主猫（G7615AV5、G100P）用 `hw`；原生 1.244G 接收的 G7615V2 用 `static`，因为它的接收设置（[fxfall/ZWRT#323](https://github.com/fxfall/ZWRT/issues/323)）只用静态平分测试过，状态里的原因是 `native_rx`。G7615V2 上旧配置里的 `hw` 在升级后改成 `auto`，只改一次（标记 `dba_native_auto=1`），之后手动设的 `hw` 不会再动。
- **做什么**：主猫 mini-OLT 的上行带宽在 `hw` 模式下交给 ZX201 自带的硬件 SR-DBA 按需分配（工作守恒：空闲从猫的带宽借给忙的从猫）。启动流程照原厂 G7615AV5 `xpondrv` 的 `Sub_DbaManagerEnable`：寄存器只按读改写改需要的字段，清 T-CONT 动态表，执行 `BwMapInitToHW`，最后启动引擎。T-CONT 表由 `zx201_dba.c` 按原厂参数生成：OMCC 固定 44 B/map；数据 T-CONT fixed 100000 B/s、assured 200000 B/s、max 1230 Mb/s（1.244G 上行）或 2460 Mb/s（2.488G 上行）。发现和测距窗口改走 SN 内存，不再停 DBA 引擎。
- **原厂**：照原厂。原厂 AV5 主猫就是用硬件 DBA；以前的静态平分（每帧按台数均分、空闲带宽不能借用）是自研的过渡做法。
- **设置**：`guaranteed_mbps` / `max_mbps` 只在 `hw` 模式下生效，对每台从猫都一样（全局）；`0` 表示原厂值（保证约 1.6 Mb/s，最大 1230 / 2460 Mb/s）。旧版本留下的占位值（`guaranteed_mbps 100`、`max_mbps 2400` / `1244`）由 `97_zte-fttr-dba` 在升级后改成 `0`，只改一次（标记 `dba_migrated_v2=1`）。`hw` 模式下 `t3_ranged` 上限是 117。
- **自动回退**：出现下面任一情况就退回 `static`（以前的静态平分，代码没改）：`bwmap_not_ready`、`start_guard`（连续 2 次启动没走完）、`start_failed`、`no_grants`、`no_grants_provisional`（暂定，见下）、`sn_window_stuck`、`table_write_timeout`、`engine_stalled`。单台从猫掉线或拔纤不会触发回退。回退后，下次重启服务时再试 `hw`（`no_grants_provisional` 在运行中就可能重新启用 `hw`，见下）；`start_guard` 例外：启动守护文件 `/etc/zte_fttr.hw_dba.arming` 在重启后仍在，要先保存一次 FTTR 设置（或 `/etc/init.d/zte-fttrd reload`）清掉它，下次启动才再试 `hw`。当前状态看 `ubus call zte.fttr status` 的 `dba_mode`、`dba_mode_active`、`dba_fallback_reason` 和 `dba` 表，LuCI 的 FTTR 配置页也会显示"当前生效 / 回退原因"。
- **`no_grants` 的判定**：
  - 两台以上已建立的从猫在 3 s 内一起静默：马上回退，从猫不掉线。这次回退是**暂定**的（`no_grants_provisional`）：引擎停发授权不能拖成长时间断流，所以照样马上回退；但从猫也可能是一起断电（同一个插排、停电时只有主猫接了 UPS、mesh 节点同一时间定时重启）或主猫光纤被拔，所以要确认，见下一条。不参与判定的从猫（见本节最后一条：没计到 burst、又不是每轮都问 OMCI 的，比如还在 LOID 认证或被拒的 2.488G 从猫）静默不算证据，但它在这几台最后一次出声之后超过 3 s（`FTTR_DBA_WD_SPREAD_SEC`）还被听到，就说明引擎在发授权，不回退（日志 `a slave not judged was heard … after them`）。只晚 3 s 以内的，可能是和它们一起静默的（OMCI 按收到的时刻记，burst 按轮询的时刻记），等它也静默满 4 s 再判，最多晚一两轮。
  - 暂定回退之后，等 60 s（`FTTR_DBA_CONFIRM_SEC`）：
    - 这期间有从猫在 `static` 下被听到（到 O5 之后的 PLOAMu、OMCI 或计到的 burst；只有测距应答不算，测距窗口不需要授权），就确认是 DBA 的问题：原因改成 `no_grants`，保持 `static` 到下次重启服务。回退前就在线、回退后又出声的从猫也算，`dba_test_block`（T7）走的就是这条。
    - 没有从猫被听到，说明是从猫不在了，不是授权的问题：60 s 后，等到没有从猫在线、也没有从猫在测距（O4），就重新启用 `hw`（re-arm），日志 `hardware DBA again (re-arm n/3)`。re-arm 在一轮轮询的最后做，那时没有发现或测距窗口开着，不会打断注册到一半的从猫；要等时日志写一次 `re-arm due, waiting`。
    - re-arm 走的是服务启动时同一个 `hw` 启动函数：启动守护照样计一次、走完就清掉，所以有意的 re-arm 不会触发 `start_guard`；寄存器副本（`/var/run/zte-fttrd.dba-hw.orig`）重新取一份（上次回退时已用掉删除）。re-arm 中途被杀，算一次没走完的启动，下次启动仍按 2 次的上限再试 `hw`。re-arm 没能启动 `hw` 时回到 `static`，到下次重启服务为止：启动函数返回 1（引擎没就绪、表写不进、启动守护）时和服务启动一样回到 `static`，原因写对应的那个；返回 <0（寄存器写进去回读不对，可能是 SPI 异常）时，服务启动会停下、不点激光，re-arm 则回到 `static` 继续运行，原因 `start_failed`，启动守护文件保持 `starts=1`，到 reload 或下次启动服务为止。
    - 每次运行最多 re-arm 3 次（`FTTR_DBA_REARM_MAX`），之后再出现一起静默就直接定为 `no_grants`。
    - 窗口期间主猫激光灭过（重新锁定、`laser_off`），从猫没法应答，窗口从激光再亮起时重新计。
    - 窗口期间执行 `dba_static`：定为 `manual`，不再 re-arm。
    - 状态看 `dba.provisional`、`dba.confirm_left`（窗口还剩几秒；0 表示已到期，在等从猫都下线、注册完；激光灭着时窗口不走，显示整个 60，激光再亮起时从 60 重新计）、`dba.rearms`。
  - 新测距的从猫写表后一直没有任何上行（1.244G 从猫 4 s，2.488G 从猫或没有 burst 计数时 10 s），同时没有别的从猫被听到（已建立的从猫也都静默也算，它们可能只是被拔了；只有一台从猫或主猫刚启动、所有从猫都在首次注册时也一样）：每台这样的从猫每次注册记一次（`dba.fresh_strikes`），不马上回退，因为单独一次也可能是那台从猫自己的接收相位或 EqD 问题。这样的从猫会掉线（原生 1.244G 接收的 1.244G 从猫约 10 s 后由 `o5_burst_watchdog` 踢下线，其余等 30 s 超时）再重新注册。累计 3 次、中间没有听到任何从猫，才以 `no_grants` 回退，这种回退不是暂定的；三台以上从猫同时首次注册、都听不到时，第一次判定就够 3 次（两台要再来一次）。只有一台从猫时，真正的 DBA 故障在回退前会让它反复掉线、断流（原生 1.244G 接收的 1.244G 从猫约 45 s，其余最长约 2 分钟）；回退时那台从猫如果还在 O5 就不再掉线。
  - 判定窗口按每台从猫各自选：本次 O5 计到过 burst 的从猫用 4 s；没计到过的（比如 2.488G 从猫的 burst 计数不涨，或芯片不支持 URX 间接读）只看 PLOAMu / OMCI，用 10 s，而且只有 OMCI 每轮都问的（已放行）从猫才参与判断。
- **关闭**：
  - 长期：`uci set zte_fttr.global.dba_mode='static'; uci commit zte_fttr; /etc/init.d/zte-fttrd restart`，或在 LuCI FTTR 配置页把"DBA 模式"改成静态平分（保存时自动重启服务）。改模式需要重启服务，LuCI 会自动做。
  - 临时（到下次重启服务为止）：`ubus call zte.fttr action '{"cmd":"dba_static"}'`。
  - 台架 T7 用的 `ubus call zte.fttr action '{"cmd":"dba_test_block"}'` 会故意关掉全部授权，用来触发自动回退，平时不要用。
- **已知限制**：
  - 拔主猫光纤、两台以上从猫一起断电或一起重启：先暂定回退到 `static`，60 s 内没有从猫回来就重新启用 `hw`，不再一直停在 `static`。从猫在这 60 s 内回来（短暂停电、重启很快的从猫），或在 re-arm 等待期间（还有从猫在线或在测距）回来，会在 `static` 下注册并被听到，被误确认成 `no_grants`，保持 `static` 到下次重启服务；分不清这种情况和真正的 DBA 故障。每次运行最多 re-arm 3 次。轮询空闲时间隔会拉长到 10 s，所以 60 s 刚过不久回来的从猫，也可能在 re-arm 之前进入测距，同样会被确认。
  - 不参与判定的从猫（LOID 还在认证或被拒、2.488G 或读不到 burst 计数）要在已判定的从猫最后一次出声之后超过 3 s、在回退之前被听到，才挡得住暂定回退。它多久出一次声（PLOAMu、认证重试的 OMCI）没在台架上量过；出声间隔长的话照样暂定回退，之后它在 `static` 下一出声就会确认成 `no_grants`，它一直在线也会让 re-arm 一直等着。反过来，它挡住回退之后，已判定的从猫就按"被拔了"处理，直到它们掉线；引擎之后才停的话，要等新注册的从猫累计 3 次 strike 才回退。
  - re-arm 要清 3840 个 T-CONT 动态表项（harness 里约 1.2 万次寄存器访问），和服务启动时一样；不同的是这时激光亮着，这段时间主循环不喂激光租约（5 s）。耗时要在台架上看 re-arm 后的 `hardware DBA on (… ms)` 日志，应远小于 4 s，`lease_forced` 不涨。
  - 只有一台从猫时，DBA 故障要等 3 次注册都听不到才回退（见上），期间从猫反复掉线。反过来，这台从猫如果是自己持续收不通（接收相位、EqD），第 3 次注册后也会回退：只有一台时分不清是 DBA 还是从猫的问题。回退到 `static` 不会让它更差，只是到下次重启服务前不再用 `hw`。
  - `hw` 模式下发现 / 测距窗口用第二路复位引线时，引擎取走窗口后保持 2 ms（静态模式是 1.5 ms），在线从猫这段时间可能丢几帧；保持时间是按 map 提前量、Teqd 和窗口位置估算的，要在验收 T6 确认用到第二路引线的从猫（发现的奇数轮、测距的奇数次）能注册。
  - OMCC 照原厂 44 B/map，上行 OMCI 带宽约为以前静态 map 的 1/23；验收 T5 要确认 MIB 上传和 OMCI 往返没有明显变慢。
  - 硬件 DBA 的实际行为（引擎出 map、DBRu、计数是否读清）要靠验收门槛 0（和原厂主猫逐项回读对比）证实，门槛 0 不过就不能把 `hw` 当默认发布。
- **PPU 槽位**：无。DBA 在 ZX201 的寄存器里，不占 PPU。不写激光发射使能寄存器，不碰激光租约。
- **验收**：门槛 0（原厂主猫与本固件寄存器、T-CONT 表回读对比）和 T1..T8（单台满速、多台均分与借用、`max_mbps`/`guaranteed_mbps`、负载下延迟、OMCC 44 B/map、新从猫注册、自动回退、拔插 5 次不回退），外加暂定回退：全部从猫断电 2 分钟再接回、拔主猫光纤 2 分钟再插回，都应在回退后约 60 s 时 re-arm（`dba.rearms` 加 1）、从猫回来后在 `hw` 下注册；X1 式（一台已建立的从猫拔掉，同时一台新从猫注册但听不到）只记 strike、不回退；一台 LOID 还在认证（`loid_mode` 不是 `legacy`）的 2.488G 从猫在线时，两台已放行的从猫一起断电：它在这之后 3 s 以上出过声就不回退（日志 `a slave not judged was heard`），没出声就照常暂定回退。

### 有线同口路由回环（`fnoffload.lan_hairpin`，默认 Y）

- **做什么**：从同一个有线 LAN 口进出的 LAN↔LAN 路由流（NAT loopback 的 SNAT + DNAT 双改写，或同一个口上的两个子网 / 两个 VLAN 之间的路由），带不带 VLAN 都下发硬件。只对多口机型（`multi_port`）的有线 LAN 口生效；非多口机型的有线同口行为不变。
- **原厂**：**偏离原厂，自研设计**。原厂 `switch.ko` 的 `chip_tm_init` 给每个有线口的 PORTOUT 置自身位，路由 HIT 路径经过 PORTOUT 检查（intel `PC 849 → 2634`，mtk `900 → 2272`，丢弃计入 `isolate_drop`），所以原厂硬件从不把有线帧从进来的口路由回去。ZWRT 的有线 SDT 6 行不置自身位，所以硬件能放行。这条路径没有原厂可对照，只能靠统一验收证明。
- **ZX201 伴随口 UNI 57（带 ZX201 伴随桥的机型上的 `lan1`，例如 AV5、G7715V5、G7615V2、G100S-17N3）**：有线口，同口路由和其它有线口一样跟 `lan_hairpin` 走（以前单独留在 CPU，原因是 `fnoffload: ZX201 UNI 57 same-port route kept in software`，这条拒绝已删除）。SDT 6 第 57 行不置自身位；帧的路径是 NPU → ZX201 上联 → UNI 57，ZX201 从上联收、从 UNI 57 发，不会从帧进来的口发回去。这是推理，要在台架 B5 确认。
- **始终留在 CPU 的情况**（各有独立的拒绝原因，见 `/proc/net/nf_flowtable_hw`）：
  - Wi-Fi 同 VAP 路由：`fnoffload: Wi-Fi same-VAP route kept in software (SDT 6)`。Wi-Fi 的 SDT 6 行置了自身位，进硬件会被 `PC 849 → 2634` 静默丢掉，所以所有机型都留在 CPU（修掉了以前打开 `experimental_lan_hairpin` 时 Wi-Fi 同 VAP 被黑洞的问题）；
  - FTTR 主猫 UNI 56（`fttr0`）同口路由：`fnoffload: FTTR UNI 56 same-port route kept in software`（`zfp-fttr-hp` 分不清路由帧和桥接帧，例如从猫下的客户端访问从猫管理地址 `fttr0.4000`）；
  - 其它非有线口：`fnoffload: non-wired same-port route kept in software`；
  - VID 0、QinQ、802.1ad 本来就在更早的位置被拒。
- **关闭**：`echo 0 > /sys/module/fnoffload/parameters/lan_hairpin`（或旧名 `experimental_lan_hairpin`），只影响之后新下发的流，已在硬件里的流要等重新建连或 `conntrack -F`。关闭后有线同口流全部留在软件，原因是 `fnoffload: lan_hairpin=0: same-port LAN route in software`；**带 VLAN 的同口流也一起回到 CPU**（以前它们总是下发硬件）。这是模块参数，重启后回到默认 Y。
- **已知限制**：NAT loopback 的两个方向都是上行、都做源地址改写（一个方向是 LAN IP，另一个是 WAN IP），每个 LAN 三层接口最多多占 16 个上行 WANID 中的 2 个（不经 NAT 的单口多子网只占 1 个）；没有空闲 WANID 时这条流留在软件，原因是 `fnoffload: cannot allocate NPPT WAN profile`，已有流不受影响。没有接口能直接读 STAT `0x27` `isolate_drop`，只能用收发包数和硬件流计数间接核对。
- **PPU 槽位**：无。不改 PPU 程序，只是让这类流进硬件流表。
- **验收**：B1 NAT loopback、B2 单口两个子网、B3 带标签同口、B4 Wi-Fi 同 VAP（必须留在 CPU）、B5 FTTR UNI 56（必须留在 CPU）/ ZX201 UNI 57 `lan1`（NAT loopback 和单口两个子网进硬件，`isolate_drop` 不涨，按已知限制里的办法间接核对）、B6 无反射风暴和隔离丢包、B7 `lan_hairpin=0` 恢复软件，外加 WANID 用完的场景。

### 带标签 LAN/PON 转无标签 Wi-Fi（`npu.wifi_d21_tagged`，默认 Y）

- **做什么**：带标签的 LAN 成员 / 子接口或带标签的 PON（例如 IPTV VLAN 桥）发往同桥无标签 Wi-Fi 的二层帧，在硬件里剥标签后交给 Wi-Fi（`zfp-l2b-wifi` 第 10 字 `PC 11110` 改成 NOP）。剥标签那一步同时补上原厂的 r18[8] 修正：D-13 EG_UNTAG 模板 `PC 5464` 改成原厂 `PC 2894` / `3026` 的原字 `MOVI r18[8+:8]=14`（`0x010490001c000527`），这个字只在带标签分支执行。
- **原厂**：照原厂。原厂 VLAN 表的剥标签动作（intel `864..876`、mtk `915..927`）之后，端口号 ≥16 的帧进 Wi-Fi 出口（`921 → 4842`），剥标签时同时修正 r18[8]。
- **新增检查 `zfp-l2b-tpid`**：所有带标签的 L2 桥接帧，外层 TPID 必须是 `0x8100`，否则走 CPU（`zfp-l2b` Ext 末尾 `PC 5622..5627`，原来是空闲 NOP；`5383` 和 TG_HIT 的 `5547`/`5553`/`5559`/`5565` 改成 `JMP 5622`）。依据是原厂重解析（`2893..2899`）只认 `0x8100`；"单层 `0x88a8` 会被解析成带标签类型"是从 SPA TPID 表推断的，没有实测。这个检查对所有带标签的 L2 桥接帧都生效（有线、PON、Wi-Fi 出口）。VID 0、QinQ 和 802.1ad 仍走 CPU。
- **关闭**：`echo 0 > /sys/module/npu/parameters/wifi_d21_tagged`，写参数会触发一次 l2br 同步；查看 debugfs `zx279133_wifi` 的 `policy:` 行里的 `d21_tagged=`，以及 `zx279133-l2br` 每个 slot 行末尾的 `wifi=`（Wi-Fi 口数）。关闭的副作用：
  - 有带标签来源（带标签 LAN 成员 / 子接口、带标签 PON）的网桥里，Wi-Fi 整个退出硬件槽，所以不只是"带标签入口 → Wi-Fi"，连 Wi-Fi → 带标签出口、同槽无标签 LAN ↔ Wi-Fi 也都回到 CPU；
  - 只剩 1 个硬件口的网桥（1 个 LAN 加 Wi-Fi，或带标签 PON 加纯 Wi-Fi）不再武装；
  - `zfp-l2b-tpid` 和 `PC 5464` 的修正不受这个参数影响。
- **已知限制**：VLAN 里的 PPPoE 帧在空口的 TID 固定落 BE。如果某个 STA 被置了原厂的 DSCP 改写位 r46[8]，`4983..5000` 会写进 PPPoE 头；ZWRT 目前不置这个位，但没有逐项排除。
- **PPU 槽位**：没有新区。`zfp-l2b-tpid` 用 `zfp-l2b` 自己范围（`5356..5627`）里的 `5622..5627`，这 6 个字以后别的模块不能再用；另改 `PC 5383`、`5464`、`5547`、`5553`、`5559`、`5565` 和 `zfp-l2b-wifi` 第 10 字 `PC 11110`。
- **验收**：第 0 项（参数 N）、第 1 项（PPU 回读）、第 2..5 项（带标签 LAN / PON 到 STA 的吞吐、上送计数、TID、DSCP/WMM）、第 6 项有线带标签回归（**必过**）、第 7 项单层 `0x88a8` / VID 0 / QinQ 负面用例（**必过**）、第 8 项运行时 Y↔N 切换。第 6 项不过时，撤掉 TPID 检查、保留 `PC 5464` 的修正，要改回 5 个字（735 里的原值）：`PC 5383` 恢复为 `0x0100880002000520`（`MOVI r2[4]=1`，即 in_tagged 标志，**不是** `JMP 5384`：PON_HIT 只靠这个字置 `r2[4]`，写成 `JMP` 会让带标签的 PON 帧在 `5460` 被当成无标签，带着标签发出去）；TG_HIT 的 `5547`、`5553`、`5559`、`5565` 恢复为 `JMP 5384`（`0x01080ad60a840520`、`0x01080ad90a840520`、`0x01080adc0a840520`、`0x01080adf0a840520`，它们前面的 `MOVI r2[4]=1` 在 `5546`、`5552`、`5558`、`5564`，没改过）。`5622..5627` 不再可达，可以一并清回 NOP。
