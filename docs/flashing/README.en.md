# Flashing Safety Rules, Partition Schemes & 34-Board Index

[简体中文](README.md) | **English** · [Back to Project Root](../../README.en.md) · [Documentation](../README.en.md)

This directory covers **UART-TTL safety precautions, the five bootloader/partition schemes, and per-board flashing guides** for all **34 supported boards**.

> [!WARNING]
> **Five Mandatory Safety Rules Before Flashing**
> 1. **Use 3.3V Logic Only — Never Connect `VCC`**: Wire **only `TX`, `RX`, and `GND`** on a `3.3V` USB-TTL adapter. Applying 5V logic or wiring `VCC` can permanently damage the SoC.
> 2. **Serial Settings**: **`115200` baud, `8N1`**, with both hardware and software flow control set to **`None`**.
> 3. **Never Erase Factory Read-Only & Calibration Partitions**: Partitions such as `boot` / `u-boot` / `bootloader`, `others`, `parameter tags` / `tags`, `GN25L95_datas`, `wlan` / `wlan_ext` / `wifi`, `usercfg`, `middle` / `middleware`, and `bbt_reserved` hold per-unit optical laser LUTs and Wi-Fi calibration data. **Partition offsets vary across models and carrier variants — never copy raw erase commands from another board.**
> 4. **Boot `initramfs.itb` in RAM & Back Up First**: Always boot `*-initramfs.itb` over TFTP first (**without running `saveenv`**), check `cat /proc/mtd`, and save full `dd` backups of all read-only/calibration partitions to your computer.
> 5. **Change U-Boot `env` Only After Flashing `sysupgrade.bin`**: On `nand-ubi` boards requiring custom `mtdparts` / `bootcmd`, run `sysupgrade -n` from the RAM image first, then interrupt the reboot into U-Boot to update and `saveenv` the boot variables.

---

## 1. Five Bootloader & Flash Partition Schemes

| Scheme | Example Boards | Edit U-Boot `env`? | How It Works |
| :--- | :--- | :--- | :--- |
| **1. Vendor Dual-Slot**<br>*(`vendor-dualslot`)* | `SR1010`, `SR7420` | **No** | Preserves stock A/B firmware slots and `Plugin/.owrt` overlay. `SR1010` switches freely with stock; `SR7420` flashes Slot B from stock Slot A via `/bin/fw_flashing -f` with automatic rollback |
| **2. Stock `zxboot-ubi`** | `SG350H`, `HX5-9saLite`, `SK-D840N`, `SK-D841N`, `SK-D847N`, `SK-D849L`, `DCMG150` (plus RAM-only `FXM6000`, `SG659HZ`) | **No** | Compatible with stock `zxboot`: boots a `0x99999999`-wrapped pure-FIT `kernel1` slot (matching `#conf@<ZXICVID>`), with remaining writable flash concatenated into dynamic UBI |
| **3. Standard `nand-ubi`** | `SR1010 Max`, `SG651H`, `F7005MV3/TV3`, `F7015MV3/TV3/UV3b`, `F7615MV3/MV30/UV3b`, `G7615AV5`, `G7615V2`, `G7715V5`, `SK-D849N CU`, `SK-D840L`, `HX5-FM1Pro`, `G100P-17N3 (256M)` | **Yes (`bootcmd`/`mtdparts`)**<br>*(except SR1010 Max)* | Keeps factory calibration partitions read-only and merges remaining flash into raw FIT `kernel` + shared `linux,ubi` (no stock fallback slot remains; keep backups) |
| **4. Syzygy Dual-UBI**<br>*(`prod-single-104`)* | `G7615` (V1), `G7615A` | Requires **Syzygy U-Boot** | `ZX279132` quad-core layout: `13M` RO factory guard + `12M` 64-bit FIT `kernel` + `1M` `bootmeta` + `104M` `rootfs` UBI + `125M` `rootfs_data` UBIFS (`platform.sh` refuses flashing if `mtd0` still runs stock U-Boot 2016.01) |
| **5. RAM-Boot Testing**<br>*(`IMAGES :=`)* | `FXM6000`, `SG659HZ`, `G100S-17N3`, `G7611V2`, `Ruijie T60G` | **Does not write flash** | Builds `*-initramfs.itb` only for non-destructive UART + TFTP boot in RAM; power-cycling returns to stock firmware |

---

## 2. 34-Board Flashing Index

> Status badges: <kbd>🟢 Verified</kbd> (15) · <kbd>🟡 Partial</kbd> (6) · <kbd>🔵 Testing</kbd> (8) · <kbd>🧪 RAM-only</kbd> (5)

### 2.1 Ethernet & Wi-Fi 7 Routers (4 Boards, No Fiber Port)

| Model | Target Profile | Status | Flash / Boot Scheme | Default Artifacts | Guide |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **ZTE ZXSLC SR1010** | `zte_zxslc-sr1010` | <kbd>🟢 Verified</kbd> | Vendor dual-slot (`41M×2` + `Plugin/.owrt`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sr1010.md](ttl-flash-sr1010.md) |
| **ZTE ZXSLC SR1010 Max** | `zte_zxslc-sr1010-max` | <kbd>🟢 Verified</kbd> | Merged single-slot (`16M kernel + 106M ubi`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sr1010.md](ttl-flash-sr1010.md) |
| **ZTE ZXHN Z500** | `zte_zxhn-z500` (`zx279128`) | <kbd>🟡 Partial</kbd> | `kernel2(mtd8) + openwrt(mtd9) + vendor_header(mtd13)` | `sysupgrade.bin` + `initramfs.uImage` | [ttl-flash-zxhn-z500.md](ttl-flash-zxhn-z500.md) |
| **ZTE ZXSLC SR7420** *(BE7200 MAX)* | `zte_zxslc-sr7420` | <kbd>🟡 Partial</kbd> | Vendor dual-slot (`80M×2` + `Plugin/.owrt`, Slot A stock fallback) | `sysupgrade.bin` (with external blobs) | [ttl-flash-sr7420.md](ttl-flash-sr7420.md) · [Notes](sr7420.md) |

### 2.2 Wired 10G PON ONUs (11 Boards, No Wi-Fi)

| Model | Target Profile | Status | Flash / Boot Scheme | Default Artifacts | Guide |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **STAR SG350H** *(SG351 / SG350 v1.1)* | `star_sg350h` | <kbd>🟢 Verified</kbd> | `zxboot-ubi` zero-env (`32M + 211M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sg350h.md](ttl-flash-sg350h.md) |
| **CMDC HX5-9saLite** *(OEM F627 V6.0)* | `cmdc_hx5-9salite` | <kbd>🟢 Verified</kbd> | `zxboot-ubi` zero-env (`32M + 211M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-hx5-9salite.md](ttl-flash-hx5-9salite.md) |
| **Skyworth SK-D840N** *(CMCC `vid=5`)* | `skyworth_sk-d840n` | <kbd>🟢 Verified</kbd> | `zxboot-ubi` zero-env (`32M + 196M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sk-d840n.md](ttl-flash-sk-d840n.md) |
| **Skyworth SK-D840L** *(CT `vid=5 / TDY0A`)* | `skyworth_sk-d840l` | <kbd>🟢 Verified</kbd> | `nand-ubi` env-switch (`22M @0x200000 + 224M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sk-d840l.md](ttl-flash-sk-d840l.md) |
| **Skyworth SK-D841N** *(CMCC w/ POTS)* | `skyworth_sk-d841n` | <kbd>🔵 Testing</kbd> | `zxboot-ubi` zero-env (`32M @0x200000 + 196M UBI`) | `sysupgrade.bin` + `initramfs.itb` | Sister flow: [ttl-flash-sk-d840n.md](ttl-flash-sk-d840n.md) (check slot offset) |
| **ZTE ZXHN F7005MV3** *(CMCC)* | `zte_f7005mv3` | <kbd>🟢 Verified</kbd> | `nand-ubi` env-switch (`16M + 233M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-f7005mv3.md](ttl-flash-f7005mv3.md) |
| **ZTE ZXHN F7005TV3** *(CT `vid=4`)* | `zte_f7005tv3` | <kbd>🟢 Verified</kbd> | `nand-ubi` env-switch (`16M @0x1700000 + 216M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-f7005tv3.md](ttl-flash-f7005tv3.md) |
| **ZTE ZXHN F7015MV3** *(CMCC `vid=2`)* | `zte_f7015mv3` | <kbd>🔵 Testing</kbd> | `nand-ubi` env-switch (`16M @0x1700000 + 216M UBI`) | `sysupgrade.bin` + `initramfs.itb` | Sister flow: [ttl-flash-f7015uv3b.md](ttl-flash-f7015uv3b.md) (verify `/proc/mtd`) |
| **ZTE ZXHN F7015TV3** *(CT `vid=1`)* | `zte_f7015tv3` | <kbd>🟡 Partial</kbd> | `nand-ubi` env-switch (`16M @0x900000 + 230M UBI`, 4M RO `parameter tags`) | `sysupgrade.bin` + `initramfs.itb` | Standard `nand-ubi` flow (**kernel at `0x900000`, back up first**) |
| **ZTE ZXHN F7015UV3b** *(CU `vid=80`)* | `zte_f7015uv3b` | <kbd>🔵 Testing</kbd> | `nand-ubi` env-switch (`16M @0x1700000 + 216M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-f7015uv3b.md](ttl-flash-f7015uv3b.md) |
| **STAR SG651H** | `star_sg651h` | <kbd>🟢 Verified</kbd> | `nand-ubi` (`12M @0x200000 + 224M UBI`) | `sysupgrade.bin` + `initramfs.itb` | Standard `nand-ubi` flow (keeps OEM `usercfg`/`parameter tags` RO) |

### 2.3 Wi-Fi 6 / Wi-Fi 7 PON & FTTR Gateways (18 Boards, `ZX279133` & `ZX279132`)

| Model | Target Profile | Status | Flash / Boot Scheme | Default Artifacts | Guide |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **ZTE ZXHN G7615AV5** *(FTTR `vid=104`)* | `zte_g7615av5` | <kbd>🟢 Verified</kbd> | `nand-ubi` env-switch (`16M @0x1700000 + 217M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-g7615av5.md](ttl-flash-g7615av5.md) |
| **ZTE ZXHN F7615MV3** *(CMCC `vid=29`)* | `zte_f7615mv3` | <kbd>🟢 Verified</kbd> | `nand-ubi` env-switch (`16M @0x1700000 + 216M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-f7615mv3.md](ttl-flash-f7615mv3.md) |
| **Skyworth SK-D847N** *(CMCC `vid=2`)* | `skyworth_sk-d847n` | <kbd>🟢 Verified</kbd> | `zxboot-ubi` zero-env (`32M + 196M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sk-d847n.md](ttl-flash-sk-d847n.md) |
| **Skyworth SK-D849L** *(CMCC `vid=0 / TDY09`)* | `skyworth_sk-d849l` | <kbd>🔵 Testing</kbd> | `zxboot-ubi` zero-env (`32M + 196M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sk-d849l.md](ttl-flash-sk-d849l.md) |
| **ZTE ZXHN G7615A** *(`ZX279132` dual-BoB `vid=139`)* | `zte_g7615a` | <kbd>🟢 Verified</kbd> | Syzygy `prod-single-104` (`12M + 104M + 125M`) | `sysupgrade.bin` + `initramfs.itb` | Syzygy flow: [ttl-flash-g7615.md](ttl-flash-g7615.md) |
| **ZTE ZXHN F7615MV30** *(CMCC `vid=83`)* | `zte_f7615mv30` | <kbd>🟢 Verified</kbd> | `nand-ubi` env-switch (`16M @0x1700000 + 217M UBI`) | `sysupgrade.bin` + `initramfs.itb` | Sister flow: [ttl-flash-f7615mv3.md](ttl-flash-f7615mv3.md) (no trailing BBT partition) |
| **ZTE ZXHN G7715V5** *(CMCC Wi-Fi 7 FTTR)* | `zte_g7715v5` | <kbd>🟡 Partial</kbd> | `nand-ubi` env-switch (`16M @0x1700000 + 217M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-g7715v5.md](ttl-flash-g7715v5.md) |
| **ZTE ZXHN HX5-FM1Pro** *(`ZX279132` CMCC `vid=155`)* | `zte_hx5_fm1pro` | <kbd>🟡 Partial</kbd> | 64-bit FIT `conf@132SG` (`40M @0x1700000 + 192M UBI`) | `sysupgrade.bin` + `initramfs.itb` | BootWeb / compatible unsigned-FIT loader |
| **ZTE ZXHN G7615** *(`ZX279132` CU/CT/CMCC)* | `zte_g7615` | <kbd>🔵 Testing</kbd> | Syzygy `prod-single-104` (`12M + 104M + 125M`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-g7615.md](ttl-flash-g7615.md) |
| **ZTE ZXHN G7615V2** *(CU FTTR `vid=77`)* | `zte_g7615v2` | <kbd>🔵 Testing</kbd> | `nand-ubi` env-switch (`16M @0x1700000 + 216M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-g7615v2.md](ttl-flash-g7615v2.md) |
| **ZTE ZXHN F7615UV3b** *(CU FTTR `vid=63`)* | `zte_f7615uv3b` | <kbd>🔵 Testing</kbd> | `nand-ubi` env-switch (`16M @0x1700000 + 216M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-f7615uv3b.md](ttl-flash-f7615uv3b.md) |
| **Skyworth SK-D849N CU** *(CU `vid=2`)* | `skyworth_sk-d849n-cu` | <kbd>🔵 Testing</kbd> | `nand-ubi` env-switch (`22M @0x200000 + 224M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-sk-d849n-cu.md](ttl-flash-sk-d849n-cu.md) |
| **CMDC DCMG150** *(Parallel NAND FTTR)* | `cmdc_dcmg150` | <kbd>🟡 Partial</kbd> | Stock `zxboot-ubi` (32 MiB kernel + 185 MiB UBI), persistent install and cold boot verified | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-dcmg150.md](ttl-flash-dcmg150.md) |
| **CMCC FXM6000** *(Parallel NAND FTTR)* | `cmcc_fxm6000` | <kbd>🧪 RAM-only</kbd> | `zxboot-ubi` prepared (RAM-boot only by default) | `initramfs.itb` only | [ttl-flash-fxm6000.md](ttl-flash-fxm6000.md) |
| **ZTE ZXHN G7611V2** *(4×1G + FTTR `vid=81`)* | `zte_g7611v2` | <kbd>🧪 RAM-only</kbd> | TFTP RAM boot (all OEM partitions RO) | `initramfs.itb` only | Section 3 generic TFTP RAM boot |
| **STAR SG659HZ** *(CU Wi-Fi 6)* | `star_sg659hz` | <kbd>🧪 RAM-only</kbd> | `zxboot-ubi` 6M LZMA prepared (RAM-boot only) | `initramfs.itb` only | Section 3 generic TFTP RAM boot |
| **ZTE ZXEN G100S/G100P-17N3** *(512M NAND Wi-Fi 7)* | `zte_g100s-17n3` | <kbd>🧪 RAM-only</kbd> | `16M @0x1c00000 + 464M UBI` prepared (RAM-boot only) | `initramfs.itb` only | Section 3 generic TFTP RAM boot |
| **ZTE ZXEN G100P-17N3 256M** *(256 MiB SPI-NAND, `vid=10`)* | `zte_g100p-17n3-256m` | <kbd>🟢 Verified</kbd> | `nand-ubi` requires env edit (`16M @0x1700000 + 213M UBI`) | `sysupgrade.bin` + `initramfs.itb` | [ttl-flash-g100p-17n3-256m.md](ttl-flash-g100p-17n3-256m.md) |

### 2.4 `ZX279131` PON ONUs (1 Board, Standalone `zx279131` Target)

| Model | Target Profile | Status | Flash / Boot Scheme | Default Artifacts | Guide |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Ruijie T60G** | `ruijie_t60g` | <kbd>🧪 RAM-only</kbd> | 64-bit FIT `config-1` TFTP RAM boot (read-only Denali NAND) | `initramfs.itb` only | Section 3 generic TFTP RAM boot |

---

## 3. Generic UART-TTL + TFTP RAM Boot

1. **Setup**:
   - Connect a `3.3V` USB-TTL adapter (`TX`/`RX`/`GND` only) and an Ethernet cable from your PC to a LAN port;
   - Open your serial terminal (`115200 8N1`, flow control `None`) and start a TFTP server (**Tftpd64** on Windows or `dnsmasq --enable-tftp` on Linux/macOS). **Allow UDP port 69 through your firewall**, or `tftpboot` will print `T T T` timeouts.
2. **Boot in RAM**:
   - Set your computer's Ethernet adapter to static IP `192.168.1.100/24` (most ZTE U-Boot builds default to `192.168.1.1`);
   - Interrupt U-Boot at power-on and run (do not run `saveenv`; append `#conf@132SG` on `ZX279132` boards or the board's FIT config name where needed):
     ```text
     setenv ipaddr 192.168.1.1
     setenv serverip 192.168.1.100
     tftpboot 0x88000000 <image-name>-initramfs.itb
     bootm 0x88000000
     ```
3. **Default Credentials**:
   - Web UI: `http://192.168.1.1` (user `root`, empty password);
   - Default Wi-Fi SSIDs: `ZWRT-2G` / `ZWRT-5G` (set a root password and WPA passphrase after logging in).
