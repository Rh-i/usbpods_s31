# AirPods Pro 2 48k/16 实测

> **历史文档**：记录旧固件（normal / lhdc-high 双模式）或早期调试过程，当前统一双核布局、IRAM 和音频修复后行为/数值可能已不同。当前文档见 [docs/README.md](../../README.md)。


日期：2026-12-08

测试条件：

- 固件：normal 模式
- 耳机：AirPods Pro 2
- 槽位：1
- USB：48000 Hz / 16 bit / 2 ch
- 音频源持续播放
- TX 功率：18 dBm
- 音量：40%
- 未重新烧录，只通过槽位配置、断开、重新连接切换编码

切换顺序：

```text
slotcfg 1 codec ...
disconnect
connect 1
```

## 结果

| 编码    | 实际格式 | 流 kbps | CPU0 |    CPU1 |   包率 | push_drops | send_fails |
| ------- | -------- | ------- | ---: | ------: | -----: | ---------: | ---------: |
| AAC-ELD | 48k/16   | 256     |   2% | 62–71% | 36.6/s |          0 |          0 |
| AAC-LC  | 48k/16   | 240     |   2% |     39% | 51.6/s |          0 |          0 |
| SBC     | 48k/16   | 未统计  |   2% |      5% | 55.0/s |          0 |          0 |

## 任务占用

AAC-ELD：

```text
eld_enc   core=1  cpu≈55%
btstack   core=1  cpu≈6%
btdm      core=1  cpu≈7%
```

AAC-LC：

```text
aac_enc   core=1  cpu≈35%
btstack   core=1  cpu≈7%
btdm      core=1  cpu≈8%
```

SBC：

```text
sbc_enc   core=1  cpu≈7%
btstack   core=1  cpu≈4%
btdm      core=1  cpu≈7%
```

## 说明

normal 模式下 Controller、BTstack 和编码器都在 CPU1，CPU0 只运行 USB、控制台和业务，因此 CPU0 始终约 2%。

AAC-ELD 使用 3 AU/包，约 36.6 包/s；AAC-LC 一包一个 LATM AU；SBC 最多 8 帧/包。

ELD 的 CPU 占用明显高于 AAC-LC 和 SBC，原因是 FDK AAC-ELD AOT 39、VBR 编码和 3 AU 打包的计算量更高。

当前 normal 模式不启用 LHDC。LHDC 需要 `btmode lhdc` 并软重启。

## 重构后回归（2026-12-08）

固件完成目录/组件重构、上游子模块替换和 PCM slot ISR 安全修复后复测。耳机、槽位和 USB 格式不变：

- normal 模式，AirPods Pro 2，槽位 1
- USB 48000 Hz / 16 bit / 2 ch
- 音乐源持续播放（Haruna），音量 46%
- TX 功率 18 dBm
- 每个编码按 `slotcfg` → `disconnect` → `connect 1` 切换，等待 `stream=1 playing=1` 后取 12 秒窗口

| 编码 | 包率 | CPU0 | CPU1 | 窗口 push_drops | 窗口 send_fails |
|---|---:|---:|---:|---:|---:|
| SBC | 58.1/s | 2% | 23% | 0 | 0 |
| AAC-LC | 53.6/s | 2% | 51–52% | 0 | 0 |
| AAC-ELD | 38.1/s | 2% | 71–72% | 0 | 0 |

三档都能正常出声，测试期间没有再出现 USB 声卡重启。设备累计 `push_drops=112542` 来自更早的切换/重启阶段，本轮三个 12 秒窗口内均未增长；`send_fails` 始终为 0。

### ISR 修复说明

重构中给 PCM slot 加了阻塞互斥锁，但 USB PCM 回调实际运行在 `tud_audio_rx_done_isr()` 中断上下文，触发：

```text
assert failed: xQueueSemaphoreTake queue.c:1718
slot_lock()
audio_slot_push_samples()
```

已改为 ISR 安全的 `portMUX` 临界区，修复后 SBC、AAC-LC、AAC-ELD 回归通过。

### 与重构前数据的差异

上一节是重构前固件的基线，两节使用不同的时间窗口和音源，不能逐项直接比较。以本节数据作为当前固件基线。
