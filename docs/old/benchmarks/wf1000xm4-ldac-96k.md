# Sony WF-1000XM4 LDAC 96k/24 实测

> **历史文档**：记录旧固件（normal / lhdc-high 双模式）或早期调试过程，当前统一双核布局、IRAM 和音频修复后行为/数值可能已不同。当前文档见 [docs/README.md](../../README.md)。


日期：2026-12-08

测试条件：

- 固件：normal 模式（Controller、BTstack、LDAC 编码器都在 CPU1）
- 耳机：Sony WF-1000XM4，槽位 2
- USB：96000 Hz / 24 bit / 2 ch
- 主机 PipeWire 强制 96k，源音频由主机重采样；S31 不重采样、不转位深
- TX 功率：18 dBm
- 音量：37%
- 电脑通过 PipeWire/Edge 持续播放
- 未重新烧录，只通过槽位配置、断开、重连切换档位

切换顺序：

```text
slotcfg 2 ldac 330|660|990
disconnect
connect 2
```

等待 `connected=1 codec=LDAC stream=1 playing=1`，稳定 2 秒后取 30 秒窗口。

## 结果

| LDAC 档位 | 实测码率 |    包率 |  CPU0 | CPU1 | 窗口 push_drops | 窗口 send_fails |
| --------- | -------: | ------: | ----: | ---: | --------------: | --------------: |
| 330       | 330 kbps |  62.5/s |    2% |  52% |               0 |               0 |
| 660       | 660 kbps | 125.0/s | 2–3% |  71% |               0 |               0 |
| 990       | 990 kbps | 187.4/s |    2% |  80% |               0 |               0 |

CPU1 来自窗口结束时的 `metrics`，并与 `tasks` 的 IDLE1 余量核对。

## 任务占用

| 档位 | ldac_enc | btstack | btdm |   IDLE1 |
| ---- | -------: | ------: | ---: | ------: |
| 330  |      30% |      9% |  10% | 48–49% |
| 660  |      36% |     15% |  18% |     29% |
| 990  |      38% |     20% |  20% |     20% |

四个任务都在 CPU1。CPU0 只运行 USB、控制台、设置和 LED，稳定在 2% 左右。

## 包率

96 kHz 下 LDAC 每帧 256 个采样，2.667 ms，375 帧/s。libldac 把整帧装入约 661 字节的发送预算：

- 330 kbps：每帧约 110 字节，6 帧/包，理论 62.5 包/s
- 660 kbps：每帧约 220 字节，3 帧/包，理论 125 包/s
- 990 kbps：每帧约 330 字节，2 帧/包，理论 187.5 包/s

实测包率与上述一致。990 的包率不到 330 的 3 倍，是因为每包帧数从 6 降到 2。

## 切换与丢包

30 秒稳定窗口内 `push_drops` 和 `send_fails` 均为 0。

本次会话中，有一次改档并重连后累计 `push_drops` 增加 1092，另一次增加 1220；其余改档没有增加。稳定播放后计数不再增长。`send_fails` 全程为 0。

## 内存

990 kbps 播放时：

```text
MEM ram_used=179656 ram_total=316535 ram_largest=69632
```

## 热切换与 AAC/SBC（2026-12-08）

重构后复测，Sony WF-1000XM4，槽位 2，normal 模式，音乐持续播放，音量 46%，TX 18 dBm。

LDAC 三档只在播放中执行：

```text
slotcfg 2 ldac 330
slotcfg 2 ldac 660
slotcfg 2 ldac 990
```

不执行 `disconnect`/`connect`，每次都等 `status` 的 `ldac`/`ldac_mode` 更新后取 12 秒窗口。

| 编码     | USB 格式 |    包率 | CPU0 |    CPU1 | 窗口 push_drops | 窗口 send_fails |
| -------- | -------- | ------: | ---: | ------: | --------------: | --------------: |
| LDAC 330 | 96k/24   |  62.8/s |   2% |     50% |               0 |               0 |
| LDAC 660 | 96k/24   | 125.7/s |   2% | 69–70% |               0 |               0 |
| LDAC 990 | 96k/24   | 188.5/s |   2% | 74–75% |               0 |               0 |
| AAC-LC   | 48k/16   |  47.1/s |   2% |     51% |               0 |               0 |
| SBC      | 48k/16   |  50.8/s |   2% |     21% |               0 |               0 |

SBC 实测 `bitpool=53`，已经是 SBC 规格上限；两次窗口包率为 50.2–50.8/s。

AAC-LC 和 SBC 需要切换编码开关并断开重连：

```text
slotcfg 2 codec ldac off
slotcfg 2 codec aac on      # AAC-LC
disconnect
connect 2
```

SBC 保持开启，关闭 AAC 后同样断开重连。AAC/SBC 时主机 USB 需要 48k/16，LDAC 时恢复到 96k/24。

LDAC 热切换期间 `stream=1`、`playing=1` 保持，三个窗口 `push_drops` 和 `send_fails` 都是 0。

### LDAC 初始化修复

换成上游 ldacBT submodule 后，LDAC 初始化失败：

```text
Couldn't initialize LDAC encoder: 0x40300000
```

原因是上游 `LDACBT_MTU_REQUIRED=679`，而项目为了适配默认 672 字节 L2CAP MTU，传入的 MTU 是 673。已在 `components/ldac/CMakeLists.txt` 的构建目录生成一份本地副本，将下限改为 200，submodule 工作树保持干净。

### 主观听感

SBC 档位能听到底噪，AAC-LC 和 LDAC 未报告同样问题。SBC 的 bitpool 已经是 53，包率和 drops 正常，固件侧没有可再提高的编码参数。

用 AirPods Pro 2 做对照：

- SBC 协商为 44.1k/16，bitpool 53
- 包率 49.5/s，CPU1 21%，窗口 drops 0，send_fails 0
- 用户确认没有 WF-1000XM4 上的底噪

因此 SBC 底噪是 WF-1000XM4 侧的表现，不是 SBC 编码器或当前固件路径的通用问题。
