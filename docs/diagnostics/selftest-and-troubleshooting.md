# ZWRT 自检接口、分域故障排查与 Issue 提交指南

**简体中文** | [English](selftest-and-troubleshooting.en.md) · [返回项目首页](../../README.md) · [文档目录](../README.md)

ZWRT v4.0 在所有 `ZX279133` / `ZX279132` 固件中内置了一站式四分区 `ZFP V4.0` 硬件自检命令 `/usr/sbin/zwrt-ppu-selftest` 与 7 包解耦专项诊断 CLI。**提交任何故障 Issue 前，请务必先在设备 SSH 终端执行下述自检与采集命令。**

---

## 一、核心必跑一键自检接口：`zwrt-ppu-selftest`

`zwrt-ppu-selftest` 会自动识别当前设备硬件画像（`ZX279133 / ZX279132`、`DSA / 直连光猫 / ZX279201 伴随桥`、`0-WOE / mt76 / ath12k`、`PON`、`USB`、`BTTL SEC`），并逐域输出 `PASS / FAIL / SKIP` 判定：

```bash
# 1. 全量自检（提 Issue 必跑：覆盖 9 大加速域 + 网关流量探测 + zfp-sqm 无损热切换自检）
zwrt-ppu-selftest --all

# 2. 结构化单行 JSON 汇总（提 Issue 必贴！与 --all 组合输出完整探测报告）
zwrt-ppu-selftest --all --json

# 3. 其他专项参数：
zwrt-ppu-selftest --quick         # 纯只读毫秒级巡检（不发探测包、不触发动态热切换，适合业务高峰期采样）
zwrt-ppu-selftest --json          # 单独执行等同 --quick --json（纯只读 JSON 输出）
zwrt-ppu-selftest --live-traffic  # 单独执行 ZCAM 硬件流表命中与 BMU 页池（bppe_cnt + bppi_cnt）零泄漏审计
zwrt-ppu-selftest --toggle-test   # 单独执行 NPU-SQM (zfp-sqm) 运行期动态挂载/卸载与无损恢复测试
```

### `zwrt-ppu-selftest` 9 大测试域判定基准

| 测试域编号与名称 | 核验内容与预期通过条件 |
| :--- | :--- |
| **`1.zfp-rss-esp-tnlrss`** | 校验 `npu.ko` 微码版本、Zone E1 `zfp-rss`、Zone G `zfp-esp`、隧道内层对称散列 `zfp-tnl-rss` 与 `zfp-frag`（`ZX279132` 同步校验 Zone E1 冷启动 SPR 序言与 `0x533` 跳板装载状态） |
| **`2.zfp-wifi-woe-overlay`** | 校验 `zx279133_wifi` 状态：`zfp-wifi` 常驻；`0-WOE` 无无线机型强制要求 WOE 槽位为 0 且 `woe_present=0`；`mt76` / `ath12k` 机型校验各自 `zfp-woe-mtk` / `zfp-woe-qca` + `zfp-wmm` 覆盖区 |
| **`3.zfp-pppoe-tnl-acl`** | 校验 WAN 双栈 PPPoE/IPoE、`zfp-tnl`（`4in6` / `PPPoE+4in6`）及 `zfp-acl` 源 MAC 限速门控，核对 `zx279133-wanid` 硬件条目 |
| **`4.fnoffload-ZCAM-BMU`** | 校验 `fnoffload.ko` ZCAM 硬件流表、IPv6 前缀/邻居更新驱逐及 `zx279133-tm` BMU 页池（空闲页数 `bppe_cnt + bppi_cnt` 漂移 `<= 128`；超限时最多复读 8 秒；持续流量占用页面，或两次读数都有超过 1/8 的页面被占用而无法判定时为 `SKIP`，请在无负载时重跑，若仍为 `SKIP` 则疑似泄漏）零泄漏 |
| **`5.zfp-omci-PON-SerDes`** | 校验声明式 PON SerDes HAL、Zone E1 `PC 8944` `zfp-omci` IDM 通道零阻塞与光模块状态（纯以太路由自动标 `SKIP` 且验证 0 槽 `IDLE`） |
| **`6.zfp-l2b-x2g5-mesh`** | 校验 `RTL8372N` DSA 硬件桥卸载或 `zx279133-ge` + `zfp-l2b` / `zfp-l2b-epon` / `zfp-l2b-wifi` 二层桥接状态，以及 `ZX279201` `zfp-x2g5` / `fttr0` 通路 |
| **`7.zfp-sqm-split-ELFs`** | 校验 `zfp-sqm`（`PC 10800`）无损热切换、USCH 遥测、6 个核心独立 ELF 完整性，并强制断言 `/dev/zx279133-seddr` 已彻底下线不存在 |
| **`8.zfp-tun-Prism`** | 校验 `zfp-tun`（`PC 11800`）双栈 Fake-IP 位树与 `kmod-npu-tun` 协同状态（`ZX279133` 与 `ZX279132` 判定方式相同） |
| **`9.zfp-usb-BTTL-SEC`** | 校验设备树 xHCI 门控 `zfp-usb`（`PC 11136..11163`）与 `/dev/zx279133-sec`、`/proc/crypto` BTTL SEC 硬件加解密引擎健康状态 |

---

## 二、分模块专项 CLI 与 DebugFS 诊断速查表

| 故障类别 | 专用 CLI 测试命令 | 内核 DebugFS / 状态节点 |
| :--- | :--- | :--- |
| **PON 光口注册 / O5 状态 / 光校准** | `zte-ponctl status`、`zte-ponctl status --json`<br>`zte-ponctl ddm`（光功率/温度/偏置电流）<br>`zte-ponctl datapath`、`zte-ponctl omci-dump`<br>`zte-pon-calibrate`（独立 BOSA 校准器）<br>`zte-onu-diag snapshot`（打印现场快照，**需手动脱敏**）<br>*(`ZX279131` 机型使用 `zx279131-pon-tools` 对应命令)* | `/sys/kernel/debug/zx279133_pon/status`<br>`/sys/kernel/debug/zx279133_pon/hw_regs`<br>`/tmp/run/zte-pon-calib.state` |
| **纯二层光猫桥 / IPTV / FTTR 伴随桥** | `zte-ponctl l2br --json`<br>`zte-onu-bridge-test`<br>`zte-miniolt-ctl` / `zte-fttrd` 状态 | `/sys/kernel/debug/zx279133-l2br`<br>`/sys/bus/spi/drivers/zx279201/*` |
| **WAN/LAN 映射 / 硬件流表 / 4in6** | `/usr/libexec/zx279133-wan-ports` | `/sys/kernel/debug/zx279133-wanid`<br>`/sys/kernel/debug/zx279133-flows*`<br>`/sys/kernel/debug/zx279133-tm`<br>`/proc/net/nf_flowtable_summary`<br>`/proc/net/nf_flowtable_clients` |
| **Wi-Fi 6 (`mt76`) / Wi-Fi 7 (`ath12k` / `mt7996e`) 无线卸载** | `iw dev`、`lspci` | `/sys/kernel/debug/zx279133_wifi`<br>`/sys/kernel/debug/zx279133-woe`（MT7916）<br>`/sys/kernel/debug/zx279133-qca-woe`（QCN9224/6224）<br>`/sys/kernel/debug/zx279133_reorder` |
| **NPU Smart SQM v5 / 单机限速** | `sqm-npu-ctl status`<br>`npu-qos status`<br>`zte-client-limits list` | `/dev/zx279133-ctl` QoS 遥测输出、`zx279133-tm` 计数 |
| **TUN 透明代理（Prism / Mihomo / Sing-box）** | `zwrt-ppu-selftest --quick` | `/sys/module/tun`（`kmod-npu-tun`）、`/sys/kernel/debug/zx279133-tun` |
| **USB 卸载 & BTTL SEC 硬件加解密** | `zx-sec-ctl` | `/sys/kernel/debug/zx279133_usb`<br>`grep zx279133 /proc/crypto` |
| **双分区槽位查询与切换（SR1010 / SR7420）** | `zte-fwslot status` / `zte-fwslot info -j` | `/proc/mtd` |

---

## 三、LuCI / rpcd 运行态故障：`RPCError ... luci/getFeatures ... -32000: Object not found`

页面出现 `RPC call to luci/getFeatures failed with error -32000: Object not found`，通常不是 LuCI 前端或主题损坏，而是后端 `rpcd` 没有向 `ubus` 注册 `luci` 对象，或 `rpcd` 已退出并陷入 procd crash loop。按以下顺序检查：

```bash
ps w | grep '[r]pcd'                 # 应只有一条由 procd 托管的 /sbin/rpcd 实例
ubus list | grep '^luci'             # 应包含 luci、luci-rpc 及已安装插件对象
logread | grep -E 'procd.*rpcd|rpcd' | tail -n 50
ubus call luci getFeatures           # 正常返回 features JSON
```

若 `ps` 中出现多个 `/sbin/rpcd`，先清理手动启动的实例，再由 procd 重启托管实例：

```bash
/etc/init.d/rpcd stop
killall rpcd 2>/dev/null             # 清理残留的手动实例
/etc/init.d/rpcd start
sleep 1
ps w | grep '[r]pcd'
ubus call luci getFeatures
```

说明：

- `rpcd` 只支持 `-s <socket>` 和 `-t <timeout>` 参数；不要用 `/sbin/rpcd -f -l 7` 等方式“调试启动”，它不会进入前台调试模式，而且会在 procd 托管实例之外再启动一个 `rpcd`。
- 多个 `rpcd` 同时注册同名 ubus 对象时，日志会出现 `Unable to register ubus object luci: Invalid argument`（`ubusd` 拒绝重复 object path，返回 `UBUS_STATUS_INVALID_ARGUMENT`）。这是多实例的后果，不要误判为 `/usr/share/rpcd/ucode/luci` 或 `rpcd-mod-luci` 文件损坏。
- 如果恢复单实例后仍反复出现 `Instance rpcd::instance1 ... in a crash loop`，请保留 `logread -e rpcd` 完整日志并提交 Issue。

---

## 四、提交 Issue 必附一键采集命令与隐私脱敏红线

提交 Issue 时请清晰写明 **机型名称、固件 Revision、网络拓扑（如 XG-PON 路由拨号或纯桥接、是否开启 SQM / Prism / Wi-Fi）与稳定复现步骤**，并在故障复现现场执行以下一键采集命令：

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
> **隐私脱敏提醒**：公开发帖前请务必检查并打码您的 **光猫 SN、LOID / Password、PPPoE 宽带账号密码、公网 IPv4/IPv6 地址及设备真实 MAC 后三段**。`zte-onu-diag snapshot` 仅打印现场文本快照（**不自动脱敏**），请先自行脱敏后再粘贴；**严禁在公开 Issue 中上传未脱敏的 `parameter tags` 或整机编程器固件备份**。
