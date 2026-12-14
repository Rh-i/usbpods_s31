# 路线图与待办

## 当前状态

- 产品是 A2DP Source：USB UAC2 输入 → 软件编码（SBC/AAC/AAC-ELD/LDAC/LHDC）→ Bluetooth。
- 192k/24 LHDC 900/1000 已稳定；Controller、BTstack 和全部编码器在 CPU1，
  USB/控制台/设置/LED 在 CPU0。
- 44.1k/1000 的 684 B 包超过 `LHDC_MTU_FOR_PACKING=656` 与 sink 媒体预算，
  固件自动降为 44.1k/900；44.1k/1000 不是可用组合。
- 当前 192k/24/1000：`lhdc_enc` 约 47–48%，CPU1 约 76–79%，CPU0 3–5%。

## 待办

### 1. 硬件编解码/加速器可行性（可能不可行）

- 先确认芯片/SDK 是否真的提供可用的硬件音频**编码器**（不是 ASRC、不是 SIMD）。
  当前 S31 查到的硬件是：
  - ESP PIE 128-bit SIMD：GCC-only 汇编；LHDC 热路径是 Rust/LLVM，不会自动使用；
    SBC/AAC/LDAC 也没有现成 PIE 内核。
  - 硬件 ASRC/GDMA：本路径没有重采样（主机跟随 codec 采样率），没有软件 ASRC
    负载可替换；强行使用会引入重采样，违背当前 bit-exact/不重采样设计。
  - 没有发现硬件 SBC/AAC/LDAC/LHDC 编码器。
- 若未来 SDK/芯片文档确认存在硬件编码器或可用的 PIE 加速路径：
  - 先做可行性原型（一个热内核），要求编码输出 bit-exact。
  - 成功后再逐步把软件编码热路径迁到硬件/加速器，释放 CPU。
- 说明：当前 Source 是“编码”不是“解码”；未来若增加 USB DAC/接收端模式，
  才涉及解码器，硬件解码器需另行确认。

### 2. 空闲核心跑 LVGL/交互/IO

- 如果硬件编解码/加速落地，CPU1 余量增加后，可在空闲核心上运行：
  - LVGL 显示、触摸/按键/旋钮；
  - GPIO/传感器、USB HID、外部 IO；
  - 其他用户交互和业务扩展。
- 音频/蓝牙实时路径继续保持独立核心，避免 UI 抢占导致 5 ms 包节拍抖动。
- 当前不改变核心布局；需要单独做 CPU0/CPU1 的 A/B 和长时间稳定性测试。

### 3. 其他候选

- 44.1k/24、1000 kbps 的 LHDC profile 做完整听感/长窗口验证。
- AFH/RSSI 诊断与 Wi-Fi 干扰场景的 1000 kbps 余量评估。
- 硬件 PIE 仅在确认工具链、对齐和 bit-exact 后再考虑，不直接改生产热路径。
