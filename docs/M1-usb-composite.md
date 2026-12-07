# M1 USB 复合设备 bring-up 记录

> 日期：2026-12-06
> 固件：`usbpods_s31`（UAC2 + CDC ACM + HID 单配置）
> 主机：Linux（PipeWire/ALSA），USB 3 根端口直插

## 1. 实现

| 文件 | 内容 |
| --- | --- |
| `code/device/usb/usb_descriptors.c/.h` | 单配置复合描述符、HS/FS other-speed、Device Qualifier、字符串 |
| `code/device/usb/uac2.c` | UAC2 Clock Source / Feature Unit / alt setting / RX 回调 / HID 键 |
| `code/device/usb/usb_serial.c` | CDC TX 环形缓冲 + M1 临时回环 |
| `code/device/usb/tusb_config.h` | TinyUSB 0.19 配置（HS、UAC2/CDC/HID） |
| `code/tasks/usb_task.cpp` | `tud_task()` + CDC 排空 + HID 泵 |

端点分配（实测与设计一致）：

| 端点 | 类型 | 包长 | bInterval | 用途 |
| --- | --- | ---: | ---: | --- |
| `0x01` OUT | ISO | 196 B | 1 | UAC2 PCM |
| `0x83` IN | INT | 6 B | 6 | UAC2 音量/静音 |
| `0x84` IN | INT | 16 B | 1 | CDC 通知 |
| `0x04` OUT | BULK | 512 B | — | CDC 数据 |
| `0x85` IN | BULK | 512 B | — | CDC 数据 |
| `0x86` IN | INT | 8 B | 6 | HID 消费类 |

## 2. 实测结果

| 项 | 结果 |
| --- | --- |
| 设备枚举 | `lsusb`：`cafe:7015 USBPods USBPods S31` |
| 速率 | `/proc/asound/cards`：`USBPods S31 ... high speed` |
| UAC2 声卡 | `card 2: S31 [USBPods S31]` |
| PCM 接收 | 播放 2 s 48k/16/2 WAV：**382,896 B / 15,954 包**（理论 384,000 B） |
| CDC | `/dev/ttyACM1`；20 × 512 B 回环，**10,240 B 全对** |
| HID | `/dev/input/by-id/usb-USBPods_USBPods_S31_...-event-if04` |
| Windows | 待测 |

## 3. 已知差异与问题

1. **HS ISO bInterval**：按移植方案用 `bInterval=4 / 196 B` 时，主机 `SET_INTERFACE alt=1` 成功，但 `tud_audio_rx_done_isr` 一个包都没收到；改成与 canary 相同的 `bInterval=1 / 196 B` 后立即正常。后续用 `usbmon` 对比 4 和 1 的主机发包行为，再决定 V1 默认值（方案 Q8）。
2. **TinyUSB 回调名**：0.19 使用 `tud_audio_rx_done_isr()`，旧的 `tud_audio_rx_done_pre_read_cb()` 不会被调用；该回调在 ISR 上下文，不能打印日志。
3. **CDC 通知端点 bInterval**：TinyUSB 的 `TUD_CDC_DESCRIPTOR` 宏生成 1，方案写 6；不影响功能，后续需要时改成自定义 CDC 描述符。
4. **临时 CDC 回环**：`usb_serial_echo()` 只用于 M1 验收，M5 控制台接入后删除。
5. **音频数据去向**：当前 `usbpods_usb_pcm_rx()` 是弱钩子，M3 由 BT/A2DP slot 池提供强定义。

## 4. 下一步

- M2：BTstack v1.8.3 只读接入（不改 `third_party/btstack` 源码），补 S31 Classic/VHCI 配置；
- M3：slot 池 + SBC 编码 + AVDTP，实现第一版出声；
- M5：CDC 控制台替换临时回环。
