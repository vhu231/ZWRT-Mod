# Shanghai Telecom A+B Dual-Plane IPTV with `luci-app-zte-iptv`

This guide shows how to configure Shanghai Telecom A/B dual-plane set-top boxes (STB) using only the `luci-app-zte-iptv` LuCI page, without hand-editing `/etc/config/dhcp`, `/etc/config/network` or `/etc/config/firewall`, and without the old custom `iptv-hybrid-setup` scripts.

> Applies to ZWRT-driven ONUs/routers where one Ethernet cable to a single LAN port carries both the untagged VLAN 1 main LAN (A plane) and the 802.1Q tagged VLAN 85 IPTV network (B plane).

## 1. Topology and data flow

| Plane | Transport | Addressing / auth | Wire format on LAN port |
| :--- | :--- | :--- | :--- |
| **A plane (main LAN)** | VLAN 1 in `br-lan` | Main LAN DHCP (`192.168.1.x`), DHCP Option 125 served by the main dnsmasq | **untagged** |
| **B plane (IPTV)** | PON subinterfaces `pon.85` (unicast) and `pon.51` (multicast) → VLAN 85 domain of `br-lan` | ISP B-plane DHCP (e.g. `30.150.x.x`) | **VLAN 85 tagged** |

- The selected physical LAN port (Shanghai preset: `lan2`) **stays in `br-lan`**; it is not pulled into `br-iptv`.
- Both `pon.85` and `pon.51` join `br-lan` as untagged VLAN 85 ports, so multicast VLAN 51 is delivered on the LAN side as **VLAN 85 tagged**, just like unicast.
- An nftables bridge table `zte_iptv_hybrid_iso` drops forwarding between `pon.51` and `pon.85`.
- At runtime, `br-lan` enables `vlan_filtering=1` and disables `multicast_snooping` / `multicast_querier`. These are **runtime-only** and are **never persisted into UCI network**.

## 2. Shanghai Telecom preset values

The page **IPTV 专网 → 专网桥连 → 基础拓扑与 VLAN** provides a **“一键填入上海电信 A+B 预设”** button. Equivalent values:

| Option | UCI key (`zte_iptv.main`) | Preset |
| :--- | :--- | :--- |
| Topology mode | `mode` | `ipoe_bridge_hybrid` (A+B hybrid port bridge) |
| Upstream parent interface | `wan_dev` | `pon` |
| IPTV service VLAN ID | `vlan_id` | `85` |
| Multicast VLAN ID | `mcast_vlan` | `51` |
| Bound physical LAN port(s) | `lan_ports` | `lan2` |
| Auth type | `auth_type` | `none` |
| Bridge IGMP snooping | `bridge_igmp_snooping` | `0` (forced off in hybrid mode) |
| A-plane DHCP Option 125 | `hybrid_opt125` | `125,00:00:00:00:0c:02:06:48:47:57:2d:43:54:0b:02:00:55` |

`hybrid_opt125` accepts either the full `125,<hex>` value or only the hex payload (colons, spaces and dashes are accepted); it is normalized to `125,aa:bb:...`. Leave it empty to skip Option 125 injection.

## 3. Configuration steps (LuCI)

1. Open **Network → IPTV 专网** (`admin/network/zte-iptv`).
2. On the bridge page, set **Topology mode** to **A+B 混合口桥接**.
3. Click **一键填入上海电信 A+B 预设**, or fill in manually:
   - Upstream parent: `pon` (empty = auto-detect)
   - IPTV service VLAN ID: `85`
   - Multicast VLAN ID: `51`
   - Bound physical LAN port: `lan2` (the port wired to the STB)
   - Auth page: **IPoE no authentication (DHCP only)** (`none`)
4. Make sure **A 面认证 DHCP Option 125** holds the preset value above.
5. Click **应用专网桥连** to save and apply.

Do not hand-edit `/etc/config/dhcp`, `/etc/config/network` or `/etc/config/firewall`, and remove old custom files if present: `/usr/sbin/iptv-hybrid-setup`, `/etc/hotplug.d/iface/99-iptv-hybrid`, `/etc/iptv-hybrid-iso.nft` and the `firewall.iptv_hybrid_iso` include.

## 4. What the plugin does automatically

On apply (`zte-iptv-ctl apply`) and on boot/reload (`zte-iptv-ctl boot` / hotplug), it:

- Leaves all physical ports of `br-lan` untouched (no port is pulled).
- Creates runtime 802.1Q subinterfaces `pon.<vlan_id>` and `pon.<mcast_vlan>` on the parent, enslaves them to `br-lan`, and does not persist them into UCI `network`.
- Enables runtime `vlan_filtering=1` on `br-lan`:
  - every physical port keeps VLAN 1 PVID untagged (A plane + LAN1 management);
  - only `lan_ports` get an extra tagged `vlan_id`;
  - `pon.<vlan_id>` and `pon.<mcast_vlan>` join as `vlan_id` PVID untagged and drop VLAN 1.
- Disables `multicast_snooping` and `multicast_querier` on `br-lan`.
- Marks the multicast subinterface `pon.<mcast_vlan>` as non-learning (`bridge link set learning off flood off`, `unicast_flood=0`). The ZTE NPU L2 bridge offload only accepts a VLAN with two PON ports when the secondary (multicast) port is non-learning (`slot mode=pon ... pon=pon.85 mcast=pon.51`); otherwise it rejects the slot with `reason=multi_pon_ports` and falls back to the CPU bridge, which breaks VLAN 85 VOD/catch-up and long-running multicast.
- Only while `zte_msd.main.enabled=1`, adds the bridge CPU port to `<vlan_id> tagged self` and creates `br-lan.<vlan_id>` (default `10.254.254.2/30`) for PC live playback; without MSD no CPU copy is created. Removed automatically when MSD/IPTV is disabled or mode changes.
- Loads nftables bridge table `zte_iptv_hybrid_iso` (drops only `pon.<mcast_vlan>` ↔ `pon.<vlan_id>`).
- Writes `hybrid_opt125` into the main LAN `dhcp.lan.dhcp_option_force`:
  - keeps other existing `dhcp_option_force` entries and avoids duplicates;
  - snapshots the original list into `zte_iptv.main._hybrid_prev_force` before the first change;
  - reloads dnsmasq so `dhcp-option-force=lan,125,...` takes effect.
- On disable or mode switch:
  - removes the nft table, `pon.*` subinterfaces and all bridge VLAN entries;
  - reloads network so `br-lan` returns to a normal bridge and restores the previous `multicast_snooping` value;
  - restores `dhcp.lan.dhcp_option_force` from the snapshot and reloads dnsmasq;
  - keeps `lan_ports` and `hybrid_opt125` for the next enable.

> **Important**: `vlan_filtering=1` / `bridge-vlan` are never written to `/etc/config/network`; `network.@device[0].vlan_filtering` stays `0`. Persisting them by hand can lock out the management port.

### Boot and hotplug self-healing

- `/etc/hotplug.d/iface/96-zte-iptv`: on `lan` `ifup/ifupdate`, runs `zte-iptv-ctl hybrid-sync`.
- `/etc/hotplug.d/net/96-zte-iptv`: on `pon.<vid>` `add/move`, re-syncs (ZWRT's `40-zte-mcast` turns `multicast_snooping` back on when a PON VLAN joins the bridge; this turns it off again).
- `/etc/init.d/zte-iptv`: `boot` / `start_service` runs `zte-iptv-ctl boot` and schedules one more `hybrid-sync` 5 seconds later to cover `zte-mcast` (also `START=96`).

## 5. Verification

### 5.1 Configuration

~~~sh
# bridge VLANs: lan2 has VLAN 1 untagged + VLAN 85 tagged; pon.85/pon.51 are 85 PVID untagged
bridge vlan show

# all physical ports and PON subifs are bridge members of br-lan
bridge link show

cat /sys/class/net/br-lan/bridge/vlan_filtering     # 1
cat /sys/class/net/br-lan/bridge/multicast_snooping # 0
cat /sys/class/net/br-lan/bridge/multicast_querier  # 0

nft list table bridge zte_iptv_hybrid_iso

# NPU L2 bridge offload: should show the VLAN 85 PON slot (not reject multi_pon_ports)
cat /sys/kernel/debug/zx279133-l2br
# slot[0] mode=pon l3=0 br=br-lan pon=pon.85 mcast=pon.51 ports=lan2:t(85) vf=1 br_vid=85 uni=85 wire=85 mc_vid=51

# Option 125 written by the plugin into main LAN DHCP
uci show dhcp.lan | grep dhcp_option_force
grep -n '125,' /var/etc/dnsmasq.conf.* | head

# vlan_filtering must NOT be persisted
uci show network.@device[0] | grep -E 'vlan_filtering|ports'
# vlan_filtering='0'; ports still 'lan1' 'lan2' 'lan3' 'lan4'

/usr/sbin/zte-iptv-ctl status
ubus call luci.zte-iptv status
~~~

`status` should report `active: true`, `mode: "ipoe_bridge_hybrid"`, and under `hybrid`: `vlan_filtering: 1`, `links_present` containing `pon.85`/`pon.51`, `nft_isolated: true`, `opt125_active: true`, `br_lan_snooping: 0`, `br_lan_querier: 0`.

### 5.2 Service

- **A plane**: the STB MAC gets a `192.168.1.x` lease in `/tmp/dhcp.leases` (e.g. `192.168.1.210`); the generated dnsmasq config contains `dhcp-option-force=lan,125,00:00:...`.
- **B plane**: the STB gets a `30.150.x.x` address on VLAN 85; a capture on `lan2` shows VLAN 85 tagged frames for both:
  - multicast `233.18.x.x` UDP (from `pon.51`, tagged VLAN 85 on egress);
  - unicast to `30.150.x.x` (from `pon.85`).
- `bridge fdb show` shows the same STB MAC on `lan2` in both `vlan 1` and `vlan 85`.
- Management: `lan1` remains untagged VLAN 1 in `br-lan`; SSH/LuCI and the main LAN DHCP are unaffected.

## 6. Troubleshooting

| Symptom | Cause and fix |
| :--- | :--- |
| **A-plane DHCP authentication fails**, no `192.168.1.x` | ① The mode is the old `ipoe_bridge` (pulls the LAN port into `br-iptv`, breaking A plane); ② `dhcp.lan.dhcp_option_force` lacks Option 125 or dnsmasq was not reloaded; ③ `lan2` is no longer in `br-lan`. Check `bridge link show`, `uci show zte_iptv` and `uci show dhcp.lan`. |
| **No B-plane address / VLAN 85 traffic** | Check that `bridge vlan show` has `lan2 ... 85` and `pon.85 / pon.51 ... 85`; check `/sys/class/net/br-lan/bridge/vlan_filtering` is 1; run `zte-iptv-ctl apply` or `zte-iptv-ctl hybrid-sync` to rebuild runtime state. |
| **Multicast stutters/duplicates** | Confirm `multicast_snooping=0` and `multicast_querier=0`. ZWRT's `40-zte-mcast` re-enables snooping when a PON VLAN joins; the plugin's net hotplug and init delayed sync turn it back off. Check `logread`. |
| **VOD/catch-up fails, or live stops after a while** | Check `cat /sys/kernel/debug/zx279133-l2br`: if it shows `reject ... dev=br-lan ... br_vid=85 ... reason=multi_pon_ports`, the multicast subinterface was not marked non-learning and VLAN 85 fell back to the CPU bridge (this was diagnosed and fixed on ZTE F7005TV3). Confirm `bridge link show dev pon.51` is `learning off flood off` and re-run `zte-iptv-ctl apply` (or `hybrid-sync`); the healthy state shows `slot mode=pon ... pon=pon.85 mcast=pon.51 ... br_vid=85` and VOD, catch-up and continuous live playback were confirmed working after the fix. |
| **PC `/rtp/...` gets no stream / MSD has empty mcast_iface or br-lan.85 missing** | Confirm MSD is enabled in A+B hybrid mode: with `zte_msd.main.enabled=1` the plugin must create `br-lan.<vlan_id>` and run `bridge vlan add dev br-lan vid <vlan_id> tagged self` (`self` is required, otherwise the kernel returns `RTNETLINK answers: Not supported`). Run `zte-iptv-ctl apply-msd` (or `hybrid-sync`) to repair; `/var/run/zte-iptv-msd/status.json` should show `mcast_iface: "br-lan.85"`. |
| **Management port (LAN1) unreachable** | Make sure `vlan_filtering=1` / `bridge-vlan` was not persisted into UCI network. The plugin only configures VLANs at runtime; `br-lan` self and `lan1` keep VLAN 1 PVID untagged. |
| **Leftovers after disable/mode switch** | `zte-iptv-ctl disable` (or the UI stop button) removes the nft table, `pon.*` subifs and bridge VLANs, and restores the `dhcp.lan.dhcp_option_force` snapshot; `nft list tables` should no longer show `zte_iptv_hybrid_iso`. |
| **Do not mix with old ipoe_bridge** | `ipoe_bridge` moves the LAN port into `br-iptv` and is for pure B-plane passthrough only; A+B dual plane requires `ipoe_bridge_hybrid` so the port stays in `br-lan`. |
| **Remove old custom scripts** | Old `iptv-hybrid-setup` / `99-iptv-hybrid` / `iptv-hybrid-iso.nft` fight the plugin over the same port/VLANs. Back them up, remove the `firewall.iptv_hybrid_iso` include and the old nft table before migrating. |

## 7. Hardware test record

Verified on **ZTE F7005TV3 (HW V3.1, ZWRT r0-d8a3519, Shanghai Telecom EPON + Shanghai Telecom A+B dual-plane STB)** after removing the old custom scripts and applying the configuration only through `luci-app-zte-iptv` (`mode=ipoe_bridge_hybrid`):

- the `ipoe_bridge_hybrid` preset (`pon` / VLAN 85 / multicast VLAN 51 / `lan2` / `auth_type=none` / Option 125 preset) applies on the first try, with all physical ports kept in `br-lan`;
- the A-plane STB gets a `192.168.1.x` lease; both `dhcp.lan.dhcp_option_force` and the generated dnsmasq config contain `125,...` (Option 125 active);
- `lan2` captures show VLAN 85 tagged multicast (`233.18.x.x`) and unicast (`30.150.x.x`) traffic; `pon.51` counters keep increasing;
- **NPU L2 bridge offload**: `/sys/kernel/debug/zx279133-l2br` shows `slot mode=pon l3=0 br=br-lan pon=pon.85 mcast=pon.51 ports=lan2:t(85) vf=1 br_vid=85 ...` (`active_count=2 / pon_active_count=1`); before the fix this slot was `reject ... br_vid=85 ... reason=multi_pon_ports`;
- IGMP: after an OLT query, the STB IGMPv2 report is visible on `lan2` (VLAN 85 tagged), `pon.85` and `pon.51`;
- **User-confirmed on hardware (2026-12-26): after the NPU L2 offload fix, VOD, catch-up and continuous live TV work normally**;
- **PC live playback (live-only MSD)**: with MSD enabled, `br-lan.85` (`10.254.254.2/30`) and the `br-lan` VLAN 85 self-tagged entry appear automatically; MSD status reports `mcast_iface/igmp_iface=br-lan.85`, `active_channels=1`. `curl` on `/rtp/<group>:<port>` streams MPEG-TS continuously (about 6.7–7.2 MB in 6 s; all 38530 188-byte packets start with 0x47); PotPlayer plays the same URL and the MSD client byte counter keeps increasing;
- disable removes `pon.*`, the nft table, VLAN 85 and restores Option 125; re-apply restores everything;
- `ubus call network reload` keeps state; a simulated `pon.51` hotplug and init boot order both bring `multicast_snooping` back to 0.

> Different OLTs/regions may use different service VLAN, multicast VLAN and Option 125 values. Do not post LOID, PPPoE credentials, SN, MAC or device backups in public issues/PRs.

## 8. Watching Live TV on a PC: Live-Only Unicast Conversion (MSD)

With the A+B hybrid port enabled, `zte-iptv-msd` can join live multicast groups and convert MPEG-TS to HTTP for PC playback without the set-top box (live only; FCC fast channel change and RTSP catch-up are disabled in this preset).

### 8.1 Page preset (live-only)

Open **IPTV 专网 → 单播转换**, click **一键填入仅直播预设**, or set:

| Option | UCI key (`zte_msd.main`) | Value |
| :--- | :--- | :--- |
| Enable unicast hub | `enabled` | `1` |
| HTTP port | `port` | `4022` |
| Bind scope | `bind_scope` | `all` |
| Multicast input interface | `mcast_iface` | `auto` (resolves to `br-lan.<vlan_id>`, i.e. `br-lan.85`, in hybrid mode) |
| IGMP upstream interface | `igmp_iface` | `auto` (follows multicast interface) |
| IGMP version | `igmp_version` | `2` |
| Unicast interface | `ucast_iface` | `auto` |
| Buffer profile | `profile` | `4k_stable` |
| FCC fast channel change | `enable_fcc` | `0` (off) |
| RTSP catch-up proxy | `enable_rtsp` | `0` (off) |

On save the page commits `zte_msd` and runs `zte-iptv-ctl apply-msd`: in A+B hybrid mode the plugin runs `bridge vlan add dev br-lan vid <vlan_id> tagged self`, creates `br-lan.<vlan_id>` (`10.254.254.2/30`) and restarts MSD. No manual VLAN interface creation is needed.

### 8.2 Playback URL and M3U

- Single channel URL: `http://<main-LAN-IP>:<port>/rtp/<multicast-IP>:<port>`, e.g. `http://192.168.1.1:4022/rtp/233.18.204.79:5140`.
- Discover multicast `IP:port` with `tcpdump -i lan2 -nn vlan 85` or from the channel list; no channel address is hard-coded in the plugin.
- M3U playlist: use the **M3U 转换** section on the **IPTV 专网 → 单播转换** page to convert channel lists into `/rtp/...` URLs, then open the exported list in PotPlayer / VLC.
- FCC and RTSP are off in the live-only preset: VOD/catch-up remain on the STB or ISP app and are not proxied by MSD in this round.

### 8.3 Verification and cleanup

~~~sh
ip -4 -o addr show dev br-lan.85        # inet 10.254.254.2/30
bridge vlan show dev br-lan             # br-lan has 1 PVID untagged and 85 tagged(self)
cat /var/run/zte-iptv-msd/status.json   # mcast_iface/igmp_iface = br-lan.85, active_channels >= 1
curl -o /tmp/live.ts --max-time 6 http://192.168.1.1:4022/rtp/<multicast-IP>:<port>
~~~

- `curl` should return 188-byte aligned MPEG-TS (every packet starts with `0x47`); PotPlayer plays the same URL and the MSD status `bytes` value keeps growing.
- Stopping MSD (UI stop button or `zte-iptv-ctl stop-msd`) removes `br-lan.85` and the `br-lan` VLAN 85 self entry while keeping the A+B bridge, `pon.85/pon.51`, VLAN 1 and STB configuration; enabling again or `apply-msd` restores them.
- After `ubus call network reload` / lan hotplug, `zte-iptv-ctl hybrid-sync` recreates `br-lan.85` and restarts MSD; cleanup and recovery were verified without regressing the STB A+B bridge.

