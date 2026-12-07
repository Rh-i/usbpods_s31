# USBPods S31 多编解码器支持计划

> 日期：2026-12-07
> 当前可用：SBC、AAC-LC（A2DP Source，AirPods Pro 2 已验证）

## 1. 现成架构

- `code/device/bt/codec/codec.h`：`codec_ops_t`（`available / configure / release / fill / send`）；
- `code/device/bt/codec/codec_registry.c`：按优先级排列的编解码器表，选择时从上往下取第一个“本端可用 + 对端接受”的；
- `code/service/settings/settings.h`：
  - `codec_dis`：按 `CODEC_ID` 位禁用（SBC 永远可用）；
  - `ldac_quality`：LDAC 330/660/990 kbps；
  - `lhdc_rate`：LHDC V5 码率；
- AVDTP 事件：
  - SBC/AAC 走 `AVDTP_SUBEVENT_SIGNALING_MEDIA_CODEC_SBC_*` / `*_MPEG_AAC_*`；
  - LDAC/LHDC/aptX 走 `AVDTP_SUBEVENT_SIGNALING_MEDIA_CODEC_OTHER_CAPABILITY` /
    `*_OTHER_CONFIGURATION`，需要按 vendor id + codec id 路由。

## 2. 各编解码器状态

| 编解码器 | 上游库 | 当前状态 | 主要工作 |
| --- | --- | --- | --- |
| SBC | BTstack 内置 | ✅ 已验证 | 无 |
| AAC-LC | `third_party/fdk-aac` | ✅ 已验证（240 kbps CBR） | 无 |
| AAC-ELD | `third_party/fdk-aac` | 代码已有 `codec_aaceld.c`，未入 registry | 打开 AOT=39、Apple 4 字节帧头、按 ELD 帧长配置 slot/RTP |
| LDAC | `third_party/ldacBT` | `codec_ldac.c` 已有，未编译/未入 registry | 加 `components/ldac` 编译 libldac；接入 vendor 事件；`ldac_quality` 调 330/660/990 |
| LHDC V5 | `third_party/lhdcv5`（Rust） | `codec_lhdc.c` 已有，未编译/未入 registry | 为 riscv32-esp 交叉编译 Rust staticlib，或移植 C wrapper；接入 vendor 事件 |
| aptX / aptX HD / Adaptive | 无开源编码器 | ❌ 不可直接实现 | 需要 Qualcomm 授权 SDK/编码器；先定义 `codec_aptx_ops` 接口，拿到 SDK 后再接 |

## 3. 接入步骤（按优先级）

### 3.1 LDAC（最优先）

1. 新建 `components/ldac`：GLOB 编译 `third_party/ldacBT/libldac/src/*.c`，不改上游；
2. `main/CMakeLists.txt` 加 `HAVE_LDAC=1` 与 include；
3. `codec_registry.c` 增加 `&codec_ldac_ops`（在 AAC 前或按用户设置排序）；
4. S31 引擎的 `a2dp_event_handler` 增加 `MEDIA_CODEC_OTHER_CAPABILITY/CONFIGURATION` 分支，
   调用 `codec_ldac_matches()` 后走 `codec_ldac_on_capability/on_configuration`；
5. console 增加 `codec ldac on|off`，quality 用现有 `ldac_quality`；
6. 用支持 LDAC 的耳机/音箱实测 44.1/48/96 kHz、330/660/990 kbps。

### 3.2 LHDC V5

1. 先确认 `third_party/lhdcv5` 的许可与目标架构；为 riscv32-esp 生成 staticlib；
2. 新建 `components/lhdc` 链接该 staticlib，保留 C wrapper `lhdcv5BT_enc.c`；
3. 接入方式与 LDAC 相同（vendor 0x053A / codec 0x4C35）；
4. 5 ms 帧、2 字节媒体头、`lhdc_rate` 码率；
5. 用 LHDC 耳机实测。

### 3.3 AAC-ELD

1. 打开 `codec_aaceld_ops`，确认 FDK AOT=39、480 样本/10 ms、Apple 4 字节帧头；
2. 仅在耳机明确通告 ELD SEP 时选择；否则保持 AAC-LC。

### 3.4 aptX

- aptX/aptX HD/aptX Adaptive 的编码器不是开源实现，**没有授权 SDK 就无法合法/可靠地集成**；
- 先定义 `codec_aptx_ops` 与 vendor id/codec id 匹配接口，保持 registry 可插拔；
- 拿到 Qualcomm SDK 后按 LDAC 同样方式接；不要在未授权情况下使用来路不明的二进制。

## 4. 选择与回退策略

- registry 顺序即优先级；建议：LDAC → LHDC → AAC-ELD → AAC-LC → SBC（可按设置调整）；
- 对端未通告的 codec 自动跳过；SBC 永远是最终回退；
- 每个 codec 的 `max_media_payload_size` 必须按协商 MTU 重新计算，不能沿用 SBC 的 1011 B；
- 采样率/帧长/RTP 时钟按 codec 实际值设置（AAC-LC 已修复为 1024）；
- 切换 codec 只在下一次 AVDTP 连接时生效。

## 5. 测试设备需求

AirPods Pro 2 只支持 SBC/AAC，无法验证 LDAC/LHDC/aptX。需要：

- LDAC：Sony WH-1000XM 系列或支持 LDAC 的 Android/便携播放器/耳机；
- LHDC：支持 LHDC 的耳机（部分小米/OPPO/一加）；
- aptX：支持 aptX 的耳机 + 授权编码器。

没有对应硬件时，只能做编译与自测，不能宣称“已验证”。
