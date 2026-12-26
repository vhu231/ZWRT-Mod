<img src="https://avatars.githubusercontent.com/u/53193414?s=200&v=4" alt="ImmortalWrt logo" width="120" height="120" align="right">

# ZWRT

**简体中文** | [English](README.en.md)

基于 [ImmortalWrt](https://github.com/immortalwrt/immortalwrt) `openwrt-25.12`（Linux `7.3.10`）的中兴 **ZX279133 / ZX279132 / ZX279131** 路由器与 10G 光猫开源固件。

本项目旨在用全套开源驱动替代原厂老旧内核与闭源模块，在保持标准 OpenWrt / ImmortalWrt 使用习惯和软件生态的同时，完整发挥中兴自研芯片的 NPU 硬件转发、万兆光口接入与无线硬件加速能力。

目录：[功能特点](#功能特点) · [支持机型与适配状态](#支持机型与适配状态) · [快速编译](#快速编译) · [文档目录](#文档目录) · [问题反馈与参与开发](#问题反馈与参与开发) · [致谢与开源许可](#致谢与开源许可)

---

## 功能特点

- **NPU 硬件级网络加速**：直接对接 OpenWrt 原生 `firewall4` 流量卸载，IPv4 / IPv6、PPPoE 拨号、VLAN、纯二层桥接及 DS-Lite / 4in6 隧道均可由硬件直接转发，跑满千兆/万兆宽带时 CPU 占用极低（`ZX279133` 与 `ZX279132` 共享 `ZFP V4.0` 硬件转发架构，`ZX279131` 支持以太网 TC flower 硬件流卸载）。
- **原生 10G 光口（PON）与 FTTR 支持**：支持 XG-PON、GPON、10G-EPON 光纤直连，开机自动从原厂只读分区提取光模块校准参数；提供 LuCI 网页管理界面，可直接查看光功率/温度、配置 LOID / SN / MAC 完成光猫注册。部分搭载 `ZX279201 + UX3326` 的 FTTR 主网关已支持下行从光猫控制面管理。
- **全开源 Wi-Fi 6 / Wi-Fi 7 驱动**：彻底弃用树外闭源 `mtwifi` 驱动，统一采用上游开源 `mt76`（MT7916 / MT7993）与 `ath12k`（QCN6224 / QCN9224）无线栈，支持 NPU 无线硬件卸载（0-CPU WOE）、自动提取原厂无线校准数据以及原生 LuCI 无线配置（含 802.11k/v/r 漫游与 Wi-Fi 7 MLO）。
- **透明代理、VPN 与硬件加密提速**：内置 `kmod-npu-tun`（基于 XDP 批处理减少虚拟网卡包拷贝，配合 `ZX279133` 硬件分流），显著降低 Mihomo、Sing-box、Tailscale、WireGuard 等工具的 CPU 开销；同时驱动芯片内置硬件加密引擎（BTTL SEC），加速 AES-GCM、SM4、SHA、IPsec 与 TLS。
- **硬件流控（SQM）与实用扩展插件**：默认关闭流控以保持最高线速转发；开启后由 NPU 硬件限速器与队列调度控制高负载延迟。仓库内置 IPTV（桥接 / 组播代理 / 组播转单播）、跨平台 Mesh 组网（prplMesh / ZMesh）、策略分流（Prism / FlowProxy）、轻量网关（Lumen）与可选流量审计（`zte-audit`）等插件。
- **标准编译流程，易于维护和扩展**：不依赖任何私有打包外壳脚本，直接 `make menuconfig` 选择机型即可编译。社区适配新光猫通常只需新增设备树（`.dts`）与镜像定义（`.mk`）两个文件。

> 底层数据面原理、PPU 微码分区表及完整自研软件包列表，请查阅 [`docs/architecture/zfp-v4-acceleration.md`](docs/architecture/zfp-v4-acceleration.md) 与 [`docs/build-and-packages/packages-matrix.md`](docs/build-and-packages/packages-matrix.md)。

---

## 支持机型与适配状态

当前主线（`next` 分支）共收录 **35 款** 机型。刷机或选购前请先核对下表中的 **适配状态** 与 **刷机方式**：

- <kbd>🟢 已验证</kbd> **（15 款）**：可刷入闪存长期使用，断电重启配置正常保存，核心有线、光口（或交换机）及 Wi-Fi 均已通过真机测试。
- <kbd>🟡 部分可用</kbd> **（6 款）**：系统可正常刷入闪存运行，但个别硬件模块尚在修复或有额外编译要求（详见表格说明）。
- <kbd>🔵 测试中</kbd> **（9 款）**：已按原厂硬件参数和分区表生成正式刷机包（`sysupgrade.bin`），欢迎有真机的用户反馈测试结果。
- <kbd>🧪 仅内存版</kbd> **（5 款）**：安全起见暂不生成写闪存刷机包（`IMAGES :=`），默认仅编译出 `initramfs.itb` 内存测试包，供串口 + TFTP 临时引导进系统测试，断电重启即恢复原厂系统。

> **重要提醒**：
> 1. 所有带电话接口的光猫**均不支持电话语音（POTS / VoIP）功能**。
> 2. 绝大多数光猫首次刷机需要拆机连接 **3.3V TTL 串口**（严禁接 `VCC` 电源脚，严禁擦写原厂校准分区）。动手前请务必先看 **[`docs/flashing/README.md`（刷机安全须知与分区方案说明）](docs/flashing/README.md)**。

### 1. 无线 / 有线路由器（4 款，无光纤口）

| 机型 | Profile 名称 | 芯片 / 内存 / 闪存 | 网口与无线规格 | 适配状态与说明 | 固件产物与刷机说明 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **中兴 ZXSLC SR1010** | `zte_zxslc-sr1010` | ZX279133 (双核)<br>512M / 128M SPI-NAND | 5× 2.5G 网口 (`RTL8372N`) + USB | <kbd>🟢 已验证</kbd><br>保留原厂双系统分区，支持与原厂固件互相切换 | `sysupgrade.bin` + `initramfs.itb`<br>[双分区直刷教程](docs/flashing/ttl-flash-sr1010.md) |
| **中兴 ZXSLC SR1010 Max** | `zte_zxslc-sr1010-max` | ZX279133 (双核)<br>512M / 128M SPI-NAND | 5× 2.5G 网口 (`RTL8372N`) + USB | <kbd>🟢 已验证</kbd><br>合并为单系统大空间布局（106M UBI 可用空间，无原厂回退槽） | `sysupgrade.bin` + `initramfs.itb`<br>[单槽扩容刷机教程](docs/flashing/ttl-flash-sr1010.md) |
| **中兴 问天 BE7200 MAX**<br>*(ZXSLC SR7420)* | `zte_zxslc-sr7420` | ZX279133 (双核)<br>1G / 256M SPI-NAND | 1× 10G SFP+ + 4× 2.5G + USB 3.0 + 双频 **Wi-Fi 7** (`2× QCN6224` MLO) + RGB 灯板 | <kbd>🟡 部分可用</kbd><br>双槽回退、万兆光口与 Wi-Fi 7 AP/MLO 已实测；**自行编译需准备外部引导文件**，2.5G 极限吞吐待补测 | 传入外部文件后出 `sysupgrade.bin`<br>[命令行首刷教程](docs/flashing/ttl-flash-sr7420.md) · [硬件说明](docs/flashing/sr7420.md) |
| **中兴 ZXHN Z500**（电信定制版）<br>*(理论支持 Z503 移动定制版、Z507 联通定制版、Z506 零售版)* | `zte_zxhn-z500` (`zx279128`) | ZX279128S (双核 A9)<br>128M / 128M SPI-NAND | 3× 1G 网口 (PPE) + MT7613BE / MT7603E | <kbd>🟡 部分可用</kbd><br>独立 `zx279128` 目标；有线路由/NAT、PPE 流卸载、单文件 `sysupgrade.bin`、2.4G/5G Wi-Fi（MT7603E + MT7613BE）及连续两次热重启均已实测 | `sysupgrade.bin` + `initramfs.uImage`<br>[TTL/TFTP 刷机教程](docs/flashing/ttl-flash-zxhn-z500.md) |

### 2. 纯有线 10G 光猫（11 款，无 Wi-Fi）

| 机型 | Profile 名称 | 芯片 / 内存 / 闪存 | 光口、网口与 USB 规格 | 适配状态与说明 | 固件产物与刷机说明 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **星网锐捷 STAR SG350H**<br>*(兼容 SG351 / SG350 v1.1)* | `star_sg350h` | ZX279133 (双核)<br>512M / 256M NAND | 10G XG-PON/10G-EPON + 1× 2.5G (`GPY211C`) + 3× 1G + USB | <kbd>🟢 已验证</kbd><br>TTL 免改 U-Boot 环境变量（`zxboot-ubi`，211M UBI） | `sysupgrade.bin` + `initramfs.itb`<br>[TTL 刷机教程](docs/flashing/ttl-flash-sg350h.md) |
| **中移铁通 CMDC HX5-9saLite**<br>*(F627 V6.0)* | `cmdc_hx5-9salite` | ZX279133 (双核)<br>512M / 256M NAND | 10G XG-PON/10G-EPON + 1× 2.5G (`RTL8226/8221B`) + 3× 1G + 双 USB | <kbd>🟢 已验证</kbd><br>TTL 免改 U-Boot 环境变量（自动匹配多批次 VID） | `sysupgrade.bin` + `initramfs.itb`<br>[TTL 刷机教程](docs/flashing/ttl-flash-hx5-9salite.md) |
| **创维 Skyworth SK-D840N**<br>*(移动版 `vid=5`)* | `skyworth_sk-d840n` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 多制式 10G PON + 1× 2.5G (`RTL8226/8221B`) + 3× 1G + 双 USB | <kbd>🟢 已验证</kbd><br>TTL 免改 U-Boot 环境变量（196M 拼接 UBI） | `sysupgrade.bin` + `initramfs.itb`<br>[TTL 刷机教程](docs/flashing/ttl-flash-sk-d840n.md) |
| **创维 Skyworth SK-D840L**<br>*(电信版 `vid=5 / TDY0A`)* | `skyworth_sk-d840l` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 10G XG-PON/10G-EPON + 1× 2.5G (`RTL8221B`) + 3× 1G + 双 USB（无 Wi-Fi） | <kbd>🟢 已验证</kbd><br>TTL 需在原厂 telnet 中写 U-Boot 环境变量（`22M kernel + 224M UBI`，保留 `wlan` / `parameter tags` 校准） | `sysupgrade.bin` + `initramfs.itb`<br>[TTL / telnet 刷机教程](docs/flashing/ttl-flash-sk-d840l.md) |
| **中兴 ZXHN F7005MV3**<br>*(移动版)* | `zte_f7005mv3` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 10G XG-PON/10G-EPON + 1× 2.5G (`RTL8221B`) + 3× 1G | <kbd>🟢 已验证</kbd><br>TTL 需修改 U-Boot 启动环境变量（233M UBI） | `sysupgrade.bin` + `initramfs.itb`<br>[TTL 刷机教程](docs/flashing/ttl-flash-f7005mv3.md) |
| **中兴 ZXHN F7005TV3**<br>*(电信版 `vid=4`)* | `zte_f7005tv3` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 10G-EPON/XG-PON + 1× 2.5G (`RTL8221B`) + 3× 1G | <kbd>🟢 已验证</kbd><br>TTL 需改引导变量（保留原厂 4M 校准分区，216M UBI） | `sysupgrade.bin` + `initramfs.itb`<br>[TTL 刷机教程](docs/flashing/ttl-flash-f7005tv3.md) |
| **中兴 ZXHN F7015TV3**<br>*(电信版 `vid=1`)* | `zte_f7015tv3` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 10G XG-PON + 1× 2.5G (`RTL8221B`) + 3× 1G（无 USB） | <kbd>🟡 部分可用</kbd><br>网口/光口及 LAN/PON 灯已验证，其余几个指示灯待核对；内核起始偏移 `0x900000`，刷前务必备份原厂分区 | `sysupgrade.bin` + `initramfs.itb`<br>[刷机方案总览](docs/flashing/README.md) |
| **创维 Skyworth SK-D841N**<br>*(移动带电话口版)* | `skyworth_sk-d841n` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 多制式 10G PON + 1× 2.5G (`RTL8226/8221B`) + 3× 1G + 双 USB | <kbd>🔵 测试中</kbd><br>与 D840N 同源硬件，TTL 免改引导变量（写入 `0x200000` 活动槽） | `sysupgrade.bin` + `initramfs.itb`<br>[刷机方案总览](docs/flashing/README.md) |
| **中兴 ZXHN F7015MV3**<br>*(移动版 `vid=2`)* | `zte_f7015mv3` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 多制式 10G PON + 1× 2.5G (`RTL8226B`) + 3× 1G + USB 3.0/2.0 | <kbd>🔵 测试中</kbd><br>TTL 需改引导变量（`16M @0x1700000 + 216M UBI`） | `sysupgrade.bin` + `initramfs.itb`<br>[刷机方案总览](docs/flashing/README.md) |
| **中兴 ZXHN F7015UV3b**<br>*(联通版 `vid=80`)* | `zte_f7015uv3b` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 多制式 10G PON + 1× 2.5G (`RTL8221B/8226B/ZX279051`) + 3× 1G + 双 USB | <kbd>🔵 测试中</kbd><br>TTL 需改引导变量（`16M @0x1700000 + 216M UBI`） | `sysupgrade.bin` + `initramfs.itb`<br>[TTL 刷机教程](docs/flashing/ttl-flash-f7015uv3b.md) |
| **星网锐捷 STAR SG651H** | `star_sg651h` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 10G XG-PON (`UX3361`) + 1× 2.5G (`YT8821`) + 3× 1G | <kbd>🟢 已验证</kbd><br>真机实测通过（`12M @0x200000 + 224M UBI`，保留原厂 `usercfg`/`parameter tags` 只读） | `sysupgrade.bin` + `initramfs.itb`<br>[刷机方案总览](docs/flashing/README.md) |

### 3. Wi-Fi 6 / Wi-Fi 7 光猫与 FTTR 主网关（19 款，含 `ZX279133` 双核与 `ZX279132` 四核）

| 机型 | Profile 名称 | 芯片 / 内存 / 闪存 | 光口、网口、Wi-Fi 与 FTTR 规格 | 适配状态与说明 | 固件产物与刷机说明 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **中兴 ZXHN G7615AV5**<br>*(FTTR 主网关 `vid=104`)* | `zte_g7615av5` | ZX279133 (双核)<br>512M / 256M SPI-NAND | Combo PON + 1× 2.5G (`ZX279201A`+`RTL8226B`) + 3× 1G + 双 USB + **Wi-Fi 6** (`MT7916`) + `zte-fttrd` | <kbd>🟢 已验证</kbd><br>XG-PON / GPON / 10G-EPON、2.5G 口及 5GHz 160MHz 无线长时间压测稳定 | `sysupgrade.bin` + `initramfs.itb`<br>[TTL 刷机教程](docs/flashing/ttl-flash-g7615av5.md) |
| **中兴 ZXHN F7615MV3**<br>*(移动版 `vid=29`)* | `zte_f7615mv3` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 多制式 10G PON + 1× 2.5G (`RTL8221B/8226B`) + 3× 1G + 双 USB + **Wi-Fi 6** (`MT7916`) | <kbd>🟢 已验证</kbd><br>兼容两款不同 OOB 规格闪存批次，光口 O5、2.5G、Wi-Fi 与双 USB 全部通过实测 | `sysupgrade.bin` + `initramfs.itb`<br>[TTL 刷机教程](docs/flashing/ttl-flash-f7615mv3.md) |
| **中兴 ZXHN F7615TV3**<br>*(电信版 `vid=142`)* | `zte_f7615tv3` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 多制式 10G PON + 1× 2.5G (`ZX279051`/`RTL8221B`) + 3× 1G + USB + **Wi-Fi 6** (`MT7916`) | <kbd>🔵 测试中</kbd><br>板级 DTS 已按真机逐路实测写入 5 个面板灯与 RESET 键；本机 `wlan` 校准分区被此前跨机型刷写擦除，Wi-Fi 需回填同型号备份后才可用 | `sysupgrade.bin` + `initramfs.itb`<br>[刷机方案总览](docs/flashing/README.md) |
| **创维 Skyworth SK-D847N**<br>*(移动版 `vid=2`)* | `skyworth_sk-d847n` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 多制式 10G PON + 1× 2.5G (`RTL8221B`) + 3× 1G + 双 USB + **Wi-Fi 6** (`MT7916`) | <kbd>🟢 已验证</kbd><br>TTL 免改 U-Boot 环境变量（`zxboot-ubi`，196M UBI） | `sysupgrade.bin` + `initramfs.itb`<br>[TTL 刷机教程](docs/flashing/ttl-flash-sk-d847n.md) |
| **创维 Skyworth SK-D849L**<br>*(移动版 `vid=0 / TDY09`)* | `skyworth_sk-d849l` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 多制式 10G PON + 4× 1G（内部 GE PHY，无 2.5G 口） + 1× USB 3.0 + 1× USB 2.0 + **Wi-Fi 6** (`MT7916`) | <kbd>🔵 测试中</kbd><br>TTL 免改 U-Boot 环境变量（`zxboot-ubi`，196M UBI）；2026-12-26 实机刷入验证：4× 1G、双频 MT7916、双 USB、196M UBI 正常，PON 注册/拨号待带纤实测 | `sysupgrade.bin` + `initramfs.itb`<br>[TTL 刷机教程](docs/flashing/ttl-flash-sk-d849l.md) |
| **中兴 ZXHN G7615A**<br>*(移动/联通 `vid=139`)* | `zte_g7615a` | **ZX279132 (四核)**<br>512M / 256M SPI-NAND | 双光芯片上行 (`GN28L95+GN25L95`) + 1× 2.5G + 3× 1G + 双 USB + **Wi-Fi 6** (`MT7916`) | <kbd>🟢 已验证</kbd><br>基于 Syzygy U-Boot 双 UBI 分区持久化、Wi-Fi 与 USB 均已实测（外置 FPGA 从光猫口暂不支持） | `sysupgrade.bin` + `initramfs.itb`<br>[Syzygy 刷机说明](docs/flashing/ttl-flash-g7615.md) |
| **中兴 ZXHN F7615MV30**<br>*(移动版 `vid=83`)* | `zte_f7615mv30` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 10G XG-PON + 1× 2.5G (`RTL8221B`) + 3× 1G + 双 USB + **Wi-Fi 6** (`MT7916`) | <kbd>🟢 已验证</kbd><br>闪存冷启、XG-PON 带纤 O5 注册、2.5G/千兆网口、Wi-Fi 6 与双 USB 均已实测通过 | `sysupgrade.bin` + `initramfs.itb`<br>[刷机方案总览](docs/flashing/README.md) |
| **中兴 ZXHN G7715V5**<br>*(移动 Wi-Fi 7 FTTR)* | `zte_g7715v5` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 10G PON + 1× 2.5G (`ZX279201`+`RTL8221B`) + 3× 1G + 双 USB + **Wi-Fi 7** (`QCN9224`) | <kbd>🟡 部分可用</kbd><br>闪存持久化、XG-PON 拨号与双 USB 已实测正常；**`QCN9224` Wi-Fi 7 无线与下行 FTTR 暂不可用，仍在修复** | `sysupgrade.bin` + `initramfs.itb`<br>[TTL 刷机教程](docs/flashing/ttl-flash-g7715v5.md) |
| **中兴 ZXHN HX5-FM1Pro**<br>*(移动 FTTR `vid=155`)* | `zte_hx5_fm1pro` | **ZX279132 (四核)**<br>512M / 256M SPI-NAND | 多制式 10G PON + 1× 2.5G (`RTL8221B`) + 3× 1G + 双 USB + **Wi-Fi 6** (`MT7916`) | <kbd>🟡 部分可用</kbd><br>10G-EPON 冷启、Wi-Fi 供电控制与 `40M+192M` 分区已验证；原厂引导验签，需配合 BootWeb 或第三方引导器启动 | `sysupgrade.bin` + `initramfs.itb`<br>[刷机方案总览](docs/flashing/README.md) |
| **中国移动 CMDC HX5-FM1Pro**<br>*(移动 FTTR `vid=155` · Syzygy)* | `cmdc_hx5-fm1pro` | **ZX279132 (四核)**<br>512M / 256M SPI-NAND | 多制式 10G PON + 1× 2.5G (`RTL8221B`) + 3× 1G + 双 USB + **Wi-Fi 6** (`MT7916`) | <kbd>🟢 已验证</kbd><br>Syzygy M6.17-OPEN (`prod-single-104`) 断电冷启、热重启、Wi-Fi 6、双 USB 与 LAN 灯实测通过 | `sysupgrade.bin` + `initramfs.itb`<br>[Syzygy 刷机说明](docs/flashing/ttl-flash-g7615.md) |
| **中兴 ZXHN G7615**<br>*(联通 `vid=57` / 电信 `vid=141`)* | `zte_g7615` | **ZX279132 (四核)**<br>512M / 256M SPI-NAND | 多制式 10G PON + 1× 2.5G (`RTL8221B`) + 3× 1G + 双 USB + **Wi-Fi 6** (`MT7916`) | <kbd>🔵 测试中</kbd><br>采用 Syzygy 双 UBI 持久化方案（原厂 U-Boot 可 TFTP 跑内存版，刷入闪存需先刷现代 Syzygy U-Boot） | `sysupgrade.bin` + `initramfs.itb`<br>[TTL 与引导教程](docs/flashing/ttl-flash-g7615.md) |
| **中兴 ZXHN G7615V2**<br>*(联通 FTTR `vid=77`)* | `zte_g7615v2` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 多制式 10G PON + 1× 2.5G (`ZX279201`+`RTL8226B`) + 3× 1G + 双 USB + **Wi-Fi 6** + `zte-fttrd` | <kbd>🔵 测试中</kbd><br>TTL 需改引导变量（`16M @0x1700000 + 216M UBI`） | `sysupgrade.bin` + `initramfs.itb`<br>[TTL 刷机教程](docs/flashing/ttl-flash-g7615v2.md) |
| **中兴 ZXHN F7615UV3b**<br>*(联通 FTTR `vid=63`)* | `zte_f7615uv3b` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 多制式 10G PON + 1× 2.5G (`RTL8221B/8226B`) + 3× 1G + 双 USB + **Wi-Fi 6** (`MT7916`) | <kbd>🔵 测试中</kbd><br>TTL 需改引导变量（下行 FTTR 口暂未适配） | `sysupgrade.bin` + `initramfs.itb`<br>[TTL 刷机教程](docs/flashing/ttl-flash-f7615uv3b.md) |
| **创维 Skyworth SK-D849N CU**<br>*(联通版 `vid=2`)* | `skyworth_sk-d849n-cu` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 10G PON + 1× 2.5G (`RTL8221B`) + 3× 1G + 双 USB + 可选 **Wi-Fi 6** (`MT7916`) | <kbd>🔵 测试中</kbd><br>TTL 需改引导变量（默认未勾无线包，带无线卡机器可在 `menuconfig` 勾选 `mt76`） | `sysupgrade.bin` + `initramfs.itb`<br>[TTL 刷机教程](docs/flashing/ttl-flash-sk-d849n-cu.md) |
| **中移铁通 CMDC DCMG150**<br>*(Combo PON + FTTR)* | `cmdc_dcmg150` | ZX279133 (双核)<br>512M / 256M 并行 NAND | Combo PON + 1× 2.5G (`ZX279201A`+`YT8821`) + 3× 1G + `UX3326C` FTTR + **Wi-Fi 6** | <kbd>🟡 部分可用</kbd><br>已验证持久化及冷启动（185 MiB UBI），[已知问题](docs/flashing/ttl-flash-dcmg150.md#九已知问题) | `sysupgrade.bin` + `initramfs.itb`<br>[安装与恢复指南](docs/flashing/ttl-flash-dcmg150.md) |
| **中国移动 FXM6000**<br>*(繁星 FTTR 主网关)* | `cmcc_fxm6000` | ZX279133 (双核)<br>512M / 256M 并行 NAND | XG-PON + 1× 2.5G (`ZX279201`+`YT8821C`) + 3× 1G + USB 3.0 + `UX3326` FTTR + **Wi-Fi 6** | <kbd>🧪 仅内存版</kbd><br>并行闪存免改引导分区已就绪，待真机落盘测试确认后放开直刷包 | **仅 `initramfs.itb`**<br>[调试与刷机说明](docs/flashing/ttl-flash-fxm6000.md) |
| **中兴 ZXHN G7611V2**<br>*(`vid=81` 千兆 FTTR)* | `zte_g7611v2` | ZX279133 (双核)<br>512M / 256M SPI-NAND | 10G PON + 4× 1G + 双 USB + `ZX279201` 内部 FTTR + **Wi-Fi 6** (`MT7916`) | <kbd>🧪 仅内存版</kbd><br>全原厂分区只读保护，供 TFTP 内存启动测试 | **仅 `initramfs.itb`**<br>[TFTP 内存启动说明](docs/flashing/README.md) |
| **星网锐捷 STAR SG659HZ**<br>*(联通 Wi-Fi 6)* | `star_sg659hz` | ZX279133 (双核)<br>512M / 256M SPI-NAND | XG-PON + 1× 2.5G (`YT8821`) + 3× 1G + 双 USB + **Wi-Fi 6** (`MT7916`) | <kbd>🧪 仅内存版</kbd><br>6M 内核槽压缩方案已预置，待真机刷写验证后放开 | **仅 `initramfs.itb`**<br>[TFTP 内存启动说明](docs/flashing/README.md) |
| **中兴 ZXEN G100S/G100P-17N3**<br>*(512M 闪存 Wi-Fi 7 FTTR)* | `zte_g100s-17n3` | ZX279133 (双核)<br>512M / **512M SPI-NAND** | XG-PON + 1× 2.5G (`ZX279201`+`RTL8226B`) + 4× 1G + 双 USB + `UX3326S` FTTR + **Wi-Fi 7** (`MT7993`) | <kbd>🧪 仅内存版</kbd><br>仅适用于 512M 闪存版本（不兼容 256M 版 G100P），待真机完整自检后放开 | **仅 `initramfs.itb`**<br>[TFTP 内存启动说明](docs/flashing/README.md) |

### 4. `ZX279131` 架构光猫（1 款，独立 `zx279131` 目标平台）

| 机型 | Profile 名称 | 芯片 / 内存 / 闪存 | 光口与有线规格 | 适配状态与说明 | 固件产物与刷机说明 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **锐捷 Ruijie T60G** | `ruijie_t60g` | **ZX279131**<br>512M / 256M 并行 NAND | XG-PON (`GN28L95`) + 4× 1G（支持以太网 TC flower 硬件流卸载） | <kbd>🧪 仅内存版</kbd><br>支持串口 + TFTP 64-bit FIT 内存启动，闪存已按全只读模式挂载原厂分区 | **仅 `initramfs.itb`**<br>[TFTP 内存启动说明](docs/flashing/README.md) |

---

## 快速编译

在 Debian / Ubuntu 环境下安装常见 OpenWrt 编译依赖后（完整依赖命令与细节见 [`docs/build-and-packages/build-guide.md`](docs/build-and-packages/build-guide.md)），按标准步骤编译即可：

```bash
# 1. 更新并安装软件源
./scripts/feeds update -a && ./scripts/feeds install -a

# 2. 选定机型（推荐直接运行 make menuconfig 图形化选择，也可写入最小 3 行配置）
cat > .config <<'EOF'
CONFIG_TARGET_zte=y
CONFIG_TARGET_zte_zx279133=y
CONFIG_TARGET_zte_zx279133_DEVICE_star_sg350h=y
EOF
# 若编译 ZX279131 平台机型，请改用 CONFIG_TARGET_zx279131=y 与 CONFIG_TARGET_zx279131_generic_DEVICE_ruijie_t60g=y
make defconfig

# 3. 下载源码包并编译（产出位于 bin/targets/zte/zx279133/）
make download -j$(nproc)
make -j$(nproc)
```

> **关于 SR7420（问天 BE7200 MAX）编译**：仓库不含外部引导打包文件 `sr7420-uboot.bin` 与 `sr7420-header.bin`。生成 `sysupgrade.bin` 前请按 [`docs/flashing/sr7420.md`](docs/flashing/sr7420.md) 准备文件并核对 SHA256，再通过 `SR7420_UBOOT_BIN=... SR7420_HEADER_BIN=... make -j$(nproc)` 编译。

---

## 文档目录

详细教程与开发文档按用途存放在 [`docs/`](docs/README.md) 下的五个子目录中，均提供中英文版本：

| 目录 | 中文文档 | English Docs | 内容说明 |
| :--- | :--- | :--- | :--- |
| **`docs/flashing/`** | [刷机安全须知与 33 款机型刷机总表](docs/flashing/README.md) | [Flashing Guide & 33-Board Index](docs/flashing/README.en.md) | TTL 接线防变砖须知、5 类分区方案区别，以及 22 篇单机型详细刷机步骤 |
| **`docs/build-and-packages/`** | [编译指南](docs/build-and-packages/build-guide.md) · [内置软件包与插件说明](docs/build-and-packages/packages-matrix.md) | [Build Guide](docs/build-and-packages/build-guide.en.md) · [Packages Matrix](docs/build-and-packages/packages-matrix.en.md) | 编译环境准备、特殊机型构建参数、默认驱动与可选 LuCI 插件清单 |
| **`docs/diagnostics/`** | [硬件自检、常见排障与提单指南](docs/diagnostics/selftest-and-troubleshooting.md) | [Self-Test & Troubleshooting](docs/diagnostics/selftest-and-troubleshooting.en.md) | `zwrt-ppu-selftest` 9 项自检解读、光口/无线/流控命令行排查工具与日志脱敏说明 |
| **`docs/architecture/`** | [硬件加速架构与 `ZFP V4.0` 微码表](docs/architecture/zfp-v4-acceleration.md) | [Hardware Offload & ZFP V4.0 Spec](docs/architecture/zfp-v4-acceleration.en.md) | 三层硬件流表卸载细节、PPU 指令 SRAM 分区地址表、各子系统技术规格 |
| **`docs/development/`** | [新机型适配与 PR 提交规范](docs/development/new-device-and-pr-guide.md) | [Board Porting & PR Standards](docs/development/new-device-and-pr-guide.en.md) | 原厂硬件信息采集清单、`.dts + .mk` 模板、内核补丁与微码修改规范 |

---

## 问题反馈与参与开发

### 提交 Issue

如果遇到网络不通、光口无法注册、无线异常或重启等问题，**请先通过 SSH 登录设备执行内置自检命令**，将输出的文本贴入 Issue（仅凭截图很难定位底层驱动原因；详细排查方法见 [`docs/diagnostics/selftest-and-troubleshooting.md`](docs/diagnostics/selftest-and-troubleshooting.md)）：

```bash
cat /etc/os-release && uname -a
zwrt-ppu-selftest --all
zwrt-ppu-selftest --all --json
dmesg | grep -Ei 'zx27913|npu|ppu|pon|woe|fnoffload|fttr|warn|bug|oops|panic' | tail -n 80
```

> **隐私提醒**：发帖前请自行打码日志中的 **光猫 SN、宽带 LOID / 密码、PPPoE 账号密码、公网 IP 以及设备 MAC 后三位**，切勿在公开 Issue 上传未脱敏的原厂 `parameter tags` 或整机编程器备份。

### 提交 Pull Request

欢迎提交新机型适配、Bug 修复或插件改进。动手前请先阅读 [`docs/development/new-device-and-pr-guide.md`](docs/development/new-device-and-pr-guide.md)：
- 新增机型只需添加对应的 `.dts` 和 `image/boards/community/<vendor>_<model>.mk`，必须把所有原厂引导与光/无线校准分区设为只读（`read-only;`）；尚未在真机验证写闪存前请保持 `IMAGES :=` 仅生成内存版。
- 修改内核补丁需保持 `100% 0-offset` 并折叠回原驱动补丁；涉及 NPU 微码需遵守指令槽「登记 → 注册 → 销毁」规范并在实机跑通 `zwrt-ppu-selftest --all`（`FAIL=0`）。

---

## 致谢与开源许可

ZWRT 的持续演进离不开上游开源社区的技术积累，也离不开众多玩家拆机接串口、备份分区、冒着变砖风险完成一次次真机测试。在此向所有支持本项目的项目与个人致以诚挚感谢：

### 1. 上游开源项目与技术基石

- **[OpenWrt](https://openwrt.org/) 与 [ImmortalWrt](https://github.com/immortalwrt/immortalwrt)**：提供了成熟的嵌入式构建系统、`firewall4`（`nftables`）、`ubus` / `rpcd` / `ucode` 基础架构与现代 LuCI 管理框架，使中兴平台能够无缝融入标准开源固件生态。
- **[coolsnowwolf（Lean）](https://github.com/coolsnowwolf)**：衷心感谢 Lean 在项目推进过程中给予的开发指导与技术指点，其在 OpenWrt 嵌入式生态与底层适配上的宝贵经验，帮助本项目少走了许多弯路。
- **Linux 内核与开源无线社区（`mac80211` / `mt76` / `ath12k`）**：感谢内核网络子系统以及 `mt76`、`ath12k` 维护团队的长期耕耘，让本项目得以彻底告别老旧闭源驱动，在 `MT7916`、`MT7993`、`QCN6224`、`QCN9224` 上实现全开源无线管理与 NPU 硬件卸载协同。
- **内置生态组件与主题作者**：感谢 **[@0x5826](https://github.com/0x5826)** 及 **[`0x5826/openwrt-packages-extras`](https://github.com/0x5826/openwrt-packages-extras)** 为 [`luci-app-flowproxy`](package/fxfall/luci-app-flowproxy/README.md) 提供的 `fw4` 旁路由透明分流、DNS 协同、故障切换与现代 LuCI 架构设计，以及 **[Netfilter / nftables](https://netfilter.org/)**、`iproute2`、`iputils`、`cURL` 与各公开 GeoIP / Chnroute / AdBlock 规则维护者；感谢 **prpl Foundation（`prplMesh`）** 及 Andrei Ovcharenko 的原生 OpenWrt 打包工作提供的 EasyMesh 基础栈；感谢 **`msd_lite`** 与 **`rtp2httpd`** 在 IPTV 组播转单播及快速换台（FCC）架构上的开源积累；感谢 **OpenAppFilter（OAF）** 在应用识别特征领域的探索，以及 **`luci-theme-design`**、**AeroWRT（`luci-theme-aerowrt`）** 与 **`luci-theme-argon`** 作者与维护者带来的现代 Web 界面体验。

### 2. 引导程序与硬件先行探索

- 感谢 **Syzygy U-Boot** 为中兴 `ZX279132` 四核光猫（`G7615` / `G7615A` 等）提供的现代 64-bit FIT 引导、双 UBI 分区布局与 Web 恢复支持。
- 感谢早期在中兴 `ZX279133` / `ZX279132` / `ZX279131` 平台上探索拆机引脚、整理原厂分区规律、分析光模块校准机制并无私分享资料的所有先行开发者。

### 3. 社区代码与机型适配贡献者

感谢以下直接向本仓库提交新机型适配、内核驱动修复、PON 光口校准、无线/Mesh 改进、LuCI 插件优化及刷机文档的社区开发者（按贡献记录整理，排名不分先后）：

`vhu231`、`39moe`、`1948067484`、`cc201008`、`Heroicus`、`zhoufla`、`epyc66`、`gcshr`、`nKsyn`、`Nattsu39`、`ASDguy9527`、`deepsleepv4`、`fan0312`、`oyy321`、`danbao`、`Kikoch`、`Opnwall`、`sanwupro`、`sy1989`、`xiaoxiaozhou-zcx`、`YangHaoNing-CN`、`Aabandon`、`Adams`、`aybru`、`ccqwertyui`、`cheneylaw`、`DickDock`、`DreamLighter`、`fang`、`Morrowind`、`MousenIvan`、`OCEagle`、`oneshu`、`sKyissKy`、`wyd19841002-create`、`xe5700`、`yousalovehanser`、`YuZu`（`柚子`）、`Zlion-Y`。

同时感谢每一位在 GitHub Issues 和社区群组中协助测试 `initramfs` 内存包、反馈 `zwrt-ppu-selftest` 报告、核对指示灯 GPIO 与不同运营商硬件批次差异的用户。

### 4. 开源许可证

本项目主体遵循 **[GPL-2.0-only](COPYING)** 开源许可证；仓库内收录的各独立软件包、固件与主题组件分别遵循其各自声明的开源许可证（GPL-2.0、Apache-2.0、BSD、MIT、AGPL-3.0 等）。
