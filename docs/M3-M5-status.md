# M3 / M4 / M5 状态记录

> 日期：2026-12-06
> 固件：`usbpods_s31`（Classic-only，SBC + AAC-LC）

## M3 A2DP Source 引擎（SBC）

`code/device/bt/btstack_avdtp_source.c` 是 S31 V1 专用引擎，按 RP2350
`btstack_avdtp_source_rp2350.c` 裁剪重写：

- PCM slot 池：32 KB arena，SBC 16×128 samples；USB 回调 push、BTstack 任务 pop；
- 5 ms 发送泵：按墙钟累计 `samples_ready`，封顶 50 ms；
- AVDTP 发现 / 能力扫描 / SET_CONFIGURATION / OPEN / START / SUSPEND；
- SBC 编码复用 `codec_sbc.c`，RTP 时间戳按 128 samples/帧；
- 自动 10 s inquiry，CoD major=Audio/Video 时自动 `avdtp_source_connect`；
- AVRCP Target 播放/暂停/上一首/下一首 → USB HID；
- AVRCP Controller 绝对音量 → `media_tracker.volume`。

**实测**：HCI up、inquiry、设备列表正常；当前实验环境没有 Audio/Video
类设备，自动连接未触发（CoD major 只有 1/5）。需要耳机上电后复测
AVDTP/SBC 出声。

**已知缺口**：flush/PB 标定、weak-link 恢复、Core1 编码、relay/HFP/LDAC/LHDC。
这些留给 M6 或后续版本。

## M4 AAC-LC

- `components/fdk-aac` 直接编译 `third_party/fdk-aac` 的编码器子集：
  `libAACenc`、`libArithCoding`、`libFDK`、`libMpegTPEnc`、`libPCMutils`、
  `libSBRenc`、`libSACenc`、`libSYS`；
- 不修改上游源码；`gnu++11`、`-O2`、`-fno-exceptions -fno-rtti`；
- `codec_aac.c` 已加入构建，`HAVE_AAC_FDK=1`，注册表顺序 AAC → SBC；
- `codec_fdk_fill()` 在 S31 引擎内实现（AAC-LC，每次 tick 最多 1 AU）；
- AVDTP AAC capability/configuration 事件已接入。

**自测**：启动时打开 FDK、编码一帧 48 kHz/16 bit/2 ch 静音：

```
AAC selftest: frameLength=1024 ch=2 out=512 B err=0 time=4250 us
```

首帧 4.25 ms，低于方案 P99 < 12 ms 的预算。耳机上的 AAC 协商/LATM
播放仍需实测。

## M5 CDC 控制台（基础版）

`code/service/console/console.c` + `code/tasks/console_task.c`：

- USB 任务把 CDC RX 排进 1 KB 环形缓冲，控制台任务解析，避免跨任务碰 TinyUSB；
- `usb_task` 使用 `tud_task_ext(1, false)`，CDC TX 环至少每毫秒排空一次，命令即时响应；
- 命令：`help`、`status`、`stats`、`scan`、`list`、`pair <mac>`、`forget <mac>`、
  `codec aac on|off`、`disconnect`、`vol <0-127>`、`reboot`；
- 响应 `OK` / `ERR`，状态一行输出。

实测 `help/status/stats/list/codec/forget` 均能执行；`pair` 需要目标耳机地址后复测。

**NVS**：`settings.c` 使用 `usbpods/cfg` blob，200 ms 防抖由 `settings_task` 提交；
`reboot` 前 `settings_flush()`。首次启动写默认值，第二次启动日志为
`settings: loaded settings`，已验证掉电/重启保留。

**待做**：`flush <ms>`、事件 `EVT` 主动上报、LED 状态映射、AVRCP 播放状态/元数据。

## 当前构建

- app 约 1.2 MB，4 MB factory 分区 71% 空闲；
- 依赖：BTstack v1.8.3、FDK-AAC 2.0.3、TinyUSB 0.19.0~3、led_strip 3.1.1；
- 构建：`. ./env_idf.sh && idf.py build`；
- 烧录：`idf.py -p /dev/ttyACM0 flash`。

## 已知问题

1. 无 Audio/Video 类耳机，M3/M4 的端到端播放未验证；
2. USB 主机在空闲时反复开关 UAC2 alt（约 32 ms 周期），不影响接收，但需要查清是 PipeWire 探测还是流参数问题；
3. HS 音频目前用 `bInterval=1`/196 B；`bInterval=4` 的 alt=1 无数据，待 `usbmon` 对比；
4. AVRCP 只做了按键转发和绝对音量，未做播放状态/元数据；
5. 控制台还没有 `EVT` 主动上报（扫描结果、连接/断开目前只进 ESP 日志）。
