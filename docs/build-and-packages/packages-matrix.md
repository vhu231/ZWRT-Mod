# ZWRT 内核模块、7 包解耦套件与内置插件矩阵

**简体中文** | [English](packages-matrix.en.md) · [返回项目首页](../../README.md) · [文档目录](../README.md)

ZWRT 采用 **7 包独立原生 ELF 解耦架构** 与标准 `target.mk` / `DEVICE_PACKAGES` 自动按板型装配机制，零冗余耦合、零闭源二进制 `.ko`。

---

## 一、默认按机型硬件自动装配组件

构建系统依据单板角色（DSA 路由 / PON 光猫 / 伴随桥 FTTR / Wi-Fi 6·7 / `ZX279131`）自动勾选下述驱动与管理组件，无需手工维护包列表：

| 类别 | 软件包名称 | 自动装配机型范围 | 核心职责说明 |
| :--- | :--- | :--- | :--- |
| **NPU 三层核心驱动** | `kmod-zte-npu`、`kmod-zte-fnoffload`、`kmod-npu-tun` | `zte/zx279133` 全部 29 款机型 | L3 NPU 驱动（含 `ZFP V4.0` 四分区微码与 BTTL SEC）、L2 ZCAM 硬件流表卸载、64 帧批灌零 `sk_buff` XDP 直通 TUN 驱动 |
| **DSA 交换机驱动** | `kmod-zte-rtl8372n` | `SR1010` / `SR1010 Max` / `SR7420` | `RTL8372N` 2.5G DSA 交换机与 10GBASE-R Conduit 硬件桥接卸载驱动 |
| **直连 GE 与原生 PON** | `kmod-zte-direct-ge`、`kmod-zte-npu-pon` | `zte/zx279133` 全部 26 款 PON 光猫/网关 | 去型号化直连千兆口（`zx279133-ge.ko`）与 10G XG-PON / GPON / 10G-EPON 声明式 SerDes HAL 驱动 |
| **伴随桥与面板灯** | `kmod-zte-zx279201`、`kmod-leds-zx279133-sr`、`kmod-leds-zx279133-ledboard` | 对应配备 `ZX279201` / 74HC595 移位灯 / RGB 灯板机型 | `ZX279201` 伴随桥（`UNI57` 2.5G 口与 `UNI56` FTTR 口管理）、16-bit 串行移位 LED 与 `SR7420` RGB MCU 驱动 |
| **核心控制与硬件加密** | `zte-core`、`zte-client-limits`、`zte-wan-ports`、`zx-sec-ctl`、`libopenssl-devcrypto`、`kmod-tls` | `zte/zx279133` 全部 29 款机型 | `/dev/zx279133-ctl` SDK、**`zwrt-ppu-selftest` 9 域自检**、客户端 MAC 硬件限速、WAN/LAN 角色热同步、BTTL SEC `Half-ZC` / kTLS 硬件加速 |
| **LAN 环路检测** | `zte-loopd` | `zte/zx279133` 全部机型（可选包） | 可选安装（未默认预装，安装后默认启用）：每个有线 LAN 口每 2 秒发一帧测试广播，本机的帧又回来即判为环路，关闭该口 300 秒后重试；不动 Wi-Fi、FTTR、WAN 口和开了 STP 的网桥。开关 `zte_loopd.global.enabled`，状态见 `/var/run/zte-loopd.state` |
| **NPU Smart SQM v5** | `npu-qos`、`sqm-npu-policy`、`luci-app-zte-sqm` | `zte/zx279133` 全部 29 款机型 | NPU USCH/SSCH 整形器、1000 槽 SRAM DPI、`PLCR-4K` 限速、`ZOAF v2` 应用策略与 C11 `sqm-npu-autorate` |
| **原生 PON 管理套件** | `zte-pon-tools`、`luci-app-zte-pon` | `zte/zx279133` 全部 26 款 PON 光猫/网关 | `zte-pond` / `zte-ponctl` / 独立 `zte-pon-calibrate`（多 BOSA & 双 BoB 校准）、DDM 光功率、SN/LOID/MAC 配置与 `zte-onu-diag` 诊断快照 |
| **FTTR 下行 mini-OLT** | `zte-fttrd`、`luci-app-zte-fttr`（及可选 `zte-miniolt`） | `G7615AV5` / `G7615V2` / `G7715V5` / `DCMG150` / `FXM6000` / `G100S-17N3` / `G7611V2` | `ZX279201 + UX3326/S/C` 原生 64-bit 下行 GPON mini-OLT 控制面、从光猫发现与 `fttr0` 通路管理 |
| **开源 Wi-Fi 6 / Wi-Fi 7** | `kmod-mt7915e` + `kmod-mt7916-firmware` + `zte-wlan-caldata`（MT7916）；`kmod-ath12k` + `ath12k-firmware-qcn9274`（QCN6224/9224）；`kmod-mt7996e` + `kmod-mt7990-firmware`（MT7993）；`wpad-openssl` | 各对应 Wi-Fi 6 / Wi-Fi 7 机型（`SK-D849N CU` 可按需勾选） | 上游开源 `mac80211/mt76` 与 `ath12k` 无线栈、0-CPU WOE 硬件卸载及只读出厂 `"wlan"`/`parameter tags` 校准自动提取 |
| **EasyMesh / ZMesh 代理** | `prplmesh` + `prplmesh-helper`（或 `zmesh-agent`）、`zmesh-backhaul` | 默认随 Wi-Fi 光猫机型装配 | 标准 EasyMesh 漫游协同与跨平台零配置受控节点代理；`zmesh-backhaul` 为 `zmeshd` / `zmesh-agent` 可选的 802.11s 无线回程 |
| **双分区槽位管理** | `zte-fwslot`、`zte-sr1010-shared-overlay`、`luci-app-zte-fwslot` | `SR1010` / `SR7420`（`SR1010 Max` 仅含 `zte-fwslot`） | 原厂 A/B 双槽校验刷写、切换、`SR7420` T1 trial + `bootfail` 回退及 `Plugin/.owrt` 共享 overlay |
| **`ZX279131` 原生套件** | `kmod-zx279131-pon`、`zx279131-pon-tools`、`luci-app-zx279131-pon` | `zx279131/generic`（`Ruijie T60G`） | `ZX279131` 独立 XPON 驱动、CLI 服务与 LuCI 光口管理 |
| **基础系统与主题** | `firewall4`、`luci-mod-admin-full`、`luci-theme-design`、`luci-theme-bootstrap`、`luci-app-cpufreq`、`autocore` | 全部机型（`ZX279131` 无 `cpufreq`） | 完整 OpenWrt 25.12 `nftables/fw4` 防火墙、默认中文界面与 Design 现代主题 |

---

## 二、仓库内置可选特色插件（`make menuconfig` 按需勾选）

| 软件包 / 插件 | 源码路径 | 功能亮点说明 |
| :--- | :--- | :--- |
| **`zte-audit`** + **`luci-app-zte-audit`** | `package/zte/{zte-audit,luci-app-zte-audit}` | **NPU 协同零轮询 L7 行为审计**：未启用时 `STATIC_KEY` 零指令/零内存开销；启用后支持 TLS SNI（含后量子分片拼接）、HTTP Host、QUIC v1/v2 解密审计与 96 KiB 流式 CRC32 UBIFS 持久化快照 |
| **`zmesh`** + **`luci-app-zmesh`** | `package/fxfall/zmesh` | **跨平台 Mesh 主控中心**：模块化协议翻译器（`zmeshd` + `libzmeshd_ir` + `zmesh-ctl`），支持 OpenWrt `ubus`、EasyMesh/prplMesh、FTTR 与跨平台漫游控制 |
| **`luci-app-zte-iptv`**<br>*(含 `zte-iptv-omcproxy`、`zte-iptv-msd`)* | `package/zte/` | **ZTE 全模式 IPTV 套件**：支持 IPTV 专网持久 PPPoE 拨号（自动派生唯一 MAC）、纯二层桥接（`zfp-l2b` 硬件快转）、A+B 混合口桥接（A 面未标记 VLAN 1 + B 面 tagged VLAN 透传 + Option 125 自动注入，见 [上海电信 IPTV 配置](../iptv-shanghai.md)）、纯 `fw4` IGMPv2/v3 & MLDv2 组播代理，以及组播/FCC/RTSP 转 HTTP 单播（MSD Hub） |
| **`luci-app-prism`** | `package/fxfall/luci-app-prism` | **智能策略路由与 NPU 直通桥（Prism v2.0）**：联动 `kmod-npu-tun` XDP 直通与 `zfp-tun` 硬件分流、大陆 CIDR 绕行保活硬件流表、转发链 QUIC UDP/443 精细阻断及 BTTL SEC 状态监控 |
| **`luci-app-flowproxy`** | `package/fxfall/luci-app-flowproxy` | **FlowProxy 分流与遥测控制面板**：采用 `FPSM v4` 4 KiB `/tmp/flowproxy/telemetry.shm` 无等待 Seqlock 共享内存遥测与广告过滤规则联动 |
| **`luci-app-lumen`** | `package/fxfall/luci-app-lumen` | **纯 C 轻量级边缘网关（Lumen）**：集成 DDNS 动态域名、ACME 自动化 TLS 证书签发、反向代理、端口转发与系统安全入口 |
| **`dae`** | `package/network/services/dae` | 基于 eBPF 的高性能透明代理核心（v2.1.1） |
| **`mcfast`** | `package/network/services/mcfast` | 基于 eBPF 的组播入口高速转发服务 |
| **`fwupdate`** + **`luci-app-fwupdate`** | `package/utils/{fwupdate,luci-app-fwupdate}` | GitHub Releases 固件新版本检测与在线一键升级工具 |
| **`luci-app-lxc`** | `package/utils/luci-app-lxc` | LXC 轻量级 Linux 容器 LuCI Web 管理界面 |
| **`luci-theme-aerowrt`** | `package/utils/luci-theme-aerowrt` | AeroWRT 视觉主题 |
