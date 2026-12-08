# 历史文档（old）

本目录保存旧版本、旧硬件和旧目录结构留下的资料，**只作参考，不再维护**。

历史文档中的相对链接可能指向 RP2350 旧仓库或旧目录，已经失效；以文字说明为准。

这些文档里的以下内容可能与当前固件不一致，请勿照做：

- 旧的 `normal` / `lhdc-high` 双模式说明（当前固件已合并为统一双核布局，`btmode` 只报告 `unified`，不再重启切换）；
- 旧的 CPU 归属（当前 Controller、BTstack 和 SBC/AAC/AAC-ELD/LDAC 编码在 CPU1；LHDC 192k 编码在 CPU0）；
- 旧的目录路径（`code/`、`main/` 等，当前工程在 `firmware/`）；
- RP2350 / Pico 原始工程的编译、烧录和引脚说明；
- 旧固件的 CPU/包率实测数据（当前布局和 IRAM 优化后数值已经不同）。

## 当前文档

- 项目入口、构建、TUI、限制和许可：[../../README.md](../../README.md)
- 当前目录和构建说明：[../layout.md](../layout.md)
- 三副耳机全协议/全参数回归矩阵与实测：[../testing/headsets.md](../testing/headsets.md)
- 文档索引：[../README.md](../README.md)

## 本目录内容

| 路径 | 内容 | 说明 |
|---|---|---|
| `benchmarks/airpods-48k.md` | AirPods Pro 2 48k/16 的 AAC-ELD/AAC/SBC CPU 与包率 | 旧 normal 模式实测；当前统一布局/IRAM 后需重测 |
| `benchmarks/wf1000xm4-ldac-96k.md` | WF-1000XM4 96k/24 LDAC 330/660/990 实测 | 旧 normal 模式实测；当前 Controller 在 CPU1，数值会不同 |
| `debug/S31-BT-debug.md` | S31 蓝牙 bring-up 调试记录 | 早期调试过程，问题多已修复 |
| `bringup/` | M0、M1、M3-M5 bring-up 报告 | 早期硬件/协议验证记录 |
| `rp2350/` | RP2350 原工程文档 01-10 | 移植来源参考，不适用于 S31 |
| `old-layout/` | 旧根目录整理方案、目录结构说明、目录速查 | 描述 `code/`、`main/` 时代的布局 |
| `s31-port-plan.md` | 最初的 S31 移植方案 | 方案阶段文档，部分决策已变更 |
| `codec-support-plan.md` | 早期编解码器支持计划 | 已由当前实现和测试矩阵取代 |
