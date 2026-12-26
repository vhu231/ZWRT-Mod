# ZWRT Hardware Self-Test, Diagnostics & Issue Reporting Guide

[简体中文](selftest-and-troubleshooting.md) | **English** · [Back to Project Root](../../README.en.md) · [Documentation](../README.en.md)

Every `ZX279133` / `ZX279132` ZWRT v4.0 image ships with the onboard four-zone `ZFP V4.0` hardware verifier `/usr/sbin/zwrt-ppu-selftest` alongside decoupled domain CLI utilities. **Before opening any bug report, run the self-test and diagnostic commands below over SSH and attach their text output.**

---

## 1. Primary One-Command Verifier: `zwrt-ppu-selftest`

`zwrt-ppu-selftest` automatically fingerprints the active board (`ZX279133 / ZX279132`, `DSA / direct ONU / ZX279201 companion`, `0-WOE / mt76 / ath12k`, `PON`, `USB`, `BTTL SEC`) and evaluates 9 hardware acceleration domains (`PASS / FAIL / SKIP`):

```bash
# 1. Full hardware verification suite (recommended first step for bug reports)
zwrt-ppu-selftest --all

# 2. Single-line machine-readable JSON summary (required in GitHub Issue form!)
zwrt-ppu-selftest --all --json

# 3. Specialized modes:
zwrt-ppu-selftest --quick         # Non-intrusive read-only check (no probe packets, no SQM toggle)
zwrt-ppu-selftest --json          # Read-only quick check formatted as JSON
zwrt-ppu-selftest --live-traffic  # Active ZCAM flow-hit & BMU page-pool (bppe_cnt + bppi_cnt) zero-leak audit
zwrt-ppu-selftest --toggle-test   # Lossless runtime NPU-SQM (zfp-sqm) hook arm/disarm verification
```

### Understanding the 9 `zwrt-ppu-selftest` Domains

| Domain | Verification Scope & Expected Outcome |
| :--- | :--- |
| **`1.zfp-rss-esp-tnlrss`** | Verifies `npu.ko` microcode revision, Zone E1 `zfp-rss`, Zone G `zfp-esp`, inner-tunnel symmetric `zfp-tnl-rss`, and `zfp-frag` (plus `ZX279132` Zone E1 SPR zeroing prologue & `0x533` SE trampolines) |
| **`2.zfp-wifi-woe-overlay`** | Verifies `zx279133_wifi`: `zfp-wifi` resident; `0-WOE` non-Wi-Fi boards must assert zero WOE slots (`woe_present=0`); `mt76` / `ath12k` boards verify `zfp-woe-mtk` / `zfp-woe-qca` + `zfp-wmm` |
| **`3.zfp-pppoe-tnl-acl`** | Verifies dual-stack WAN PPPoE/IPoE, `zfp-tnl` (`4in6` / `PPPoE+4in6`), `zfp-acl` source-MAC policer gate, and `zx279133-wanid` hardware records |
| **`4.fnoffload-ZCAM-BMU`** | Verifies `fnoffload.ko` ZCAM hardware flowtable, IPv6 prefix/neighbor eviction, and `zx279133-tm` BMU page-pool balance (free pages, `bppe_cnt + bppi_cnt`, drift `<= 128`; read again for up to 8 s when out of the limit; `SKIP` when traffic keeps pages in flight or more than 1/8 of the pool is in use at both reads, then run it again without load: a `SKIP` that stays without load points to a leak) |
| **`5.zfp-omci-PON-SerDes`** | Verifies declarative PON SerDes HAL, Zone E1 `PC 8944` `zfp-omci` IDM queue health, and optical state (`SKIP` + 0-slot `IDLE` on pure Ethernet routers) |
| **`6.zfp-l2b-x2g5-mesh`** | Verifies `RTL8372N` DSA bridge offload or `zx279133-ge` + `zfp-l2b` / `zfp-l2b-epon` / `zfp-l2b-wifi` L2 bridge state, plus `ZX279201` `zfp-x2g5` / `fttr0` datapath |
| **`7.zfp-sqm-split-ELFs`** | Verifies `zfp-sqm` (`PC 10800`) lossless hot-toggle, USCH telemetry, 6 split core ELFs, and asserts `/dev/zx279133-seddr` is absent post-decommission |
| **`8.zfp-tun-Prism`** | Verifies `zfp-tun` (`PC 11800`) dual-stack Fake-IP bit-trie and `kmod-npu-tun` state (checked the same way on `ZX279133` and `ZX279132`) |
| **`9.zfp-usb-BTTL-SEC`** | Verifies DT `xHCI`-gated `zfp-usb` (`PC 11136..11163`) and `/dev/zx279133-sec` + `/proc/crypto` BTTL SEC hardware crypto engine health |

---

## 2. Per-Subsystem Diagnostic CLI & DebugFS Quick Reference

| Subsystem | Dedicated CLI Commands | Kernel DebugFS / Proc Nodes |
| :--- | :--- | :--- |
| **PON Registration / O5 / BOSA Calibration** | `zte-ponctl status`, `zte-ponctl status --json`<br>`zte-ponctl ddm` (RX/TX power, temp, bias)<br>`zte-ponctl datapath`, `zte-ponctl omci-dump`<br>`zte-pon-calibrate`<br>`zte-onu-diag snapshot` (**redact manually before posting!**)<br>*(`ZX279131` uses `zx279131-pon-tools`)* | `/sys/kernel/debug/zx279133_pon/status`<br>`/sys/kernel/debug/zx279133_pon/hw_regs`<br>`/tmp/run/zte-pon-calib.state` |
| **L2 Optical Bridge / IPTV / FTTR Companion** | `zte-ponctl l2br --json`<br>`zte-onu-bridge-test`<br>`zte-miniolt-ctl` / `zte-fttrd` | `/sys/kernel/debug/zx279133-l2br`<br>`/sys/bus/spi/drivers/zx279201/*` |
| **WAN/LAN Roles / Flowtable / 4in6** | `/usr/libexec/zx279133-wan-ports` | `/sys/kernel/debug/zx279133-wanid`<br>`/sys/kernel/debug/zx279133-flows*`<br>`/sys/kernel/debug/zx279133-tm`<br>`/proc/net/nf_flowtable_summary`<br>`/proc/net/nf_flowtable_clients` |
| **Wi-Fi 6 (`mt76`) / Wi-Fi 7 (`ath12k` / `mt7996e`) WOE** | `iw dev`, `lspci` | `/sys/kernel/debug/zx279133_wifi`<br>`/sys/kernel/debug/zx279133-woe` (MT7916)<br>`/sys/kernel/debug/zx279133-qca-woe` (QCN9224/6224)<br>`/sys/kernel/debug/zx279133_reorder` |
| **NPU Smart SQM v5 / Client Rate Limits** | `sqm-npu-ctl status`<br>`npu-qos status`<br>`zte-client-limits list` | `/dev/zx279133-ctl` QoS ioctl telemetry, `zx279133-tm` |
| **Direct-TUN Proxy (Prism / Mihomo / Sing-box)** | `zwrt-ppu-selftest --quick` | `/sys/module/tun` (`kmod-npu-tun`), `/sys/kernel/debug/zx279133-tun` |
| **USB Offload & BTTL SEC Crypto** | `zx-sec-ctl` | `/sys/kernel/debug/zx279133_usb`<br>`grep zx279133 /proc/crypto` |
| **Dual-Slot Status & Switching (SR1010 / SR7420)** | `zte-fwslot status` / `zte-fwslot info -j` | `/proc/mtd` |

---

## 3. LuCI / rpcd Runtime Failure: `RPCError ... luci/getFeatures ... -32000: Object not found`

An `RPC call to luci/getFeatures failed with error -32000: Object not found` error on the LuCI page usually means the backend `rpcd` did not register the `luci` object with `ubus`, or `rpcd` exited and fell into a procd crash loop; it is not caused by a broken LuCI frontend or theme. Check in this order:

```bash
ps w | grep '[r]pcd'                 # expect one procd-managed /sbin/rpcd instance
ubus list | grep '^luci'             # expect luci, luci-rpc and installed plugin objects
logread | grep -E 'procd.*rpcd|rpcd' | tail -n 50
ubus call luci getFeatures           # should return the features JSON
```

If multiple `/sbin/rpcd` processes are present, remove manually started instances and restart the procd-managed service:

```bash
/etc/init.d/rpcd stop
killall rpcd 2>/dev/null             # clean up leftover manual instances
/etc/init.d/rpcd start
sleep 1
ps w | grep '[r]pcd'
ubus call luci getFeatures
```

Notes:

- `rpcd` only accepts `-s <socket>` and `-t <timeout>`. Do not start it with `/sbin/rpcd -f -l 7` for debugging: that does not enable a foreground debug mode and starts an extra `rpcd` beside the procd-managed instance.
- When multiple `rpcd` processes register the same ubus object name, the log shows `Unable to register ubus object luci: Invalid argument` (`ubusd` rejects duplicate object paths with `UBUS_STATUS_INVALID_ARGUMENT`). This is a consequence of duplicate instances, not corruption of `/usr/share/rpcd/ucode/luci` or `rpcd-mod-luci`.
- If `Instance rpcd::instance1 ... in a crash loop` persists after returning to a single instance, keep the full `logread -e rpcd` output and open an Issue.

---

## 4. One-Command Issue Collector & Privacy Redaction Rules

When filing an Issue, state your **device model, firmware revision, network topology (e.g., XG-PON PPPoE routing vs. L2 bridge, whether SQM / Prism / Wi-Fi are enabled), and exact reproduction steps**, and attach the output of:

```bash
echo "=== 1. Release & Board ==="
cat /etc/os-release
. /etc/openwrt_release 2>/dev/null && echo "rev=$DISTRIB_REVISION target=$DISTRIB_TARGET"
echo "model=$(cat /tmp/sysinfo/model 2>/dev/null) board=$(cat /tmp/sysinfo/board_name 2>/dev/null)"
uname -a

echo "=== 2. ZFP 4-Zone Self-Test ==="
if command -v zwrt-ppu-selftest >/dev/null 2>&1; then
  zwrt-ppu-selftest --all
  zwrt-ppu-selftest --all --json
fi

echo "=== 3. Kernel Alerts ==="
dmesg | grep -Ei 'zx27913|npu|ppu|pon|woe|fnoffload|fttr|warn|bug|oops|panic' | tail -n 80
```

> [!CAUTION]
> **Mandatory Privacy Redaction**: Before posting publicly, mask your **ONU Serial Number (SN), LOID / Password, PPPoE credentials, public IPv4/IPv6 addresses, and the last 3 octets of device MAC addresses**. `zte-onu-diag snapshot` prints raw on-device text (**no automatic redaction**). **Never upload unredacted `parameter tags` partitions or raw full-flash programmer dumps to public GitHub Issues.**
