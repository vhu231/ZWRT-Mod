# ZTE ZXSLC SR1010 / SR1010 Max 刷机与 TTL 说明

- **适用机型**：
  - **ZTE ZXSLC SR1010**（双槽标准版，`zte_zxslc-sr1010`）— **已实测**
  - **ZTE ZXSLC SR1010 Max**（合并大空间单槽版，`zte_zxslc-sr1010-max`）— **已实测**
- **硬件规格**：`ZX279133`（双核 A53）、512 MiB DDR、128 MiB SPI-NAND、1× 2.5G WAN + 4× 2.5G LAN（`RTL8372N`）+ USB

---

## 一、固件产物

| 机型 | 内存版（救砖/调试） | 正式刷写包 |
| :--- | :--- | :--- |
| **SR1010（双槽标准版）** | `immortalwrt-zte-zx279133-zte_zxslc-sr1010-initramfs.itb` | `immortalwrt-zte-zx279133-zte_zxslc-sr1010-squashfs-sysupgrade.bin`（原厂包格式） |
| **SR1010 Max（合并单槽版）** | `immortalwrt-zte-zx279133-zte_zxslc-sr1010-max-initramfs.itb` | `immortalwrt-zte-zx279133-zte_zxslc-sr1010-max-squashfs-sysupgrade.bin`（`sysupgrade-tar`） |

---

## 二、常规免拆机刷机方式（推荐）

### 1. SR1010（双槽标准版）

`zte_zxslc-sr1010-squashfs-sysupgrade.bin` 与中兴原厂升级包逐字节格式兼容（含 512B 版本头、原厂二级 U-Boot、`AES-128-ECB(FIT)` 与明文 SquashFS），**无需拆机接 TTL**：

1. **从原厂系统首次刷入**：直接在原厂 Web 管理后台的“本地升级”页面上传 `immortalwrt-zte-zx279133-zte_zxslc-sr1010-squashfs-sysupgrade.bin` 即可写入另一槽位并切换启动。
2. **在 ZWRT 内升级或双槽切换**：
   - 使用 LuCI **系统 → 备份与升级** 或 SSH 执行 `sysupgrade` 刷入另一槽位（`firmware-slot1 @ 0x600000` / `firmware-slot2 @ 0x2f00000`，各 `41 MiB`）。
   - 借助 `Plugin/.owrt`（`0x5800000`, `40 MiB`）保留共享叠加配置，可使用 `zte-fwslot` 在 ZWRT 与原厂系统之间双槽互切。

### 2. SR1010 Max（合并大空间单槽版）

SR1010 Max 回收合并原厂 `firmware-slot1 + firmware-slot2 + Plugin = 122 MiB`，重划为：
- `kernel`：`16 MiB @ 0x00600000`
- `ubi`：`106 MiB @ 0x01600000`（动态 `ubi0:rootfs` + `ubi0:rootfs_data`）

> [!CAUTION]
> **单向布局提示**：升级至 SR1010 Max 后，`platform.sh` 会明确拒绝直接刷回双槽/原厂升级包。在切换到 Max 之前，**务必先在双槽 ZWRT 下完整备份原厂只读与双槽 MTD 分区**！

- **从原厂或双槽首次转单槽（社区实测 #604）**：
  1. 接好 TTL 与 TFTP 服务器，将电脑网线接至路由器 **WAN 口**（U-Boot 下 `eth0`），按第三节步骤通过 TFTP 内存引导 `immortalwrt-zte-zx279133-zte_zxslc-sr1010-max-initramfs.itb`（引导后系统即呈现 `kernel 16 MiB + ubi 106 MiB` 单槽布局）。
  2. 进入 `initramfs` 后将网线改插 **LAN 口**，在 LuCI **系统 → 备份与升级** 上传 `immortalwrt-zte-zx279133-zte_zxslc-sr1010-max-squashfs-sysupgrade.bin`（**不保留配置**）或 SSH 执行 `sysupgrade -n /tmp/immortalwrt-zte-zx279133-zte_zxslc-sr1010-max-squashfs-sysupgrade.bin` 完成固化（由 `zte-fwslot flash-single` + `nand_do_upgrade` 执行）。
- **已在 SR1010 Max 系统内升级**：直接使用 LuCI 上传 `zte_zxslc-sr1010-max-squashfs-sysupgrade.bin` 或执行 `sysupgrade` 即可。

---

## 三、TTL 串口参数与 U-Boot 引导说明

| 项目 | 说明 |
| :--- | :--- |
| **串口参数** | `115200 8N1`，流控 `None`，`3.3V`（禁接 VCC） |
| **板载 UART 焊盘参考（星云 MAX，社区实测 #74）** | 4-pin 排针从上到下依次为 `1. GND` / `2. TX` / `3. RX` / `4. VCC`（禁接 VCC）。注意社区反馈（#74）主板丝印的 `2/3` 脚与常规标法可能相反（`2` 脚接 USB-TTL 的 `TX`、`3` 脚接 USB-TTL 的 `RX` 方可通信）；如上电无回显，请优先对调 `TX`/`RX` 两线。 |
| **原厂 U-Boot 参数** | `U-Boot 2021.01`（二级 `cspboot`），`baudrate=115200`、`bootdelay=2`、`ethact=eth0`（对应 **WAN 口**，默认 `192.168.1.1`）、`console=ttyAMA0,115200n8` |
| **进入 U-Boot 控制台（社区实测 #604）** | 上电串口出现 `*** Press 1 means entering boot mode***` 倒计时时按数字键 **`1`** 中断启动，进入控制台需输入解锁密码（社区单机实测密码 `5cE080@fyBD`，**仅作单机参考，不同出厂批次/版本可能不同，不保证通用**）。进入后具备完整 `help` / `bdinfo` / `tftpboot` / `bootm` / `nand` 命令。 |

### TTL + TFTP 内存引导 `initramfs.itb`（救砖 / 转单槽）

1. 将电脑直连路由器 **WAN 口**（U-Boot `eth0`），配置静态 IP（如 `192.168.1.100/24`）并启动 TFTP 服务，将 `*-initramfs.itb` 放入 TFTP 根目录。
2. 在 U-Boot 控制台执行（**仅在当前会话 `setenv`，切勿 `saveenv` 覆盖原厂环境**）：

```text
setenv ipaddr 192.168.1.1
setenv serverip 192.168.1.100
# 限制 FDT/initrd 重定位地址低于 DTS 高端 no-map 保留内存（0x9d500000..0x9fffffff），
# 避免压中 se_hash@9e100000 导致 zx279133-eth 初始化返回 -ENOMEM (-12)
setenv bootm_low 0x80000000
setenv bootm_size 0x1b400000
setenv fdt_high 0x9b000000
setenv initrd_high 0x9b000000
tftpboot 0x84000000 immortalwrt-zte-zx279133-zte_zxslc-sr1010-max-initramfs.itb
bootm 0x84000000
```

> [!IMPORTANT]
> 1. `zx279133-sr1010.dts` 在 512 MiB DDR 高端 `0x9d500000..0x9fffffff` 定义了 `ipsec`/`idm`/`se_hash`/`bmu` 四段 `no-map` 保留区；若不设置上述 4 个环境变量，U-Boot 默认会将 FDT/initrd 重定位至高位并压中 `se_hash@9e100000`，引起 NPU/以太网初始化失败。
> 2. **严禁直接执行 `nand erase` / `nand write` 触碰第四节所列只读分区**；双槽均无法启动时优先用上述 TFTP `initramfs` 救砖，或使用编程器恢复事先备份的 `mtd` 镜像。

---

## 四、防变砖红线（严禁擦除的只读分区）

以下原厂关键分区必须全程保持只读保护，**严禁擦除或覆盖**：

| 分区名 | 起始偏移 | 大小 | 说明 |
| :--- | :--- | :--- | :--- |
| `bootloader` (`mtd0`) | `0x00000000` | `1 MiB` | 原厂引导程序（RO） |
| `tags` (`mtd1`) | `0x00100000` | `1 MiB` | 机身标识/MAC/参数标签（RO） |
| `usercfg` (`mtd2`) | `0x00200000` | `2 MiB` | 原厂用户配置区（RO） |
| `defcfg` (`mtd3`) | `0x00400000` | `2 MiB` | 原厂默认配置区（RO） |
