# Apple AAC-ELD over A2DP（厂商自定义编解码器 0x8001）

> 英文原版已按整理要求删除；本文是完整中文版。上游项目：<https://github.com/wasdwasd0105/USBPods-Pico2W>。

> 本文是原英文协议的简体中文译文。若与原始英文存在出入，以原始英文为准。本篇属于进阶协议笔记，初学可先跳过。

## 概述

Apple 将 AAC-ELD 用作**厂商自定义 A2DP 编解码器**（而非标准 MPEG-2/4 AAC）。它注册在 Apple 的蓝牙厂商 ID `0x004C` 下，编解码器 ID 为 `0x8001`，承载于常规 A2DP 媒体通道。

## AVDTP 编解码器发现

### SEP 能力（14 字节）

AirPods 在其 AVDTP SEP 能力中，以非 A2DP 厂商编解码器的形式通告 AAC-ELD：

```
4C 00 00 00   vendor_id = 0x0000004C（Apple，小端）
01 80         codec_id  = 0x8001（AAC-ELD，小端）
00 80         object_type 位图 = 0x0080（AAC-ELD）
00 8C         sampling_freq 位图（0x008 = 48 kHz）| 声道（0xC = 单声道 + 立体声）
00            保留
83 E8 00      VBR=1（第 23 位），最大码率 = 256000（第 22..0 位）
```

### SET_CONFIGURATION（14 字节）

源端回送所选配置：

```
4C 00 00 00   vendor_id = 0x0000004C
01 80         codec_id  = 0x8001
00 80         object_type = AAC-ELD
00 84         freq = 48 kHz（0x008）| 声道 = 立体声（0x4）
00            保留
83 E8 00      VBR=1，码率 = 256000
```

注意 **`VBR = 1` 位**——256 kbps 是**上限，而非目标值**。见下文"码率行为"。

## 编解码器参数

| 参数 | 值 | 说明 |
|-----------|-------|-------|
| **AOT** | 39（ER AAC ELD） | 抗误码增强低延迟 AAC（Error-Resilient AAC Enhanced Low Delay） |
| **采样率** | 48000 Hz | |
| **声道数** | 2（立体声） | |
| **帧粒度（granule）** | 480 采样 | 48 kHz 下每帧 10 ms |
| **SBR** | 开启，**降采样（ratio = 1）** | SBR 扩展以核心编码器速率运行，不同于 HE-AAC 的双速率 SBR |
| **码率** | **VBR**，实测平均约 227 kbps，上限 256 kbps | |
| **传输封装** | 裸 Access Unit | 无 LATM/LOAS/ADTS 封装 |
| **帧率** | 100 fps | 48000 / 480 |

由于 SBR 以 ratio = 1 运行，主机可能将设备的码流报告为 24 kHz——那是核心编码器的速率，由 SBR 重建高频段。帧长仍为 480 采样 / 10 ms。

## RTP 包格式

基于一次 macOS → AirPods 会话中连续 **3732 个媒体包**的空口验证。标准 12 字节 RTP 头；各不变字段的实测一致率为 100%：

| 字段 | 值 | 说明 |
|---|---|---|
| 版本（Version） | 2 | |
| 填充 / 扩展 / CSRC 计数 | 0 / 0 / 0 | |
| **标记位（Marker）** | **0——从不置位** | 不用于标记不连续 |
| **负载类型（Payload type）** | **96（0x60）** | 动态类型 |
| 序列号（Sequence） | 每包 +1 | |
| **时间戳（Timestamp）** | **1 kHz 时钟（毫秒），每包 +30** | 见下文 |
| **SSRC** | **0x00000000——始终如此** | 从不随机化 |

### RTP 时间戳基于毫秒，而非基于采样

在 58.408 s 的连续测试中，时间戳推进了 **58 287** 个单位——隐含时钟为 **997.9 Hz ≈ 1 kHz**。若采用基于采样的时钟，48 kHz 下应推进 2 803 584。平均每包推进恰好 **30.00**，而平均包间隔为 30.06 ms：即每毫秒一个单位，恰好对应 48 kHz 下 3 × 480 采样 = 30 ms。

逐包增量在 29/30/31/32/33 之间抖动，均值恰为 30.00，说明时间戳直接取自真实的毫秒时钟，而不是累加计算出的采样计数。

> 基于采样的 `timestamp += 1440` 在 AirPods 上也能正常播放——它们能容忍这种写法——但这并不是 macOS 实际发送的方式。若怀疑音视频同步或抖动缓冲行为存在问题，值得与之对齐。

### 负载结构

每个 RTP 包携带 **3 个 AAC-ELD 帧**，每帧前有一个 4 字节的 Apple 头：

```
+-- 帧 1 ----------------------------------------------+
| Apple 头（4 字节） | 裸 AAC-ELD AU（约 300 字节）     |
+-- 帧 2 ----------------------------------------------+
| Apple 头（4 字节） | 裸 AAC-ELD AU（约 300 字节）     |
+-- 帧 3 ----------------------------------------------+
| Apple 头（4 字节） | 裸 AAC-ELD AU（约 300 字节）     |
+------------------------------------------------------+

负载总计：约 912 字节（3 × (4 + 约 300)）
```

### Apple AAC-ELD 长度头（每帧 4 字节）

```
字节 0: 0xB0 | (sequence >> 8) & 0x0F    -- 标记 0xB0 + 序列号高 4 位
字节 1: sequence & 0xFF                   -- 序列号低 8 位
字节 2: 0x10 | (au_size >> 8) & 0x0F      -- 标记 0x10 + 长度高 4 位
字节 3: au_size & 0xFF                    -- 长度低 8 位
```

- **序列号**：12 位计数器（0–4095），**每帧**递增，在 0xFFF 处回绕
- **AU 长度**：12 位字段；实际最大值为 **2047 字节（0x7FF）**
- **标记半字节**：`0xB`（字节 0 高 4 位）和 `0x1`（字节 2 高 4 位）为固定标识

例如：`B0 0A 11 33` 表示序列号 10、AU 长度 307 字节。

### 空口实测的完整包布局

```
ACL   (4B)  0B 20 9F 03   句柄 0x00B | PB=0b10 自动可冲刷 | 长度
L2CAP (4B)  9B 03 07 04   长度 | CID 0x0407
RTP  (12B)  80 60 33 61 00 0D 14 0F 00 00 00 00
            V=2  PT=96  seq=0x3361  ts=857103（毫秒）  SSRC=0
AU #1       B9 FA 11 2B   seq=0x9FA(2554) 长度=0x12B(299)  + 299 字节 AAC-ELD
AU #2       [4 字节头]    seq=2555                         + AU
AU #3       [4 字节头]    seq=2556                         + AU
```

全部 3732 个包均验证一致：头半字节 `0xB` / `0x1` 占 100%，Apple AU 序列号**每包 +3**（恰好 3 个 AU），AU 长度 **4–320 字节**，ACL 长度始终等于 L2CAP 长度 + 4，且 ACL 包边界标志**始终为 `0b10`（自动可冲刷）**。

最后一点对链路鲁棒性至关重要——见"丢包下的链路行为"。

## 包时序

| 指标 | 值 |
|--------|-------|
| 每包帧数 | 3 |
| 每帧采样数 | 480 |
| 每包采样数 | 1440 |
| 包间隔 | 30 ms |
| 每秒包数 | 约 33 |
| 每包负载 | 约 912 字节 |
| 有效码率（含头部） | 约 250 kbps |

## 码率行为

**稳态为 VBR**，经三种独立方式确认：

1. AVDTP `SET_CONFIGURATION` 携带 **`VBR = 1`**，256000 只是*最大值*。
2. 实测 AU 长度持续变化——3732 个空口抓包中介于 **4–320 字节**。
3. 帧长采样结果为最小 278 / 最大 320 / 平均 303 字节，平均约 227 kbps——并非恒定。

**链路劣化时，macOS 不会降低码率。** 直接实测：在约 70% 丢包、反复出现音频完全中断的 30 s 内，编码器输出完全平稳——

| 10 s 窗口 | AU 数量 | 平均 AU 长度 | 最小 | 最大 |
|---|---|---|---|---|
| 正常 | 223 | **300.0 B** | 228 | 320 |
| **丢包** | 315 | **300.3 B** | 225 | 320 |
| **丢包** | 315 | **301.7 B** | 230 | 320 |
| **丢包** | 329 | **300.8 B** | 231 | 320 |
| 正常 | 333 | **300.3 B** | 232 | 320 |

——即便链路在 **−106 dBm** 下报告高达 **100% 的重传率**，结果依然如此。不要假设源端会在链路变差时限速；它会一直以全速编码。

## 丢包下的链路行为

以下两点对实际稳定性的影响，远大于编解码器调参：

1. **媒体包必须可自动冲刷**（ACL 包边界标志 `0b10`），并在链路上设置 **200 ms 自动冲刷超时**。
2. **绝不因链路问题暂停、限速或重启编码器。** 传输全程以完整的实时速率继续。

两者结合意味着：链路劣化时数据包会被**丢弃**，而不是排队。接收端因此看到的是带*空洞*的码流——由其解码器进行掩盖——而不是迟到的突发陈旧音频；后者正是打乱 ELD 解码器重叠相加（overlap-add）状态、导致失步的原因。

**如果你的控制器不遵守自动冲刷超时**，媒体数据会无限制地排队和重传，链路恢复很久之后接收端仍在播放严重延迟的音频。这种情况下，应在控制器的 TX 缓冲区持续满载超过截止时间后，由主机发起一次冲刷。

## 兼容性说明

### 可用配置

- **AOT 39（ER AAC ELD）、480 采样、SBR ratio = 1、VBR 峰值 256 kbps**——完整的 macOS 参数形态——并附带 Apple 逐帧头。已通过硬件验证。
- **AOT 39、480 采样、无 SBR、265 kbps CBR** 同样可用——AirPods 接受该配置——但这不是 macOS 发送的配置。

### 不可用配置

- **512 采样帧粒度**：AirPods 播放约 0.1 s 后停止。必须为 480（10 ms 模式）。
- **无 Apple 头**（直接拼接裸 AU）：无音频输出。
- ~~**SBR**：不稳定~~——**更正：那些测试中 SBR 实际上从未启用。** 见下方 FDK 说明；`aacEncOpen()` 必须分配 SBR 模块，否则 `AACENC_SBR_MODE` 会被静默忽略。

### FDK-AAC 编码器设置（与 macOS 对齐——SBR + VBR）

```c
aacEncOpen(&handleAAC, 0x03, 2);                          // 0x03 = AAC 核心 + SBR 模块！
                                                          // 0x01 会使 SBR_MODE 静默失效
aacEncoder_SetParam(handleAAC, AACENC_AOT, 39);           // ER AAC ELD
aacEncoder_SetParam(handleAAC, AACENC_BITRATE, 256000);   // 仅在 CBR 模式下使用（VBR 下被忽略）
aacEncoder_SetParam(handleAAC, AACENC_SAMPLERATE, 48000);
aacEncoder_SetParam(handleAAC, AACENC_CHANNELMODE, 2);    // 立体声
aacEncoder_SetParam(handleAAC, AACENC_GRANULE_LENGTH, 480); // 10 ms 帧
aacEncoder_SetParam(handleAAC, AACENC_SBR_MODE, 1);       // 开启 LD-SBR
aacEncoder_SetParam(handleAAC, AACENC_SBR_RATIO, 1);      // 降采样，与 Apple 一致——
                                                          // 不是双速率；帧粒度保持 480/10 ms
aacEncoder_SetParam(handleAAC, AACENC_BITRATEMODE, 5);    // VBR_5（立体声标称约 192k，
                                                          // 最接近实测 ~227k 平均值的 FDK 预设）
aacEncoder_SetParam(handleAAC, AACENC_PEAK_BITRATE, 256000); // 上限：maxBitsPerFrame
                                                          // = 256000/100 = 320 B——恰好是
                                                          // 空口所见的最大 AU 长度
aacEncoder_SetParam(handleAAC, AACENC_AFTERBURNER, 0);    // 关闭（受 CPU 限制）
aacEncoder_SetParam(handleAAC, AACENC_TRANSMUX, TT_MP4_RAW); // 裸 AU
```

**务必确认 SBR 真正进入了码流**：读取编码器的 ASC（`aacEncInfo` → `confBuf`），要求 `ldSbrPresentFlag` 为 1 且 frameLength 保持 480。`aacEncOpen(..., 0x01, ...)` 只分配 AAC 核心；之后调用 `AACENC_SBR_MODE` 时找不到 SBR 编码器实例，却**仍返回 `AACENC_OK`**——因此该设置会静默地什么都不做。

两条工程注意事项：

- **只要某个具体码率必须真正生效，就切换到 CBR（`AACENC_BITRATEMODE = 0`）。** VBR 下 FDK 会忽略 `AACENC_BITRATE`，因此共存限速、低延迟游戏码率或用户选择的码率都会静默失效。
- **按峰值而非平均值来规划包缓冲。** VBR 下每个 AU 的长度上限是 `PEAK_BITRATE / 800` 字节（256 kbps 时为 320 B），而不是 `bitrate / 800`。

## 信号丢失恢复

如果媒体包可自动冲刷，本不应出现信号丢失；但如果无法做到，`信号丢失恢复`（Signal Loss Recovery）可能会有帮助。

AAC-ELD 使用帧间预测（重叠相加加窗），因此编码器和解码器都携带依赖前序帧的状态。若帧丢失，或在串流中途引入不连续，解码器的重叠上下文就会与编码器偏离；此时仅恢复传输可能只得到静音。

### 症状

L2CAP 发送缓冲区被填满，`can_send_now` 不再触发，编码路径在已有数据暂存的情况下卡住。链路恢复后数据包重新流动，但接收端尽管收到格式良好的码流，却不输出音频。

### 恢复方法：复位编码器并执行 SUSPEND → START

完整的 AVDTP SUSPEND → START 周期会让接收端冲刷并重新初始化其解码器。配合本地编码器复位，两端都能从干净状态重新开始：

1. **复位编码器**——以相同参数关闭再重新打开，以清除重叠/预测缓冲区
2. **复位 AU 序列号计数器**
3. **复位 RTP 时间戳**
4. **发送 AVDTP SUSPEND**
5. **收到 SUSPEND 确认后，发送 AVDTP START**

```c
int suspend_threshold = (cur_codec == 4) ? 1 : 3;

if (fail_count >= suspend_threshold) {
    if (cur_codec == 4) {
        aacEncClose(&handleAAC);
        aacEncOpen(&handleAAC, 0x03, 2);   // 0x03：保留 SBR 模块的分配
        // ... 重新应用所有 AACENC_* 参数 ...
        aacEncEncode(handleAAC, NULL, NULL, NULL, NULL);

        aaceld_frame_sequence = 1;
        context->rtp_timestamp = 0;
    }

    a2dp_demo_timer_stop(context);
    avdtp_source_suspend(cid, seid);
    // 在 AVDTP_SI_SUSPEND 回调中 → avdtp_source_start_stream()
    // 在 AVDTP_SI_START 回调中 → a2dp_demo_timer_start()
}
```

### 为什么仅复位序列号/时间戳不够

只复位序列号和时间戳而不执行 SUSPEND → START 是无效的：接收端仍持有上一次解码帧留下的陈旧重叠缓冲，而来自刚复位编码器的帧假设重叠区为零。这种不匹配会产生静音或杂音。只有 SUSPEND → START 周期才能清除接收端的解码器状态。

### Suspend 恢复定时器

若发送 SUSPEND 时接收端已超出范围，响应可能永远不到。发送 SUSPEND 后启动一个 3 秒定时器；若超时无响应，直接调用 start-stream 强制恢复。

### 预防胜于恢复

一次恢复周期会损失约一秒的音频，因此应尽量避免陷入需要恢复的境地：

- **绝不因为链路看似变差就停止编码器或数据泵**——暂停后再恢复的码流本身就是造成解码器失步的不连续。
- **限制发送积压**，让陈旧音频被丢弃而不是迟到送达（见"丢包下的链路行为"）。
- **保持 AU 序列号连续**，跨越任何丢包，使接收端看到的是普通的内容空洞，而不是序列号断裂。
