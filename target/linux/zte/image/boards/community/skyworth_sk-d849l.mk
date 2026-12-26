# SPDX-License-Identifier: GPL-2.0-only
#
# Skyworth SK-D849L (China Mobile 10G PON ONU + MT7916AN Wi-Fi 6, HW V1.0,
# vid=0 / TDY09):
#  - ZX279133 (dual Cortex-A53), 512 MiB DDR, 256 MiB SPI-NAND
#    (Winbond W25N02KVZEIR, JEDEC ef:aa:22, 2 KiB page / 128 KiB eraseblock).
#  - 4x 1GbE internal GE PHYs 0xa..0xd (@ MDIO0 -> SMAC0..3 -> lan1..4),
#    NO external 2.5G PHY (`outerphy_desc_name` all empty in stock DTB active
#    node `tdy09_0@0`; live dmesg prints `sky: lan:[4]`), 1x USB 3.0 + 1x USB 2.0 +
#    MediaTek MT7916AN DBDC Wi-Fi 6 over dual PCIe + 32 MiB WOE offload.
#  - Stock U-Boot 2.0.0 20240221113239 (`bootcmd=run ub_boot;zxboot`) uses the
#    same A/B kernel slot + factory RO window layout as SK-D847N: `zxboot`
#    boots the pure-FIT `kernel1` slot (32 MiB @ 0x02200000, `#conf@133`,
#    0x99999999 wrapper, rootfs_size=0) once `kernel0` is formatted as UBI.
#  - Writes `kernel1` + 196 MiB concatenated dynamic UBI (`ubiconcat0` 32M @
#    0x00200000 reclaimed OEM kernel0 + `ubiconcat1` 164M @ 0x05c00000 merged
#    phoneapp0..awifi); `boot`, `others`, `parameter tags`, `usercfg`,
#    `middleware` and `wlan` stay read-only at their stock offsets for MAC /
#    PON calibration and MT7916 EEPROM.
#  - Adaptive XG-PON/GPON/10G-EPON optical interface on &pon_i2c (gpio0.7/0.8),
#    opsd-gpios gpio2.1 ACTIVE HIGH (stock `opsd-gpio = <gpio2 1 0>`), no txp.
#    POTS is not supported.
#  - [VERIFIED 2026-12-26] Flashed on a real SK-D849L (CMCC vid=0/TDY09):
#    196 MiB UBI attached (1568 PEB, 0 bad), overlay 154.8 MiB; 4x GE PHY
#    0xa..0xd -> lan1..lan4 registered (lan4 carrier up), eth0 10gbase-r up;
#    MT7916 DBDC 2.4G/5G APs up with the 4 KiB EEPROM from mtd7 (wlan);
#    PON init mode=7; 13 LEDs, 3 keys and dual xHCI registered.

define Device/skyworth_sk-d849l
  $(Device/zte-xgpon-onu-zxboot-ubi)
  DEVICE_VENDOR := Skyworth
  DEVICE_MODEL := SK-D849L
  DEVICE_DTS := zx279133-skyworth-sk-d849l
  DEVICE_DTS_CONFIG := conf@133
  DEVICE_PACKAGES += \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	wpad-openssl \
	zte-wlan-caldata \
	$(ZTE_WIFI_MESH_PACKAGES)
  SUPPORTED_DEVICES := skyworth,sk-d849l
endef
TARGET_DEVICES += skyworth_sk-d849l
