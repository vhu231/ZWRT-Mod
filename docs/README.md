# ZWRT 文档目录

**简体中文** | [English](README.en.md) · [返回项目首页](../README.md)

本目录按用途分为五个子目录，收录刷机教程、编译说明、排障手册、硬件加速架构与新机型开发规范：

| 目录 | 文档入口 | 主要内容 |
| :--- | :--- | :--- |
| **`flashing/`** | [刷机安全须知与 32 款机型刷机总表](flashing/README.md) ([English](flashing/README.en.md))<br>各单机型 `ttl-flash-*.md` 与 [`sr7420.md`](flashing/sr7420.md) | 3.3V TTL 串口接线注意事项、5 种分区引导方式对比，以及各机型的具体刷入与救砖步骤 |
| **`build-and-packages/`** | [编译指南](build-and-packages/build-guide.md) ([English](build-and-packages/build-guide.en.md))<br>[内置软件包与插件说明](build-and-packages/packages-matrix.md) ([English](build-and-packages/packages-matrix.en.md)) | Linux 编译环境准备、3 行最小配置编译方法、`SR7420` 外部打包参数、默认驱动与可选 LuCI 插件列表 |
| **`diagnostics/`** | [硬件自检、常见排障与提单指南](diagnostics/selftest-and-troubleshooting.md) ([English](diagnostics/selftest-and-troubleshooting.en.md)) | `zwrt-ppu-selftest` 9 项自检输出说明、光口/桥接/无线/流控命令行检查方法，以及提交 Issue 前的隐私脱敏须知 |
| **`architecture/`** | [硬件加速架构与 `ZFP V4.0` 微码表](architecture/zfp-v4-acceleration.md) ([English](architecture/zfp-v4-acceleration.en.md)) | `nf_flow_table → fnoffload → npu` 三层转发原理、PPU 微码四分区地址表、PON/FTTR/Wi-Fi/SQM/TUN/硬件加密技术细节 |
| **`development/`** | [新机型适配与 PR 提交规范](development/new-device-and-pr-guide.md) ([English](development/new-device-and-pr-guide.en.md)) | 适配新光猫前需采集的 10 项原厂硬件参数、`.dts + .mk` 编写模板、内核补丁 `0-offset` 要求与微码修改规范 |
| **上海电信 IPTV** | [上海电信 A+B 双平面 IPTV 配置](iptv-shanghai.md) ([English](iptv-shanghai.en.md)) | A+B 混合口桥接拓扑（VLAN 1 未标记 + VLAN 85 标记）、插件预设值与 Option 125 自动注入、验证与排障 |

## 常用入口

- **确认机型支持情况与能否刷入闪存**：见上游说明的[支持机型与适配状态](../README.origin.md#支持机型与适配状态)；ZWRT-Mod 发布固件的机型见[首页](../README.md#支持机型与固件)
- **配置上海电信 A/B 双平面机顶盒**：见 [上海电信 A+B 双平面 IPTV 配置](iptv-shanghai.md)
- **首次拆机接 TTL 刷入固件**：请先阅读 [`flashing/README.md`](flashing/README.md) 顶部的五条安全红线
- **遇到问题需要提交 GitHub Issue**：请按 [`diagnostics/selftest-and-troubleshooting.md`](diagnostics/selftest-and-troubleshooting.md) 附上 `zwrt-ppu-selftest --all --json` 输出
- **准备适配新机型或提交代码 PR**：请先阅读 [`development/new-device-and-pr-guide.md`](development/new-device-and-pr-guide.md)

## ZWRT-Mod 补充文档

- **[`build-and-packages/github-actions.md`](build-and-packages/github-actions.md) — 用 GitHub Actions 编译全部机型的固件包**（手动触发，编出来的包没有实机验证）。
- **[`experimental-hooks.md`](experimental-hooks.md) — 默认关闭的实验性口子一览**（原厂没有对应硬件路径的自研功能：只编译进固件、默认不启用、未实机验证；列出每个口子的开关、PPU 槽位、打开后写什么和已知限制）。文末《已转为正式功能（本轮）》一节说明本轮转为默认开启的三项：FTTR 硬件 DBA、带标签 LAN/PON 转 Wi-Fi（D-21 tagged）、有线同口路由回环（自研，偏离原厂），以及它们的关闭方法。
- **[`tunnel-and-cpu-paths.md`](tunnel-and-cpu-paths.md) — 隧道与 CPU 路径：哪些在 NPU 硬件里，哪些不在**（原厂 NPU 能力逆向与 ZWRT-Mod 在没有硬件路径时的优化）。
