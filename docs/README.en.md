# ZWRT Documentation

[简体中文](README.md) | **English** · [Back to Project Root](../README.en.md)

Documentation is organized into five subdirectories covering flashing instructions, build guides, diagnostics, hardware offload internals, and board porting standards:

| Directory | Entry Points | Contents |
| :--- | :--- | :--- |
| **`flashing/`** | [Flashing Safety & 32-Board Index](flashing/README.en.md) ([中文](flashing/README.md))<br>Per-board `ttl-flash-*.md` & [`sr7420.md`](flashing/sr7420.md) | 3.3V UART-TTL wiring precautions, comparison of the 5 partition/boot schemes, and per-board installation & recovery steps |
| **`build-and-packages/`** | [Build Guide](build-and-packages/build-guide.en.md) ([中文](build-and-packages/build-guide.md))<br>[Packages Matrix](build-and-packages/packages-matrix.en.md) ([中文](build-and-packages/packages-matrix.md)) | Host prerequisites, minimal 3-line `.config` builds, `SR7420` external boot blobs, default drivers, and optional LuCI apps |
| **`diagnostics/`** | [Self-Test & Troubleshooting](diagnostics/selftest-and-troubleshooting.en.md) ([中文](diagnostics/selftest-and-troubleshooting.md)) | Interpreting `zwrt-ppu-selftest` 9-domain results, PON/bridge/Wi-Fi/SQM diagnostic CLI tools, and Issue privacy redaction rules |
| **`architecture/`** | [Hardware Offload & `ZFP V4.0` Spec](architecture/zfp-v4-acceleration.en.md) ([中文](architecture/zfp-v4-acceleration.md)) | `nf_flow_table → fnoffload → npu` 3-layer datapath, PPU microcode 4-zone address table, and PON/FTTR/Wi-Fi/SQM/TUN/crypto details |
| **`development/`** | [Board Porting & PR Standards](development/new-device-and-pr-guide.en.md) ([中文](development/new-device-and-pr-guide.md)) | 10 OEM facts required before porting, `.dts + .mk` drop-in templates, `0-offset` patch folding, and microcode rules |
| **Shanghai IPTV** | [Shanghai Telecom A+B Dual-Plane IPTV](iptv-shanghai.en.md) ([中文](iptv-shanghai.md)) | A+B hybrid port bridge (VLAN 1 untagged + VLAN 85 tagged), plugin presets, automatic Option 125 injection, verification and troubleshooting |

## Common Starting Points

- **Checking device support & flashability**: See [Supported Devices](../README.en.md#supported-devices) in the main README
- **Flashing over UART-TTL for the first time**: Read the five safety rules at the top of [`flashing/README.en.md`](flashing/README.en.md) first
- **Opening a bug report on GitHub**: Attach `zwrt-ppu-selftest --all --json` per [`diagnostics/selftest-and-troubleshooting.en.md`](diagnostics/selftest-and-troubleshooting.en.md)
- **Porting a new ONU/router or submitting a PR**: Read [`development/new-device-and-pr-guide.en.md`](development/new-device-and-pr-guide.en.md)
- **Configuring a Shanghai Telecom A/B dual-plane set-top box**: see [Shanghai Telecom A+B Dual-Plane IPTV](iptv-shanghai.en.md)
