# 刷机安全须知、五种分区方案与 34 款机型刷机总表

**简体中文** | [English](README.en.md) · [返回项目首页](../../README.md) · [文档目录](../README.md)

本目录汇总 ZWRT 当前支持的全部 **34 款机型** 的 **TTL 串口防变砖注意事项、五种引导/分区方案对比及单机型刷机教程**。

> [!WARNING]
> **刷机前必读五条安全红线**
> 1. **严禁使用 5V 电平，严禁接 `VCC` 电源脚**：必须使用 **`3.3V` USB 转 TTL 模块**，只接 **`TX`、`RX`、`GND` 三根线**，防止烧毁芯片串口引脚或倒灌主板。
> 2. **串口参数统一**：波特率 **`115200`**、数据位 `8`、停止位 `1`、无校验（**`8N1`**），硬件与软件流控均设为关闭（`None`）。
> 3. **严禁擦写原厂只读与校准分区**：如 `boot` / `u-boot` / `bootloader`、`others`、`parameter tags` / `tags`、`GN25L95_datas`、`wlan` / `wlan_ext` / `wifi`、`usercfg`、`middle` / `middleware`、`bbt_reserved` 等。其中存放着每台机器唯一的光模块发光/收光校准参数和无线校准参数，擦除后光口无法正常注册。**不同机型或不同运营商版本的分区偏移可能不同，切勿跨机型照搬擦写命令。**
> 4. **先跑内存版备份，再刷入闪存**：首次上机请先在 U-Boot 下通过 `tftpboot` 启动内存版 `*-initramfs.itb`（**不要执行 `saveenv`**），进入系统后用 `cat /proc/mtd` 核对分区，并把所有只读校准分区备份到电脑留存。
> 5. **需要修改 U-Boot 环境变量的机型，一律在刷完正式包重启时再改**：先在内存版里执行 `sysupgrade -n` 刷好 `squashfs-sysupgrade.bin`，触发重启后立即中断进 U-Boot 修改 `mtdparts` / `bootcmd` 并 `saveenv`，避免内存版测试不通过时因提前改掉引导命令导致进不去原厂系统。

---

## 一、五种引导与闪存分区方案对比

| 方案类型 | 代表机型 | 是否改 U-Boot 变量 | 工作方式与特点 |
| :--- | :--- | :--- | :--- |
| **1. 原厂双系统槽**<br>*(`vendor-dualslot`)* | `SR1010`、`SR7420` | **免改** | 保留原厂 A/B 双固件分区与 `Plugin/.owrt` 配置区；`SR1010` 可与原厂自由互切，`SR7420` 从原厂 A 槽命令行 `fw_flashing -f` 首刷 B 槽并支持启动失败自动回退 A 槽 |
| **2. 原厂 `zxboot-ubi`** | `SG350H`、`HX5-9saLite`、`SK-D840N`、`SK-D841N`、`SK-D847N`、`SK-D849L`、`DCMG150`（及内存版 `FXM6000`、`SG659HZ`） | **免改** | 直接兼容原厂 `zxboot` 引导机制，读取 `kernel1` 纯 FIT 内核槽（自动匹配本机 `ZXICVID`），其余可写空间拼接为大容量动态 UBI |
| **3. 标准 `nand-ubi`** | `SR1010 Max`、`SG651H`、`F7005MV3/TV3`、`F7015MV3/TV3/UV3b`、`F7615MV3/MV30/UV3b`、`G7615AV5`、`G7615V2`、`G7715V5`、`SK-D849N CU`、`SK-D840L`、`HX5-FM1Pro`、`G100P-17N3（256M）` | **需改 `bootcmd`/`mtdparts`**<br>*(SR1010 Max 免改)* | 原厂引导与校准分区只读保留，后部合并为裸 FIT `kernel` + 大空间 `linux,ubi`（合并后无原厂双系统回退槽，刷前务必做好备份） |
| **4. Syzygy 双 UBI**<br>*(`prod-single-104`)* | `G7615`（V1）、`G7615A` | 需先刷现代 **Syzygy U-Boot** | 面向 `ZX279132` 四核机型：`13M` 只读保护区 + `12M` 64-bit FIT `kernel` + `1M` `bootmeta` + `104M` `rootfs` UBI + `125M` `rootfs_data` UBIFS（若设备仍为原厂 2016.01 U-Boot，升级脚本会自动拒绝写入以防变砖） |
| **5. 仅内存启动测试**<br>*(`IMAGES :=`)* | `FXM6000`、`SG659HZ`、`G100S-17N3`、`G7611V2`、`Ruijie T60G` | **不写闪存** | 默认仅编译生成 `*-initramfs.itb`，通过串口 + TFTP 加载到内存运行，断电重启即恢复原厂系统 |

---

## 二、34 款机型刷机教程索引

> 状态标识：<kbd>🟢 已验证</kbd>（15 款） · <kbd>🟡 部分可用</kbd>（6 款） · <kbd>🔵 测试中</kbd>（8 款） · <kbd>🧪 仅内存版</kbd>（5 款）

### 1. 无线 / 有线路由器（4 款，无光纤口）

| 机型 | Profile 名称 | 状态 | 分区 / 引导方案 | 默认固件产物 | 刷机教程 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **中兴 ZXSLC SR1010** | `zte_zxslc-sr1010` | <kbd>🟢 已验证</kbd> | 原厂双槽 (`41M×2` + `Plugin/.owrt`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sr1010.md](ttl-flash-sr1010.md) |
| **中兴 ZXSLC SR1010 Max** | `zte_zxslc-sr1010-max` | <kbd>🟢 已验证</kbd> | 合并单槽 (`16M kernel + 106M ubi`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sr1010.md](ttl-flash-sr1010.md) |
| **中兴 ZXHN Z500** | `zte_zxhn-z500` (`zx279128`) | <kbd>🟡 部分可用</kbd> | `kernel2(mtd8) + openwrt(mtd9) + vendor_header(mtd13)` | `sysupgrade.bin` + `initramfs.uImage` | [ttl-flash-zxhn-z500.md](ttl-flash-zxhn-z500.md) |
| **中兴 问天 BE7200 MAX** *(SR7420)* | `zte_zxslc-sr7420` | <kbd>🟡 部分可用</kbd> | 原厂双槽 (`80M×2` + `Plugin/.owrt`，A 槽原厂回退) | 传入外部文件后出 `sysupgrade.bin` | [ttl-flash-sr7420.md](ttl-flash-sr7420.md) · [硬件说明](sr7420.md) |

### 2. 纯有线 10G 光猫（11 款，无 Wi-Fi）

| 机型 | Profile 名称 | 状态 | 分区 / 引导方案 | 默认固件产物 | 刷机教程 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **星网锐捷 STAR SG350H** *(兼容 SG351 / SG350 v1.1)* | `star_sg350h` | <kbd>🟢 已验证</kbd> | `zxboot-ubi` 免改 env (`32M + 211M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sg350h.md](ttl-flash-sg350h.md) |
| **中移铁通 CMDC HX5-9saLite** *(F627 V6.0)* | `cmdc_hx5-9salite` | <kbd>🟢 已验证</kbd> | `zxboot-ubi` 免改 env (`32M + 211M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-hx5-9salite.md](ttl-flash-hx5-9salite.md) |
| **创维 Skyworth SK-D840N** *(移动 `vid=5`)* | `skyworth_sk-d840n` | <kbd>🟢 已验证</kbd> | `zxboot-ubi` 免改 env (`32M + 196M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sk-d840n.md](ttl-flash-sk-d840n.md) |
| **创维 Skyworth SK-D840L** *(电信 `vid=5 / TDY0A`)* | `skyworth_sk-d840l` | <kbd>🟢 已验证</kbd> | `nand-ubi` 需改 env (`22M @0x200000 + 224M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sk-d840l.md](ttl-flash-sk-d840l.md) |
| **创维 Skyworth SK-D841N** *(移动带电话口版)* | `skyworth_sk-d841n` | <kbd>🔵 测试中</kbd> | `zxboot-ubi` 免改 env (`32M @0x200000 + 196M UBI`) | `sysupgrade.bin` + `initramfs.itb` | 同系参考 [ttl-flash-sk-d840n.md](ttl-flash-sk-d840n.md)（注意物理槽偏移） |
| **中兴 ZXHN F7005MV3** *(移动版)* | `zte_f7005mv3` | <kbd>🟢 已验证</kbd> | `nand-ubi` 需改 env (`16M + 233M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-f7005mv3.md](ttl-flash-f7005mv3.md) |
| **中兴 ZXHN F7005TV3** *(电信 `vid=4`)* | `zte_f7005tv3` | <kbd>🟢 已验证</kbd> | `nand-ubi` 需改 env (`16M @0x1700000 + 216M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-f7005tv3.md](ttl-flash-f7005tv3.md) |
| **中兴 ZXHN F7015MV3** *(移动 `vid=2`)* | `zte_f7015mv3` | <kbd>🔵 测试中</kbd> | `nand-ubi` 需改 env (`16M @0x1700000 + 216M UBI`) | `sysupgrade.bin` + `initramfs.itb` | 同系参考 [ttl-flash-f7015uv3b.md](ttl-flash-f7015uv3b.md)（先核对 `/proc/mtd`） |
| **中兴 ZXHN F7015TV3** *(电信 `vid=1`)* | `zte_f7015tv3` | <kbd>🟡 部分可用</kbd> | `nand-ubi` 需改 env (`16M @0x900000 + 230M UBI`，保留 4M `parameter tags`) | `sysupgrade.bin` + `initramfs.itb` | 通用 `nand-ubi` 流程（**内核偏移 `0x900000`，刷前先备份**） |
| **中兴 ZXHN F7015UV3b** *(联通 `vid=80`)* | `zte_f7015uv3b` | <kbd>🔵 测试中</kbd> | `nand-ubi` 需改 env (`16M @0x1700000 + 216M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-f7015uv3b.md](ttl-flash-f7015uv3b.md) |
| **星网锐捷 STAR SG651H** | `star_sg651h` | <kbd>🟢 已验证</kbd> | `nand-ubi` (`12M @0x200000 + 224M UBI`) | `sysupgrade.bin` + `initramfs.itb` | 通用 `nand-ubi` 流程（保留原厂 `usercfg`/`parameter tags` 只读） |

### 3. Wi-Fi 6 / Wi-Fi 7 光猫与 FTTR 主网关（18 款，含 `ZX279133` 与 `ZX279132`）

| 机型 | Profile 名称 | 状态 | 分区 / 引导方案 | 默认固件产物 | 刷机教程 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **中兴 ZXHN G7615AV5** *(FTTR 主网关 `vid=104`)* | `zte_g7615av5` | <kbd>🟢 已验证</kbd> | `nand-ubi` 需改 env (`16M @0x1700000 + 217M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-g7615av5.md](ttl-flash-g7615av5.md) |
| **中兴 ZXHN F7615MV3** *(移动 `vid=29`)* | `zte_f7615mv3` | <kbd>🟢 已验证</kbd> | `nand-ubi` 需改 env (`16M @0x1700000 + 216M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-f7615mv3.md](ttl-flash-f7615mv3.md) |
| **创维 Skyworth SK-D847N** *(移动 `vid=2`)* | `skyworth_sk-d847n` | <kbd>🟢 已验证</kbd> | `zxboot-ubi` 免改 env (`32M + 196M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sk-d847n.md](ttl-flash-sk-d847n.md) |
| **创维 Skyworth SK-D849L** *(移动 `vid=0 / TDY09`)* | `skyworth_sk-d849l` | <kbd>🔵 测试中</kbd> | `zxboot-ubi` 免改 env (`32M + 196M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sk-d849l.md](ttl-flash-sk-d849l.md) |
| **中兴 ZXHN G7615A** *(`ZX279132` 双光口 `vid=139`)* | `zte_g7615a` | <kbd>🟢 已验证</kbd> | Syzygy `prod-single-104` (`12M + 104M + 125M`) | `sysupgrade.bin` + `initramfs.itb` | 同系 Syzygy 流程参考 [ttl-flash-g7615.md](ttl-flash-g7615.md) |
| **中兴 ZXHN F7615MV30** *(移动 `vid=83`)* | `zte_f7615mv30` | <kbd>🟢 已验证</kbd> | `nand-ubi` 需改 env (`16M @0x1700000 + 217M UBI`) | `sysupgrade.bin` + `initramfs.itb` | 同系参考 [ttl-flash-f7615mv3.md](ttl-flash-f7615mv3.md)（无尾部 BBT 分区） |
| **中兴 ZXHN G7715V5** *(移动 Wi-Fi 7 FTTR)* | `zte_g7715v5` | <kbd>🟡 部分可用</kbd> | `nand-ubi` 需改 env (`16M @0x1700000 + 217M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-g7715v5.md](ttl-flash-g7715v5.md) |
| **中兴 ZXHN HX5-FM1Pro** *(`ZX279132` 移动 `vid=155`)* | `zte_hx5_fm1pro` | <kbd>🟡 部分可用</kbd> | 64-bit FIT `conf@132SG` (`40M @0x1700000 + 192M UBI`) | `sysupgrade.bin` + `initramfs.itb` | 需配合 BootWeb 或兼容引导器启动 |
| **中兴 ZXHN G7615** *(`ZX279132` 联通/电信/移动)* | `zte_g7615` | <kbd>🔵 测试中</kbd> | Syzygy `prod-single-104` (`12M + 104M + 125M`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-g7615.md](ttl-flash-g7615.md) |
| **中兴 ZXHN G7615V2** *(联通 FTTR `vid=77`)* | `zte_g7615v2` | <kbd>🔵 测试中</kbd> | `nand-ubi` 需改 env (`16M @0x1700000 + 216M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-g7615v2.md](ttl-flash-g7615v2.md) |
| **中兴 ZXHN F7615UV3b** *(联通 FTTR `vid=63`)* | `zte_f7615uv3b` | <kbd>🔵 测试中</kbd> | `nand-ubi` 需改 env (`16M @0x1700000 + 216M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-f7615uv3b.md](ttl-flash-f7615uv3b.md) |
| **创维 Skyworth SK-D849N CU** *(联通 `vid=2`)* | `skyworth_sk-d849n-cu` | <kbd>🔵 测试中</kbd> | `nand-ubi` 需改 env (`22M @0x200000 + 224M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sk-d849n-cu.md](ttl-flash-sk-d849n-cu.md) |
| **中移铁通 CMDC DCMG150** *(并行 NAND + FTTR)* | `cmdc_dcmg150` | <kbd>🟡 部分可用</kbd> | 原厂 `zxboot-ubi`（32 MiB 内核槽 + 185 MiB UBI），已验证持久化及冷启动 | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-dcmg150.md](ttl-flash-dcmg150.md) |
| **中国移动 FXM6000** *(繁星并行 NAND FTTR)* | `cmcc_fxm6000` | <kbd>🧪 仅内存版</kbd> | `zxboot-ubi` 已预置（当前默认仅内存启动） | 仅 `initramfs.itb` | [ttl-flash-fxm6000.md](ttl-flash-fxm6000.md) |
| **中兴 ZXHN G7611V2** *(4×1G + 内部 FTTR `vid=81`)* | `zte_g7611v2` | <kbd>🧪 仅内存版</kbd> | TFTP 内存引导（全原厂分区只读） | 仅 `initramfs.itb` | 下方第三节通用 TFTP 内存启动步骤 |
| **星网锐捷 STAR SG659HZ** *(联通 Wi-Fi 6)* | `star_sg659hz` | <kbd>🧪 仅内存版</kbd> | `zxboot-ubi` 6M 内核槽已预置（当前仅内存启动） | 仅 `initramfs.itb` | 下方第三节通用 TFTP 内存启动步骤 |
| **中兴 ZXEN G100S/G100P-17N3** *(512M NAND Wi-Fi 7)* | `zte_g100s-17n3` | <kbd>🧪 仅内存版</kbd> | `16M @0x1c00000 + 464M UBI` 已预置（当前仅内存启动） | 仅 `initramfs.itb` | 下方第三节通用 TFTP 内存启动步骤 |
| **中兴 ZXEN G100P-17N3 256M** *(256 MiB SPI-NAND `vid=10`)* | `zte_g100p-17n3-256m` | <kbd>🟢 已验证</kbd> | `nand-ubi` 需改 env (`16M @0x1700000 + 213M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-g100p-17n3-256m.md](ttl-flash-g100p-17n3-256m.md) |

### 4. `ZX279131` 架构光猫（1 款，独立 `zx279131` 目标平台）

| 机型 | Profile 名称 | 状态 | 分区 / 引导方案 | 默认固件产物 | 刷机教程 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **锐捷 Ruijie T60G** | `ruijie_t60g` | <kbd>🧪 仅内存版</kbd> | 64-bit FIT `config-1` TFTP 内存启动（只读挂载原厂并行 NAND） | 仅 `initramfs.itb` | 下方第三节通用 TFTP 内存启动步骤 |

---

## 三、通用 TTL + TFTP 内存启动参考

1. **工具与软件准备**：
   - `3.3V` USB 转 TTL 模块（CH340 / CP2102 / FT232 等）+ 网线直连电脑与设备 LAN 口；
   - 串口终端（PuTTY / MobaXterm / minicom / `screen`）与 TFTP 服务端（Windows 常用 **Tftpd64**；macOS / Linux 可用 `dnsmasq --enable-tftp`），**注意在电脑防火墙放行 UDP 69 端口**，否则 U-Boot 拉取镜像会一直显示 `T T T` 超时。
2. **单次 TFTP 内存启动命令**：
   - 将电脑有线网卡设为静态 IP `192.168.1.100/24`（多数中兴系 U-Boot 默认设备地址为 `192.168.1.1`）；
   - 上电时在串口中断进入 U-Boot，执行以下命令临时启动内存版（不要执行 `saveenv`；`ZX279132` 等部分机型需在 `bootm` 地址后加上 `#conf@132SG` 或对应配置名，以单机型文档为准）：
     ```text
     setenv ipaddr 192.168.1.1
     setenv serverip 192.168.1.100
     tftpboot 0x88000000 <固件文件名>-initramfs.itb
     bootm 0x88000000
     ```
3. **进入系统后的默认登录信息**：
   - 管理后台：`http://192.168.1.1`（用户名 `root`，默认密码为空）；
   - 默认无线名称：`ZWRT-2G` / `ZWRT-5G`（首次登录后请先在后台设置管理密码与无线 WPA 加密）。
