# Skyworth SK-D849L（中国移动 Wi-Fi 6 光猫）TTL / 免拆刷机教程

- **适用机型**：Skyworth SK-D849L（中国移动，`vid=0` / `TDY09`，HW V1.0，双频 MT7916 Wi-Fi 6）— **🟢 已验证（2026-12-26 实机刷入）**
- **Target Profile**：`skyworth_sk-d849l`
- **硬件规格**：`ZX279133`（双核 A53 @ 1.0 GHz）、512 MiB DDR（含 32 MiB NPU SE-DDR 与 32 MiB Wi-Fi WOE 预留）、256 MiB SPI-NAND（`W25N02KVZEIR`，2 KiB 页 / 128 KiB 块）、10G XG-PON/GPON/10G-EPON + **4× 1G（内部 GE PHY `0xa..0xd`，无外置 2.5G PHY）** + 1× USB 3.0 + 1× USB 2.0 + 双路 PCIe MT7916 Wi-Fi 6
- **引导特点**：**`zxboot-ubi` 零环境变量修改方案**，原厂 `U-Boot 2.0.0 20240221113239`（`bootcmd=run ub_boot;zxboot`）自动跳过已格为 UBI 的 `kernel0` 并直启 `kernel1`（`#conf@133`）
- **已知限制**：有电话口（POTS）硬件但不支持语音；4 个网口均为千兆（内部 PHY），没有 2.5G 口

---

## 一、所需固件文件

| 用途 | 文件名 |
| :--- | :--- |
| **1. 内存引导包**（放进 TFTP 目录） | `immortalwrt-zte-zx279133-skyworth_sk-d849l-initramfs.itb` |
| **2. 正式持久化包**（在内存版中刷入） | `immortalwrt-zte-zx279133-skyworth_sk-d849l-squashfs-sysupgrade.bin` |

---

## 二、硬件连接与网络准备（TTL + TFTP）

1. **TTL 串口接线**：`3.3V` USB-TTL（严禁接 `VCC`），参数 **`115200 8N1`**，流控 `None`。
2. **电脑网络配置**：静态 IP `192.168.1.100/24`（网关 `192.168.1.1`），启动 TFTP 服务端并放行 UDP 69 端口。
3. **网口连接**：网线直连电脑与光猫任意 LAN 口（4 个口均为 `lan1..lan4`，无外置 PHY）。

---

## 三、TTL + TFTP 刷机步骤

### 第 1 步：中断进入 U-Boot 并 TFTP 引导内存版

通电瞬间连续按回车 / 空格 / `Ctrl+C` 进入 U-Boot 命令行后执行（无需 `saveenv`）：

```text
setenv ipaddr 192.168.1.1
setenv serverip 192.168.1.100
tftpboot 0x88000000 immortalwrt-zte-zx279133-skyworth_sk-d849l-initramfs.itb
bootm 0x88000000#conf@133
```

### 第 2 步：备份原厂只读与校准分区

进入内存版 ZWRT（`http://192.168.1.1`，`root` 无密码）后，请务必先备份全部 6 个原厂只读分区（见第四节）。

### 第 3 步：刷入正式持久化固件

通过 LuCI（**系统 → 备份与升级**，取消勾选“保留配置”）或 SSH 执行：

```bash
sysupgrade -n /tmp/immortalwrt-zte-zx279133-skyworth_sk-d849l-squashfs-sysupgrade.bin
```

升级脚本将自动写入 `kernel1`（`32 MiB @ 0x02200000`）并建立 `196 MiB` 跨段拼接动态 UBI（`ubiconcat0` `32M @ 0x00200000` + `ubiconcat1` `164M @ 0x05c00000`，可用 `/overlay` 约 `149.3M`）。重启后原厂 `zxboot` 会自动跳过 `kernel0` 并从 `kernel1`（`conf@133`）引导正式系统。

---

## 四、防变砖红线（严禁擦除的只读分区）

本机型将 6 个原厂及校准分区原位只读保护，**严禁擦除或覆盖**：

| 分区名 | 起始偏移 | 大小 | 说明 |
| :--- | :--- | :--- | :--- |
| `boot` | `0x00000000` | `2 MiB` | 原厂 U-Boot（RO） |
| `others` | `0x04200000` | `6 MiB` | 原厂扩展区（RO，含 `UpModeInfo` / `flag_type` / `ZXICVID`） |
| `parameter tags` | `0x04800000` | `4 MiB` | MAC / SN / 出厂参数与校准（RO） |
| `usercfg` | `0x04c00000` | `8 MiB` | 原厂配置与光校准备份（RO） |
| `middleware` | `0x05400000` | `4 MiB` | 原厂中间件区（RO，`/important_bak`） |
| `wlan` | `0x05800000` | `4 MiB` | 原厂 Wi-Fi（`MT7916_EEPROM.bin`）与光校准数据区（RO） |

---

## 五、板级识别信息（来自原机完整 256 MiB 备份与实测日志）

| 项目 | 值 |
| :--- | :--- |
| 完整版本串 | `SK-D849L_X000T000R_SVN289915_VID000_DQ000` |
| 原厂 `vid` / DTS 板节点 | `vid=0`，`soc:tdy09_0@0`（`TDY09`，`V1.0`） |
| 指示灯方案 | `soc:leds_2`（`sky_valied_vid = <0x2 0x0>`），13 路 GPIO LED |
| 按键 | `restore` gpio0.0（KEY_RESTART）、`wps` gpio1.7、`wlan` gpio1.6（均低有效） |
| 网口 | 4× 1G 内部 GE PHY `0xa..0xd`（MDIO0），无外置 2.5G PHY，`mdio1` 不启用 |
| 无线 | MediaTek `MT7916` DBDC（双 PCIe，`pcie0` + `pcie1`，32 MiB WOE 卸载） |
| 光口 | `&pon_i2c`（gpio0.7/0.8），`optical_info_vendor = "GN28L97"`，`opsd` = gpio2.1 高有效，无 `txp` |
| USB | 1× USB 3.0（USB1 口，5 Gbps）+ 1× USB 2.0（USB2 口，480 Mbps），双路 xHCI |
| 闪存 | `W25N02KVZEIR`（JEDEC `ef:aa:22`，256 MiB，128 KiB 擦除块，2 KiB 页） |

---

## 六、实机验证记录（2026-12-26）

本机型已在真机写入 `sysupgrade.bin` 并从闪存启动 ZWRT（`25.12-SNAPSHOT`，内核 `7.3.10`）：

| 项目 | 实测结果 |
| :--- | :--- |
| 启动 / 存储 | `ubiblock0_0` squashfs 根 + `ubi0_1` UBIFS overlay（约 `154.8M` 可用）；`ubi` 196 MiB，1568 PEB、0 坏块 |
| 分区映射 | `mtd0 boot 2M`、`mtd1 ubiconcat0 32M`、`mtd2 kernel1 32M`、`mtd3 others`、`mtd4 parameter tags`、`mtd5 usercfg`、`mtd6 middleware`、`mtd7 wlan`、`mtd8 ubiconcat1 164M`、`mtd9 ubi 196M`，与原厂只读保护区一致 |
| 有线 | 4× 内部 GE PHY（`0xa..0xd`，ID `84b9:5032`）全部注册为 `lan1..lan4`；`lan4` 链路 up，SSH / LuCI（`http://192.168.1.1`）访问正常；无外置 2.5G PHY / ZX279201，`eth0`（XMAC0）保持 `in-band-status` 无载波空闲 |
| 无线 | MT7916 DBDC 双频 AP 均启动：`phy0` 2.4G（HE40）、`phy1` 5G（HE160）；4 KiB 校准数据从 `mtd7 wlan` 抽取并生效（PHY MAC 与 EEPROM 内容一致）。日志中 `eeprom load fail, use default bin` 属正常提示：即走固件文件 `/lib/firmware/mediatek/mt7916_eeprom.bin`（本机校准）路径 |
| 光口 | PON 驱动初始化正常（`mode=7`，`GN28L97`，NPU 流表加速激活）；本次测试未接光纤，未验证注册/拨号 |
| USB / 外设 | 双路 xHCI 注册：USB1 口（USB 3.0，实测 U 盘枚举 5 Gbps，`usb4/4-1`）、USB2 口（USB 2.0，实测 480 Mbps，`usb1/1-1`），两口均识别为 `/dev/sda`；USB 灯按口对应（USB1→`green:usb1`、USB2→`green:usb2`）；13 路 LED 与 3 个按键中断（gpio0.0 / 1.7 / 1.6）注册正常 |
| 温度 | SoC 待机约 37 °C |

> 备注：USB 指示灯按端口独立绑定（`green:usb1` = USB1 口，`green:usb2` = USB2 口），WLAN 灯使用 `phy0tpt` 触发器；Wi-Fi 吞吐、USB 挂载与 PON 拨号待后续补充测试。
