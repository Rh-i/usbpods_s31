# 耳机回归测试与实测记录

本文是 USBPods S31 的硬件回归清单和实测记录。听感由测试者确认，协议/指标通过 TUI、
WebUI 或 CDC 命令读取。**v1.0.7 已移除 LHDC 192k/24 与 USB 176.4/192k 主机能力
（LHDC 最高 96k/24）；该变更在无耳机条件下只做了构建、Rust 单测、协议/bench 静态检查，
第 5 节列出耳机回来后的回归项。本文第 4 节含 192k 的数据均为移除前的历史基线，不能
当作当前版本的验收结果。**

## 1. 测试环境

- 固件：v1.0.9（`0x165140`）构建；统一双核布局（Controller 任务/中断、BTstack、全部编码器
  在 CPU1；USB、控制台、设置、状态灯在 CPU0）。
- 主控：ESP32-S31-WROOM-3（N16R32，16 MB Flash + 32 MB PSRAM）。
- 主机：Linux + PipeWire，WebUI/TUI 二选一运行；或 Windows + WebUI（手动切系统声音格式）。
- 每次测试前记录：USB 实际格式、编码格式/码率、CPU0/CPU1、内部 SRAM/PSRAM、`tx_pkts`、
  `push_drops`、`send_fails`、`slot_ready`、HWM/内存快照。
- 每次切换编码/格式前确认槽位配置：编码开关和手动格式在下次连接生效；LDAC/LHDC 码率
  支持运行中热切；TX 功率下次连接生效。

## 2. 耳机与编码能力

### 槽位 1：AirPods Pro 2

| 编码 | 采样率 | 位深 | 参数/备注 |
|---|---|---|---|
| AAC-ELD | 48000 | 16 | FDK AOT39，480 样本/帧，VBR5 256 kbps；固定 48k |
| AAC-LC | 44100 / 48000 | 16 | LATM/MCP1，CBR，峰值受实际 media MTU 限制 |
| SBC | 44100 / 48000 | 16 | JOINT_STEREO，bitpool 53；44.1k 由固件重采样 |

### 槽位 2：Sony WF-1000XM4

| 编码 | 采样率 | 位深 | 参数/备注 |
|---|---|---|---|
| LDAC | 44.1 / 48 / 88.2 / 96 kHz | 16 / 24 | 330 / 660 / 990 kbps，支持运行中热切；990 使用合法 3-DH5 掩码（0x130E；历史值 0x1000 被拒） |
| AAC-LC | 44.1 / 48 kHz | 16 | CBR |
| SBC | 44.1 / 48 kHz | 16 | JOINT_STEREO，bitpool 53；曾重点回归 2 秒停顿/振铃问题 |

### 槽位 3：MOONDROP MIRAGE

| 编码 | 采样率 | 位深 | 参数/备注 |
|---|---|---|---|
| LHDC V5 | 44.1 / 48 / 96 kHz | 16 / 24 | 256 / 400 / 500 / 900 / 1000 kbps；44.1k 最高 900（1000 自动降为 900）；96k 固定 24-bit；192k/24 已移除 |
| AAC-LC | 44.1 / 48 kHz | 16 | CBR |
| SBC | 44.1 / 48 kHz | 16 | JOINT_STEREO |

## 3. 测试用例矩阵

### 公共用例

| ID | 用例 | 步骤 | 通过标准 |
|---|---|---|---|
| C1 | 连接/播放 | 选槽位 → 连接，主机播放测试音 | `stream=1 playing=1`，有声音 |
| C2 | 暂停/恢复 | 主机暂停 10 秒后播放 | 3 秒内恢复，无旧音频、无持续无声 |
| C3 | 长暂停 | 暂停 60 秒后播放 | 3 秒内恢复；AAC-ELD/LDAC/LHDC 都要测 |
| C4 | 切槽播放 | 播放中切到另一槽再切回 | 新槽出声，旧槽无残留，无 USB 重新枚举 |
| C5 | 音量同步 | WebUI/TUI、主机音量、耳机按键 | 三处同步且无跳变；重启后音量保持 |
| C6 | 断线重连 | 耳机放回仓/关机再开机 | 自动回连或手动连接成功，`stream=1` |
| C7 | 稳态指标 | 播放中观察 `metrics`/`rates` 30–60 秒 | `push_drops`、`send_fails` 不持续增长 |
| C8 | USB 格式/位深 | 分别用 48k/16、48k/24、96k/24 和错误 alt（含 176.4/192k 请求应被拒绝） | 16-bit 编码内部重采样；24-bit 编码要求 rate 匹配，16-bit 同 rate 主机 PCM 走位深扩展兜底；无 EPIPE/无声 |
| C9 | `tasks` 诊断 | 连接/切 codec 时执行 `tasks` | 输出正常、不崩溃/不乱码；观察各任务 HWM |
| C10 | 反复重连/轮询 | 播放中频繁 `metrics`/`rates`/`trace`，并断开重连 AAC/LHDC/LDAC | 不触发 UAF/崩溃；串口不会卡死 |

### 槽位 1（AirPods Pro 2）

| ID | 编码/参数 | 步骤 | 通过标准 |
|---|---|---|---|
| A1 | AAC-ELD 48k/16 | 连接播放，暂停 10/60 s 恢复 | 出声；恢复 ≤3 s；`push_drops=0` |
| A2 | AAC-LC 44.1k/16 | 连接播放 | 出声；重采样路径正常 |
| A3 | AAC-LC 48k/16 | 连接播放，重连并同时轮询 metrics | 出声；无杂音/停顿/崩溃 |
| A4 | SBC 44.1k/16 | 连接播放 | 出声；`sbc_bp=53` |
| A5 | SBC 48k/16 | 连接播放 | 出声；无规律停顿 |
| A6 | 编码切换 | AAC-ELD → AAC → SBC → AAC-ELD | 每轮都出声；stream endpoint 池不耗尽 |
| A7 | 位深切换 | 主机切 16-bit/24-bit alt | 16-bit codec 截断/重采样；不无声、不崩溃 |

### 槽位 2（WF-1000XM4）

| ID | 编码/参数 | 步骤 | 通过标准 |
|---|---|---|---|
| W1 | LDAC 96k/24 990/660/330 | 连接播放；运行中 990→660→330→990 | 每档出声；热切 ≤1 s；无断连 |
| W2 | LDAC 48k/24 990 | 连接播放 | 出声；CPU1 在预算内 |
| W3 | LDAC 96k/16 990 | 连接播放 | 出声；16-bit slot 正常 |
| W4 | AAC-LC 44.1k/48k 16-bit | 连接播放 | 出声；无停顿 |
| W5 | SBC 44.1k/48k 16-bit | 连接播放 | 出声；不出现 2 秒停顿/振铃 |
| W6 | 编码切换 | LDAC → AAC → SBC → LDAC | 每次出声；无残留包/池冲突 |
| W7 | 暂停恢复 | 暂停 10/60 s；含 `LDAC.flush` 新路径 | 恢复无旧音频，时间戳连续 |

### 槽位 3（MOONDROP MIRAGE）

| ID | 编码/参数 | 步骤 | 通过标准 |
|---|---|---|---|
| M1 | LHDC 96k/24 1000/900/500 | 连接播放，观察 CPU/丢样 | 出声；CPU1 预算内；稳态 `send_fails=0`、`push_drops=0` |
| M2 | LHDC 96k/24 256/400/auto | 连接播放/热切 | 出声；auto→900；稳态丢样=0 |
| M3 | LHDC 48k/24 1000/500 | 连接播放 | 出声；稳态丢样=0 |
| M4 | LHDC 48k/16 | 连接播放 | 出声；16-bit profile 正常 |
| M5 | LHDC 44.1k/24/16 | 连接播放；1000 档 | 出声；1000 自动钳到 900；实际 kbps 240/480 档正常 |
| M6 | LHDC 96k/16 请求 | 修改槽位配置为 96k/16 后连接 | 固件按 96k/24 profile 协商（高采样率固定 24-bit） |
| M7 | LHDC 热切码率 | 96k/24 1000→500→1000→auto | 不重连；每档出声；无持续丢包 |
| M8 | LHDC 切采样率 | 96k→48k→44.1k→96k | 重连后每档出声 |
| M13 | LHDC 192k 移除/旧 NVS | 新配置请求 192k；旧 NVS `lhdc_hz=4` 连接 | 新配置明确拒绝；旧 code4 读取为 96k；主机 USB 只暴露 44.1/48/88.2/96k |
| M9 | AAC-LC 44.1k/48k | 连接播放 | 出声 |
| M10 | SBC 44.1k/48k | 连接播放 | 出声；无提速/噪声 |
| M11 | 暂停恢复/空载 | 暂停 10/60 s，主机不播放 | 无 AVRCP release 风暴；恢复无旧音频 |
| M12 | 异常 MTU/重配 | 如条件允许，模拟较小 L2CAP media MTU | 不因固定 656 包预算导致全部发送失败（待硬件/协议栈工具验证） |

## 4. 历史实测结果（修复前基线，供对比）

### 2026-12-08/09：槽位 1 / 2 全档位

- 环境：v1.0.x 开发固件，USB 48k/16 或 96k/24，PipeWire 手动切格式，串口直测。
- AirPods Pro 2：AAC-ELD 48k/16（CPU1≈66%，0 丢样）、AAC-LC 48k/16（CPU1≈47%）、SBC 48k/16（CPU1≈21%）均通过；AAC/SBC 44.1k 协商路径早期已验证。
- WF-1000XM4：LDAC 96k/24 990（CPU1≈77%，热切 330/48%、660/70% 通过）、96k/16 990（≈75%）、48k/24 990（≈69%）、AAC 48k/16（≈46%）、SBC 48k/16（≈22%）均通过；SBC 周期停顿问题在编码任务修复后通过。
- 当时的 LHDC 未上耳机测试；后续 LHDC 专项数据见下。

### 2026-12-09：MOONDROP MIRAGE（LHDC 专项，历史固件）

- 96k/24 1000/900/500：CPU1≈71/67/58%，约 200/200/100 包/s，稳态 `push=0`。
- 48k/24 1000/500：CPU1≈63/50%，通过。
- **以下 192k/24 条目为已移除功能的历史记录**：192k/24 500/400/256：CPU1≈21–23%，
  100 包/s，通过；192k/24 900/1000 在“S31 保持 master + ACL credit 10 + 16 包队列 +
  2-DH5（合法掩码 0x230E）+ startup trim/resync”等条件下曾测得 60 秒 200.8 包/s、`push=0`、
  CPU1≈77–88%；1000 kbps 与内容/RF 相关：纯 440 Hz 单音 CPU1 接近 100%，真实音乐约
  76–79%，边界档不保证所有内容/距离 0 丢样。当前版本已不支持 192k/24。
- 44.1k/1000：编码帧约 682 B + 2 B 头，超过 `LHDC_MTU_FOR_PACKING=656` 与常见 sink
  预算，固件自动降为 44.1k/900。
- 历史上还测得 192k/16 会落到未调校量化表；当时 96/192k 只协商 24-bit；当前 192k 移除后，
  96k 仍固定 24-bit，只报 16-bit 的高采样率耳机降级到 48k/16 或 44.1k/16。
- 后续内部 RAM 收紧（2026-12-13/14）把 LHDC IRAM 从 20,458 B 精简到 14,754 B、编码包
  共享池移到 PSRAM（11,392 B），并在 96k/24 上做过 `lhdcbench` 278 ms/200 帧。
- 2026-12-14 第二轮修复时 `.iram1.lhdc` 共 9 个热函数、15,856 B；移除 192k 后同一组
  9 个热函数属性保持不变，链接段缩小为 15,232 B（编译优化减少约 624 B）。

### 2026-12-13/14：内存收敛阶段实测

- AAC-ELD：关闭 SBR 后内部工作区明显下降；AirPods 上 33 AU/s、`push_drops=0`，
  CPU1≈71–83%（不同版本测量点）。
- LDAC 990/96/24：`ldac_enc` 栈从 8 KiB 缩到 4 KiB 时 HWM 约剩 2.1 KiB，播放正常；
  CPU1≈78%，`push_drops=0`。
- 编码包共享池移 PSRAM 后，AAC-ELD 内部空闲约 163 KiB、最大连续块约 98 KiB；
  LDAC/LHDC 当时未重新上耳机回归。
- **2026-12-14 代码审查发现 btstack 16 KiB 栈在 LHDC 连接时会被 Rust 按值构造的约
  23 KiB 栈帧压穿。最终修复不是扩大任务栈，而是把 `enc::Context` 的 `ebuffer`、
  `encoded_data_ch0/ch1` 改为 `Box` 堆分配；反汇编确认初始化主构造链约 6.6 KiB
  （ffi 832 B + Parameters 592 B + Context::new 4,096 B + 下层 928 B 等），
  `btstack` 保持 16 KiB，需用 `LHDC init stack HWM` 实测确认余量。**

### 2026-12-14 修复后实测（AAC-ELD / AirPods Pro；192k 移除前的上一构建）

- 烧录 `0x156e40` 旧构建（LHDC 192k/24 仍存在），启动日志正常：16 MB Flash、32 MB PSRAM、
  16 KiB `btstack` 栈；`MEM2` 显示 `sram_static≈66.6 KiB`、`slot_arena=11,520 B`（AAC-ELD）、
  `sram_free≈214.8 KiB`、`sram_largest≈147 KiB`（优化前 AAC-ELD 连接时 free≈161.7 KiB、
  largest≈94.2 KiB、static≈132.0 KiB）。
- AAC-ELD 48k/16 256 kbps 活跃播放（48k/16 测试 WAV）：`rx≈192 KB/s`、`tx≈33–34 包/s`、
  `push_drops=0`、`send_fails=0`，CPU1≈65–67%，CPU0≈2–6%；`tasks` 多次采样观察栈余量：
  `btstack` 剩余约 12.8 KiB、`eld_enc` 约 6.7 KiB、`usb`/`console`/`settings`/`status_led`
  均正常；80 s 连续测试音频播放期间 `push_drops=0`、`send_fails=0`。
- 暂停 10 s（PipeWire Pause）期间进入 `SILENCE_ON` 保活、无丢样，Start 后 `SILENCE_OFF`
  恢复；音量 46↔60（AVRCP/界面同步）正常；48k/16↔48k/24 主机切换后能回到 16-bit 并继续播放。
- 断开连接后 `slot_arena=0`、编码器/FDK 释放，内部 `sram_free≈279 KiB`；重连并保持主机
  PCM 活跃时重新分配 11,520 B，`push_drops=0`；槽位拨号中途切回 AirPods（取消旧 page）
  不再出现 `0x56 BTSTACK_MEMORY_ALLOC_FAILED`（实测约 4–6 s 恢复）。
- 控制台：非法 `txpower`/`vol`/`slotcfg` 参数返回 ERR；`rates` 单行输出；`reboot` 输出后
  重启并重连；`lhdcbench` 在流活跃时被拒绝（`ERR lhdcbench`）；WebUI 重启后 trace 缓存
  正确清空并从新 boot 的 seq=0 开始。
- **XM4 / LDAC 96k/24 990 kbps**（连接就绪后复测）：`usb=96000/24`、`codec=96000/24/990`，
  活跃测试音频播放 `rx≈575.9 KB/s`、`tx≈187–188 包/s`、`push_drops=0`、`send_fails=0`，
  CPU0≈5–7%、CPU1≈77–82%；`tasks` 显示 `ldac_enc` HWM 剩 2,156 B、`btstack` 12,892 B；
  `MEM2` `slot_arena=49,152 B`、`sram_free≈202.0 KiB`、`sram_largest≈100.4 KiB`。
  运行中热切 990→660→330→990 kbps 正常（`kbps` 随之变化，CPU1 约 72/69/56/72%），
  无丢样/发送失败；Pause→Start 测试 `push_drops=0`、`send_fails=0`，恢复后发送率回到
  约 188 包/s。
- **AAC-LC（MIRAGE，48k/16）**：165 kbps、`usb=48000/16`、`codec=48000/16`，
  `rx≈192 KB/s`、`tx≈46–47 包/s`、`push_drops=0`、`send_fails=0`，CPU1≈49–50%；
  `slot_arena=65,536 B`。
- **SBC（MIRAGE，48k/16）**：bitpool 53、`rx≈192 KB/s`、`tx≈75 包/s`、`push_drops=0`、
  `send_fails=0`，CPU1≈28%；`tasks` `sbc_enc` HWM 6,444 B，`slot_arena=8,192 B`。
- **LHDC 全格式/档位矩阵（MIRAGE，音乐类测试音；稳态窗口；192k 移除前的上一构建）**：
  以下均 `push_drops=0`、`send_fails=0`，USB/编码格式匹配并自动完成主机切换；192k/24 行为
  历史记录，当前版本已移除该档位：
  - 192k/24（已移除）：256/400/500/900/1000/auto 全部通过，CPU1≈73/77/79/80/89/87%，
    1 秒窗口 `tx` 100/100/100/100/200/201 包/s；`slot_arena=63,360 B`。
  - 96k/24：全部码率通过，CPU1≈60–69%，`tx` 100/100/100/200/201/200；arena 46,080 B。
  - 48k/24：全部通过，CPU1≈51–61%，`tx` 100/100/100/100/200/200；arena 46,080 B。
  - 48k/16：全部通过，CPU1≈51–62%，`tx` 200/99/100/200/200/200；arena 30,720 B。
  - 44.1k/24：全部通过，CPU1≈48–58%，有效 `kbps` 240/400/480/900/900(auto)；
    44.1k 下 256/500 档实际速率按 44.1k 表显示 240/480，设置 1000 自动钳到 900。
  - 44.1k/16：全部通过，CPU1≈47–58%，有效 `kbps` 240/400/480/900/900。
  - 96k/16 配置（旧构建同时测了 192k/16）：sink 支持 24-bit 时固件按策略协商为 96k/24
    （旧构建的 192k/16 在当时协商为 192k/24）；当前只保留 96k/24，192k 请求被拒绝。
  - 历史说明：用纯 440/880 Hz 单音做旧 **192k/24 900/1000** 压力测试时，CPU1 会到 100%、
    `slot_ready` 满载并出现 slot 丢样和 `IDLE1` task watchdog 警告（该档位已移除）；
    换音乐类信号后同档位稳态 `push_drops=0`。
- 历史修复（192k 移除前）：UAC2 `GET_RANGE` 控制缓冲 64 B 曾截断 6 档采样率响应（74 B），
  导致 ALSA 只看到 44.1/48/88.2/96/176.4 而没有 192k（PipeWire 报 `requested 192000,
  got 176400`）；当时把 `CFG_TUD_AUDIO_FUNC_1_CTRL_BUF_SZ` 调为 96 B 后
  `/proc/asound/card2/stream0` 列出 192000。随后移除 LHDC 192k/24 与 UAC2 176.4/192k：
  时钟范围收敛为 4 档（50 B），控制缓冲回退 64 B。
- 上一构建测试结束后已重启清空累计 `push_drops`，restore slot2 原始配置（旧固件停在
  LHDC 192k/24 900），当前稳态 `push_drops=0`、`send_fails=0`。
- 曾在前一轮构建观察到一次重连后 `push_drops=16320`（34×480）后稳定；该轮修复已消除
  连接时的冗余同步 NVS 写入（`tx_power`/`settings_saved_add`/`apply_slot_audio_cfg`），
  本轮多次重连/活跃播放/reboot 未再复现，仍需长播确认。

### 2026-12-14 LHDC 192k/24 与 USB 176.4/192k 移除后（无耳机，v1.0.7 构建前）

- 构建：`usbpods_s31.bin` `0x155550`（较上版 `0x156e40` 少 6,384 B flash）；ELF
  `.iram0.text` 110,294 B（`.iram1.lhdc` 15,232 B，9 个热函数属性不变）、
  `.dram0.data` 14,416 B、`.dram0.bss` 52,136 B；静态 DRAM 66,552 B。Rust
  `cargo test --lib` 3/3 通过（`lhdc_level`、`Context` 96k 上限、`Parameters` 拒绝 192k/
  接受 96k）；`cargo check --release --lib --target riscv32imafc-unknown-none-elf` 通过。
- 主机 USB 枚举：新固件烧录后 `/proc/asound/card2/stream0` 的 24-bit 与 16-bit alt 均只列
  `Rates: 44100, 48000, 88200, 96000`（176.4/192k 已移除）；`CFG_TUD_AUDIO_FUNC_1_CTRL_BUF_SZ`
  回退 64 B。测试主机上残留的 PipeWire `clock.force-rate=192000` 已清理，allowed-rates
  设为 4 档。
- 控制台（无耳机，无需 A2DP 连接）：`slotcfg 2 lhdc_hz 192000` → `ERR slotcfg lhdc_hz`；
  `lhdcbench 192000 24 7` → `ERR lhdcbench`；
  `lhdcbench 96000 24 7` → OK，200 帧 387,788 us（516 fps）、200 包 / 112,800 B，
  handle 初始化内部 heap 约降 40.8 KiB（246,907→206,063）、PSRAM 约降 19.5 KiB
  （33,546,624→33,527,164），bench 栈 HWM 24,488（32 KiB 栈）；
  `lhdcbench 48000 24 7` → 245,226 us（816 fps）；`lhdcbench 48000 16 5` → 192,944 us
  （1,037 fps）；`lhdcbench 44100 24 7` → 226,181 us（884 fps，122,800 B）；
  `lhdcbench 44100 16 5` → 192,984 us（1,036 fps，54,800 B）。
- `MEM2` 空闲快照：`sram_static=66,560`、`sram_free=279,795`、`sram_largest=212,992`；
  IRAM `used=110,336`。已通过控制台恢复 slot2 配置为
  `lhdc=auto lhdc_hz=auto lhdc_bits=auto`（重启后确认持久化）。
- **未执行**：无耳机，未做 LHDC 96k/24 A2DP 协商/听感回归、legacy NVS `lhdc_hz=4` 实际迁移
  上板验证和 96k 长播；见第 5 节。上一节旧构建的 192k/24 结果不属于当前验收。

### 2026-12-15 AirPods Pro（槽位 1）回归（最终固件 `0x155550`）

- **AAC-ELD 48k/16、256 kbps（A1）**：AutoHost 将主机切到 USB `48000/16`（alt2），
  `rx≈191,976 B/s`、`tx≈33–34 包/s`、CPU1≈70–72%、CPU0≈3%、`slot_arena=11,520 B`、
  `sram_free≈215.2 KiB`、`sram_largest=147,456 B`、PSRAM used≈102–105 KiB；
  `tasks`：`eld_enc` HWM 6,692 B（16 KiB 栈）、`btstack` 12,980 B；稳态
  `push_drops=0`、`send_fails=0`（总 `push_drops=46,208` 为 00:19:34 LDAC 瞬态遗留，
  见下）。
- **编码轮换（A6）**：逐个关闭优先级后重连验证：
  - AAC-LC 48k/16 256 kbps：USB 48k/16，`rx≈191,976 B/s`、`tx≈47 包/s`、CPU1≈51–52%、
    `slot_arena=65,536 B`、`sram_free=157,299 B`、`sram_largest=92,160 B`、PSRAM used≈100 KiB、
    `aac_enc` HWM 11,700 B（当时 20 KiB 栈，现为 16 KiB），稳态丢样/失败=0。
  - SBC 48k/16 bitpool 53：USB 48k/16，`rx≈192,000 B/s`、`tx≈51 包/s`、CPU1≈21–22%、
    `slot_arena=8,192 B`、`sram_free=263,179 B`、`sram_largest=196,608 B`、PSRAM used=16,616 B、
    `sbc_enc` HWM 6,444 B（8 KiB 栈），稳态丢样/失败=0。
  - 再恢复 AAC-ELD：AAC-ELD→AAC-LC→SBC→AAC-ELD 四次重连均成功，未耗尽 stream
    endpoint 池，`codec_dis` 已恢复为 0；并发 `metrics`/`tasks`/trace 轮询无崩溃。
- **位深兜底（A7）**：AAC-ELD 播放中将主机切 48k/24（alt1）时 USB `rx≈287,964 B/s`，
  编码仍 16-bit/48k、`tx≈33 包/s`、丢样/失败=0；切回 48k/16（alt2）恢复
  `rx≈191,976 B/s`。AAC-LC 播放中将主机切 44.1k/16：USB `rx≈176,380 B/s`，编码保持
  48k/16（内部重采样）、`tx≈47 包/s`、丢样/失败=0；切回 48k 正常。
- **暂停/恢复（A1 10 s）**：用 `pw-cli send-command 132 1/2` 暂停 USBPods sink 10.03 s，
  trace 出现 `SILENCE_ON`→`SILENCE_OFF`；暂停期间 USB `rx=0`、A2DP 仍以
  `tx≈33–34 包/s` 保活，恢复后约 1 s 内 `rx` 回到 `191,976 B/s`，`push_drops/send_fails`
  无新增。60 s 暂停尚未在本轮复测。
- **LDAC 间歇瞬间无声观测（XM4，00:19:34）**：播放中捕获一次约 0.5 s 异常：
  `push_drops` 0→46,208（361×128 样本，约 0.48 s）、`slot_ready` 峰值 32、CPU1 79→72%
  后恢复，同时 WebUI 日志出现 `空闲 槽位 3 LDAC`；期间主机 monitor RMS 持续非零、USB
  PCM 仍在送、链路仍 connected、`send_fails=0`，约 1 s 内恢复。该时刻接近用户取用
  AirPods 的时间，需确认是否为其他耳机上电/回连干扰或 LDAC pipeline 短暂阻塞；待复现。
- **听感确认**：上述编码轮换/位深/暂停测试期间主机 monitor 输出持续非零，计数器正常；
  实际听感需用户确认。

### 2026-12-15 MOONDROP MIRAGE（槽位 2）LHDC 96k/24 回归（v1.0.7 `0x155550`）

- **协商/恢复**：MIRAGE 能力上报 `rates 0x35 fmt/br 0x86`（含历史 192k 位）；源端只公告
  `rates 0x34`，auto 配置协商为 `96000 Hz / 24-bit / 900 kbps`（config `rate 0x04 fmt 0x82`，
  block 480，bitrate index 7），未出现 192k。调试日志 `LHDC init stack HWM: 8716 words`；
  `tasks`：`lhdc_enc` 栈余量 15,272 B（16 KiB 栈）、`btstack` 余量 8,520 B。
  `slot_arena=46,080 B`，活跃 `sram_free=176,351 B`（≈172.2 KiB）、`sram_largest=110,592 B`
  （≈108 KiB），PSRAM used≈36 KiB；静态 DRAM 66,560 B。
- **启动瞬态**：主机音频与建链同时触发时 `push_drops` 有 1,440–1,920 样本（3–4 slot，
  startup resync/trim），稳态播放窗口内无新增丢样/失败；主机无流时连接保持 LHDC 200 包/s
  静音保活。
- **96k/24 长播 + 内容压力**：
  - 密集多音（3 分量/声道，mean -14.6 dBFS）96k/24 900 连续 50 s + 运行中切 1000 连续 50 s：
    `rx=575,928–576,000 B/s`、`tx=199–201 包/s`、CPU1 77–80%、`push_drops/send_fails=0`、
    `slot_ready=0–1`、`pktq=0–1`、`enc_avg≈1.7–1.9 ms`。
  - 纯 1 kHz 单音 96k/24 1000 连续 12 s：CPU1 72–73%、`tx=200 包/s`、丢样/失败=0。
- **96k/24 热切码率**（运行中 `slotcfg 2 lhdc`）：256/400/500/900/1000/auto 实际 `kbps`
  与 `tx` 分别为 256/400/500/900/1000/900、100/100/101/199/200/200 包/s；CPU1≈53/58/62/
  79/80/78%；热切响应约 1.3–2.0 s（编码器延迟生效），期间及之后 `push_drops/send_fails=0`。
- **采样率/位深组合**（每次改配置后重连，主机随 EVT USBREQ 自动切格式）：
  | 槽位配置 | 协商结果 | USB 速率 | 稳态 tx/CPU1 | arena | sram_free |
  |---|---|---|---|---|---|
  | 96k/16 | 回退 **96k/24** | 96k/24 `rx≈576 KB/s` | 200/s, 78% | 46,080 | 176,363 |
  | 48k/24 | 48k/24 | 48k/24 `rx≈288 KB/s` | 200/s, 61% | 46,080 | 176,363 |
  | 48k/16 | 48k/16 | 48k/16 `rx≈192 KB/s` | 199/s, 62% | 30,720 | 191,723 |
  | 44.1k/24 | 44.1k/24 | 44.1k/24 `rx≈264.5 KB/s` | 183–184/s, 57–58% | 46,080 | 176,363 |
  | 44.1k/16 | 44.1k/16 | 44.1k/16 `rx≈176.4 KB/s` | 184/s, 58% | 30,720 | 191,723 |
  所有组合播放稳态 `push_drops=0`、`send_fails=0`。
- **44.1k 码率表/钳制**：运行中设置 256/400/500/900/1000/auto，实际 `kbps` 为
  240/400/480/900/900/900，`1000` 自动钳制到 900；热切响应约 1.8–2.0 s，丢样/失败=0。
- **暂停/恢复（10 s）**：PipeWire 节点 Pause 10.03 s 触发 `SILENCE_ON`→`SILENCE_OFF`；
  暂停期间 `rx=0`、A2DP 200 包/s 保活，恢复后约 1.2 s 回到 `rx≈576 KB/s`；丢样/失败=0。
- **192k/176.4k 拒绝**：WebUI `slotcfg lhdc_hz 192000/176400` 返回 400
  `LHDC 采样率无效`；`host_format 192000/176400` 返回 400 `不支持的主机格式`；
  `/proc/asound/.../stream0` 仅列 `44100, 48000, 88200, 96000`。
- **legacy NVS `lhdc_hz=4` 实测迁移**：备份 64 KiB NVS 后临时写入原始
  `usbpods/audiocfg` 槽位 2 `lhdc_hz=4`，恢复/烧录 v1.0.7 `0x155550`。启动后
  `slotcfg 2` 读取显示 `lhdc_hz=96000`（仅内存归一化），MIRAGE 自动连接并协商
  96k/24 900、`tx=200 包/s`、丢样/失败=0；重启后 NVS 转储中旧值 4 保留（启动未额外写
  flash）。测试后已通过 WebUI 恢复槽位 2 为 `lhdc=auto lhdc_hz=auto lhdc_bits=auto`。
- **观察**：一次测试脚本配置参数错误但仍执行重连的迭代中出现短暂发送停滞
  （累计 `push_drops` 1,440→322,560，`pktq=15`、CPU1 48% 后恢复），对应 2026-12-15 的
  偶发无声现象；现已按用户要求完成定位与修复（见下节）。

### 2026-12-15 硬件 ASRC、发送停滞修复与 LHDC 1000 稳定性验证（未发布构建）

- **硬件 ASRC 集成实机测试**（MIRAGE 槽位 2 临时关闭 LHDC 后连接 AAC-LC 48k/16；下列 CPU0 数字为当时 asrc 任务临时在 CPU0 的记录，最终任务固定在 CPU1）：
  - 主机 44.1k/16（`auto_host off`，避免 WebUI 约 10 s 后把主机拉回 48k）：
    USB 44100/16，`rx=176,356–176,376 B/s`，codec 48k/16，`tx=46–47 包/s`，
    CPU0 18–22%、CPU1 60–62%，`push_drops=0`、`send_fails=0`；`asrcstat` 10.34 s 累计
    `in=456,000 out=496,326`（比值 1.0884），`drops=0 errors=0`；`tasks`：`asrc` 约 3% CPU，
    栈余量 3,092/4,096 B（当次配置；最终栈改为 3,072 B，理论余量约 2 KiB，待复测）。
  - 主机 44.1k/24：USB 44100/24，`rx=264,570 B/s`，codec 48k/16，`tx=47 包/s`，
    CPU0 16%、CPU1 61%，`push_drops=0`、`send_fails=0`；ASRC `in/out` 增量比值正确。
  - 主机 96k/16：USB 96000/16，`rx=383,904 B/s`，codec 48k/16，`tx=47 包/s`，
    CPU0 13–16%、CPU1 57–58%，`push_drops=0`、`send_fails=0`（走原软件线性回退）。
  - AAC 活跃 + 硬件 ASRC 打开：`sram_free=145,475 B`、`sram_largest=79,872 B`；
    当前最终构建空闲（未开 codec/ASRC 句柄）：`sram_free=271,551 B`、`largest=204,800 B`，
    静态 DRAM 69,612 B，`usbpods_s31.bin` 0x163770（主要增量为 `espressif/esp_asrc` 及其
    依赖；硬件 ASRC 常驻约 8 KiB 内部 heap）。
  - 说明：ESP-IDF 6.1.1 只内置 ASRC 寄存器 HAL 与 GDMA adapter，实际驱动为组件管理器
    `espressif/esp_asrc` 1.2.0（`HW_ONLY`）；支持 8/16/24/32/44.1/48k→44.1/48k、16-bit
    立体声，88.2/96k 由调用方保留软件线性回退；硬件打开/处理失败时自动回退软件并在 2 s
    后重试。
- **发送停滞修复（已落地，静态/启动烟测通过）**：
  - NVS 写入移出热路径锁：`settings_flush`、`pair_slots_save_pending`、`tx_power_flush`
    均在锁内复制快照/清 dirty、锁外执行 `nvs_set_blob/nvs_commit`；槽位表/能力/音频配置与
    TX 功率统一 dirty + 300 ms 防抖，`reboot`/`mode` 前 flush。多次重启后槽位/音频配置保持。
  - 断链/重拨/切槽/rate-resync 前 `audio_link_quiesce()` 停泵并清 ASRC/slot/预编码包；
    新链路、释放和断开统一 `cancel_link_timers()` 取消旧一次性定时器；修复 false idle；
    START 请求检查返回值并短定时重试；CAN_SEND 请求先置标志、返回状态并在 pump 加 100 ms
    TX 看门狗；VHCI RX 环为事件预留空间、丢 ACL credit 归还失败用 10 ms 定时重试；
    BTstack L2CAP buffer 错误路径释放、HCI 失败回滚 credit、RTP seq 仅成功后递增、缺失
    endpoint/CID 返回错误。
  - 烟测：空载与串口重连稳定；连续 6 轮不同 TX 功率 disconnect/connect 无 panic；重启后
    配置持久。播放中重连/切槽/扫描的音频静默注入复现未完成（见下）。
- **LHDC 96k/24 1000 kbps 观察与缓解**：
  - 首次基线（v1.0.7 代码 + 当次未提交 ASRC 集成，耳机状态正常）：音乐类 96k/24 文件
    150 s，`rx≈576 KB/s`、`tx≈200 包/s`、`push_drops/send_fails=0` 大多数时间；
    约 104 s 处出现一次空口掉落（`push_drops` +3,840 = 8 slot，`pktq=15`、`slot_ready=11`、
    CPU1 81–82%）数秒后自行恢复，说明 200 包/s 已紧贴 2-DH5 空口完成率。
  - 后续测试中耳机进入低电/弱信号状态：18 dBm 平均 `tx≈195 包/s` 仍有批次丢样，
    12 dBm≈182 包/s、8 dBm≈165 包/s（更低功率显著恶化，说明固定 18 dBm 已生效、瓶颈在
    空口重传），关闭 page scan 对吞吐无改善；随后 MIRAGE 无法再分页（启动连接状态
    0x04 Page Timeout，疑为电量耗尽/关机），最终 1000 kbps 长测与 ASRC 栈复测因此阻塞。
  - 已实现缓解并构建：播放期间关闭 page scan（stop 恢复）；slot 池溢出改为一次 trim
    到 75% 低水位；LHDC live kbps 改为无锁缓存；CAN_SEND/TX 看门狗与 SEND_FAIL/PKTQ_FULL
    trace；LHDC 发送队列由 16→32→**128 包**（PSRAM 共享池 91,136 B，约 640 ms 余量）。
  - **2026-12-15 后续定位（合法包型 + CPU1 热路径优化）**：MIRAGE 恢复连接后实测
    remote MTU=679（payload=667）：1 帧 626 B+头=644 B 只能走 2-DH5，2 帧 1266 B
    无法装入；500 kbps 两帧一包 100 包/s，900/1000 固定 200 包/s。旧包型掩码
    0x2000/0x1000 因 BR 允许位全 0 非法、被控制器 0x1A 拒绝；改为合法掩码 0x230E
    （BR DM1 占位 + 仅 2-DH5）/0x130E 后 MIRAGE 返回 status=0 并 Packet Type Changed；
    MIRAGE 不支持 EDR3（0xCC18/0xCF1E 均被 0x1A 拒绝）。临时将 `lhdc_enc` 放 CPU0
    时 96k/24/1000 150 s 音乐长播稳态 200 包/s、pktq 0–1、无新增丢样；按用户要求
    最终恢复全部编码任务/ASRC 在 CPU1、CPU0 只跑 USB/控制台/设置/状态灯，并以
    全量 `.iram1.lhdc` 热路径（编码/FFT/算术编码/缓冲约 24.6 KiB，`lhdcbench 96000 24 7`
    200 帧 385,548 us）、编码任务事件唤醒（10 ms 兜底替代 1 ms 轮询）、128 包队列优化；
    CPU1 布局下的 1000 长播待 MIRAGE 恢复可连接后复测（本次复测时 MIRAGE 不在可连接
    状态，槽位 1 AirPods 连接正常）。状态灯改为 10 ms 刷新低亮度快速彩虹渐变
    （红→橙→黄→绿→青→蓝→紫，约 3 s 一圈，峰值亮度 10/255）。

### 2026-12-16 v1.0.8 收尾回归与诊断记录

- **构建/静态**：`usbpods_s31.bin` `0x163770`；静态 DRAM 69,612 B（bss 53,488 +
  data 16,124）；LHDC 热路径 `.iram1.lhdc` + 热表 `.dram1.lhdc`；全部编码/ASRC/
  Controller/BTstack 仍在 CPU1。
- **MIRAGE LHDC 96k/24 1000（槽位 2）**：用户长测确认无问题；窗口实测 `tx≈197–204
  包/s`、`nocp_pkts==nocp_evt==can_evt≈tx`、`ring_acl/ring_evt=0`、
  `push_drops/send_fails=0`、`enc_avg≈1.4–1.9 ms`，CPU0≈5–8%、CPU1≈60–67%，
  芯片温度约 58–75 °C（随连续播放/环境变化）。`pktq` 在 128 包队列内波动。
- **发送/credit 诊断**：`rates` 输出 NOCP/CAN_SEND/VHCI ring 计数；完成率下降时
  `tx/nocp/can_evt` 同步，说明 S31 发送泵没有漏请求；`send_fails=0`。
- **链路边缘行为与 A/B**：同一环境完成率短暂约 182–199 包/s（均值约 194）时，
  128 包队列会填满并出现 `PKTQ_FULL/SLOT_DROP`；刷回 v1.0.7 基线 `5af7784` 同样复现，
  确认属于从机/空口完成节奏而非单次固件改动；5 ms 泵已回退 2 ms。当前 500 kbps
  两帧一包约 101 包/s、`pktq=2–5`、`push_drops=0` 稳定；900 kbps 约 194–202 包/s
  （一帧一包，占空比不变）不能改善；TX 12/18 dBm 无稳定差异，当前恢复 `tx=18`。
- **硬件 ASRC**：MIRAGE AAC-LC 48k/16 下主机 44.1k/16、44.1k/24、96k/16 输入
  `asrcstat` 比值正确、`drops=0 errors=0`；AirPods AAC-ELD 48k/16 切换
  44.1k/16 实测 `in=78960 out=85942 drops=0 errors=0`。
- **芯片温度/WebUI**：`metrics temp_c` 在刚启动约 58 °C，连续播放约 68–75 °C；
  WebUI 普通视图页脚与详细参数概览关键指标显示；`/api/state` 返回 `temp_c`。
- **AFH**：MIRAGE 远端 `remote_afh_cap=1 remote_afh_class=1`；`afh all` 在断开时
  返回 `status=0x00`，有 ACL 时返回 `0x0C Command Disallowed`（控制台先提示
  `ERR afh link active`）；开启的 host classification 在重启后清除（`sent=0`）。
- **LVGL**：硬件方案已写入 `companion-board-plan.md` 第 8 节，属于下一项目规划，本工程不实现显示驱动。
- **v1.0.9 收敛修订（2026-12-17 发布，已烧录，`0x165140`、静态 DRAM 69,660 B）**：
  - AirPods Pro / AAC-ELD 48k/16 256 kbps 活跃播放：`push_drops=0`、`send_fails=0`、
    `nocp_pkts==nocp_evt==can_evt==tx`、`slot_ready≈0`，CPU1≈77–78%，`slot_arena=11,520 B`、
    `sram_free≈194.6 KiB`、`sram_largest=129,024 B`；`tasks` 余量 `btstack 12,960`、
    `eld_enc 6,688`、`usb 3,096`、`asrc 2,600` 字节。
  - UAC2：`amixer -c 2` 显示 `PCM Playback Volume` -60..0 dB、`PCM Playback Switch` off/on
    写回正常（测试时短暂静音后已恢复 on）。
  - WF-1000XM4 / LDAC 96k/24 990：重连后 `tx≈187–188 包/s`、`push_drops=0`、`send_fails=0`、
    `nocp_pkts==nocp_evt==can_evt`、`slot_ready≈0–2`，steady `sram_free≈181.7 KiB`、
    `sram_largest=116,736 B`、`slot_arena=49,152 B`；期间将槽位 3 TX 从固定 4 dBm 改为
    `auto`（更利于 LDAC 990 余量）。
  - LHDC 编解码/队列/发送泵回滚到 v1.0.8 基线：128 包（约 640 ms）、PSRAM 共享包池
    91,136 B、恢复 startup resync/trim；本轮预缓冲/KICK/auto 回退 500/内部 RAM 优先阈值
    移除。回滚后上板重连正常：`sram_free=155,575 B`、`sram_largest=90,112 B`（约 88 KiB）、
    `slot_arena=46,080 B`、`ps_used=115,940 B`。
  - 回归记录：LDAC 曾因本轮对 `codec_ldac.c` 的唤醒/原子改造出现 147–155 包/s、持续
    `SLOT_DROP`；回退该文件到基线轮询实现后恢复正常。其余编码器与 ASRC 活跃路径、
    24-bit alt、HIL 脚本（需独占产品 CDC 口）仍待补测。
  - MIRAGE / LHDC 96k/24 1000（槽位 2）：重连后实测 `tx=200 包/s`、`pktq=1`、
    `push_drops=0`、`send_fails=0`、`nocp==can_evt==tx`、`slot_ready=0`、CPU1≈56–65%；
    曾观察到 air 完成率降到约 193 包/s 时发送队列填满并连续 `SLOT_DROP`。已将 startup
    resync 清空积压包后的编码时间戳/序号回退到最后已发送包之后并新增 `LHDC_RESYNC` trace；
    新增 4 包（约 20 ms）流开始预缓冲与包空->非空即时 KICK 发送；在 200–209 包/s 窗口
    `pktq≈8–13`、`push_drops=0`。
  - AFH 对比（同一 MIRAGE/96k/24 1000）：`afh all` 三个 1 s 窗口 `tx=190/209/203`、
    `push_drops=0`、`pktq=13/8/10`；`afh set 0000000000ffffffff7f`（仅允许信道 40–78，
    39 个信道）后 `tx=178/194/193`、`pktq=25/43/49`（更差），已恢复 `afh all`；
    结论是该环境不宜缩减 AFH 信道图。
  - **LHDC 回滚记录**：回滚前曾实现 auto 回退 500 与不跳音 resync，但按用户要求 LHDC
    已整体回滚到 v1.0.8 基线，上述行为撤销；其他模块（包型选择、ASRC、UAC2、句柄/锁/
    原子修正、包池孤儿回收）保留最新。
  - **LDAC/LHDC 包型选择实测**：WebUI `/api/action` 对 `lhdc_pkt` 2dh5/3dh5/auto 往返成功，
    LHDC 实时下发 `PKT_TYPE` 掩码 0x230E/0x130E；MIRAGE 对 2-DH5 命令 status=0，对
    3-DH5 返回 status=0x1A Unsupported Remote Feature（耳机不支持 EDR3/3-DH5）。槽位 3
    （WF-1000XM4）`ldac_pkt` 2dh5/3dh5/auto 读写往返成功，LDAC 实链 2-DH5/3-DH5 切换待连接验证。
    槽位 2 显式 1000 档当前链路 tx≈176–187 包/s、`pktq` 31–32、持续丢样；切回 auto 才回退。

## 5. 当前变更后必须复测的清单

1. **LHDC 96k/24 连接/恢复**：2026-12-15 已用 MIRAGE 完成（auto 协商 96k/24 900，
   `slot_arena=46,080 B`，`LHDC init stack HWM`/任务栈余量正常，无 panic/堆损坏）。
2. **LHDC 96k/24 全码率/长时长**：2026-12-15 已完成 96k/24 六档热切、44.1/48k 16/24 组合、
   96k/24 900/1000 各 50 s 多音/12 s 单音、10 s 暂停恢复、192k 拒绝与 legacy NVS code4
   实测迁移；>1 h 长播与 MIRAGE 实际听感/弱信号仍可后续补测。
3. **LDAC 暂停/发送失败**：已做 96k/24 990 活跃播放、热切 330/660/990 与 Pause→Start
   （`push_drops=0`、`send_fails=0`）；发送失败重试路径仅在 ACL 忙时触发，建议后续用
   弱信号/距离测试做故障注入确认。
4. **AAC/AAC-ELD 重连与并发 `metrics`**：2026-12-15 已用 AirPods Pro 完成
   AAC-ELD→AAC-LC→SBC→AAC-ELD 四次重连、并发 `metrics`/`tasks`/trace 轮询、主机
   48k/24 与 44.1k/16 切换及 10 s 暂停恢复，计数无丢样/失败；60 s 暂停、听感确认与
   ACL 忙时发送失败重试仍需补测。
5. **USB 16/24-bit alt 切换**：24-bit 编码收到 16-bit 主机 PCM 时确认位深扩展兜底出声；
   采样率不匹配时确认重同步/重连行为。
6. **内存/调度回归**：`tasks`、`metrics`、`MEM2` 检查 CPU1 余量、`sram_largest` 和
   `btstack`/`asrc`/编码任务栈 HWM 日志；确认 ASRC 3 KiB 栈在活跃 44.1/48k 重采样下余量；
   验证 96k/24 1000 常态长播稳定性（MIRAGE 恢复供电后），以及 VHCI 发送快速失败不会在
   ACL 忙时破坏 BTstack 状态机；确认静态 DRAM 69,660 B 与旧 NVS 兼容（2026-12-16 修订后数字）。
7. **工具回归**：WebUI/TUI 的端口发现、重连、槽位/编码切换、trace 导出、`tasks` 命令。
