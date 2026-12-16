# 目录、构建与运行架构

## 1. 目录结构

```text
CMakeLists.txt, sdkconfig*, partitions.csv, dependencies.lock   根目录 ESP-IDF 工程
main/                                                           IDF main 组件薄壳（CMake/Kconfig/manifest）
user/
├── main/            应用入口（user/main/app_main.cpp、app/app.cpp、board/board_init.cpp）
├── components/      BTstack / FDK-AAC / LDAC / LHDC 的 IDF 包装组件
├── src/
│   ├── bsp/         状态灯（WS2812/RMT）
│   ├── service/     日志、模式、设置、系统/内存/CPU 统计、audio_trace
│   ├── device/      A2DP/BTstack 引擎、codec、UAC2、CDC、HCI VHCI
│   ├── usbpods_console/  CDC 行命令控制台
│   ├── tasks/       FreeRTOS 任务体
│   └── algorithm/   未参与构建的 legacy 44.1k→48k 重采样源码
├── third_party/     BTstack/FDK-AAC/ldacBT 子模块，lhdcv5 Rust 移植
├── docs/            本目录
├── tools/           WebUI、TUI、环境脚本、hw_detect、target_switch、udev、主机单测
└── config/          hw_profile.json（本机生成，忽略）
```

仓库根目录就是 ESP-IDF 工程根，VS Code ESP-IDF 扩展和 `idf.py` 都直接打开仓库根。
`main/CMakeLists.txt` 只是薄壳，注册 `user/main/` 下的源文件，原因是 ESP-IDF 固定要求
`<project>/main` 作为项目入口组件。

`user/src` 各子目录与 `user/components/*` 都是 IDF 组件；`user/src/algorithm` 没有
`CMakeLists.txt`，不参与构建。`user/third_party/btstack`、`fdk-aac`、`ldacBT` 是 git
submodule；`user/third_party/lhdcv5` 是 no_std + 自有分配器/FFI 的 S31 移植，直接入库。

## 2. 构建

```sh
git submodule update --init --recursive
rustup target add riscv32imafc-unknown-none-elf
cp user/tools/env/env_idf.example.sh user/tools/env/env_idf.sh   # 首次；按需修改 IDF_PATH
. user/tools/env/env_idf.sh
idf.py build
```

- Rust 目标为 `riscv32imafc-unknown-none-elf`，由 `user/components/lhdc/CMakeLists.txt`
  调用 `cargo build --release --lib` 生成 `liblhdcv5.a`，再链接进固件。
- `.clangd` 由 `python3 user/tools/env/gen_clangd.py` 按本机工具链生成，不入库。
- `sdkconfig.defaults.esp32s31` 会追加在 `sdkconfig.defaults` 之后加载；本机
  `hw_profile.json` 影响 Flash 容量。变更 defaults 后旧 `sdkconfig` 会自动重建。
- `cmake/verify_locked_config.cmake` 在每次配置/构建时锁定 `esp32s31`、16/32 MB Flash、
  PSRAM、BT Controller/BR-EDR、分区表等关键配置。

## 3. 双核与任务布局

- **芯片温度**：`service/system/chip_temp.c` 使用 ESP-IDF `esp_driver_tsens`（S31 支持，
  20..100 °C 档，误差 <2 °C），安装/使能/1 Hz 读取都在 CPU0 的 `settings` 任务中完成；
  `metrics` 输出 `temp_c`，WebUI 概览/关键指标和普通视图页脚显示芯片温度。
  新增静态占用约 32 B DRAM，不占 CPU1 实时路径。

当前统一布局（`bt_core_mode.c` 只保留统一布局，旧的 normal/lhdc-high 名称仅兼容解析）：

| 核心 | 任务 | 优先级 | 说明 |
|---|---|---|---|
| CPU0 | `usb` | 7 | TinyUSB `tud_task_ext`、CDC 排空、HID 媒体键；USB 等时 RX 中断也在此核 |
| CPU0 | `console` | 3 | CDC 行命令解析，20 ms 轮询 RX 环 |
| CPU0 | `settings` | 2 | 设置/槽位/TX 功率/音量防抖 NVS 提交、CPU 统计、芯片温度采样（`chip_temp`，约 1 Hz） |
| CPU0 | `status_led` | 2 | WS2812 低亮度快速连续彩虹渐变（红→橙→黄→绿→青→蓝→紫，约 3 s 一圈，10 ms 刷新，峰值亮度 10/255） |
| CPU1 | `btstack` | 10（16 KiB 栈） | BTstack run loop、AVDTP/A2DP/AVRCP；承载 LHDC Rust 句柄初始化（大块 Context 已 Box 到堆） |
| CPU1 | Controller 任务 + 控制器中断 | 控制器默认优先级 | `CONFIG_BT_CTRL_PINNED_TO_CORE_CHOICE_1=y` 且 `bt_cfg.btdm.task_run_cpu=1` |
| CPU1 | `sbc_enc` / `aac_enc` / `eld_enc` / `ldac_enc` / `lhdc_enc` | 6 | 各编码器独立任务；栈分别为 8/16/16/4/16 KiB（SBC/AAC/AAC-ELD/LHDC 事件唤醒 + 5–10 ms 兜底；LDAC 保留原轮询；`lhdc_enc` 热路径全量 IRAM） |
| CPU1 | `asrc` | 8 | S31 硬件 ASRC（16-bit 重采样）；3 KiB 栈，输入环 1024 帧立体声 16-bit（4 KiB 内部 heap） |
| CPU1 | `lhdc_bench` | 5 | 控制台诊断任务，32 KiB 栈，仅 `lhdcbench` 命令临时创建 |

说明：

- USB High-Speed 音频 RX 完成回调 `tud_audio_rx_done_isr()` 实际在 USB ISR 上下文执行
  （TinyUSB 在 DCD ISR 中直接调用 `audiod_xfer_isr`），因此该路径只做原始数据拷贝、
  位深扩展和 slot 入队；16-bit 编码的硬件 ASRC 路径只把 PCM 非阻塞写入内部环并唤醒
  `asrc` 任务（不调用会阻塞等待 DMA 的 `esp_asrc_process()`），不调用可能阻塞的 API。
- SBC/AAC/AAC-ELD/LDAC/LHDC 编码任务与 BTstack、Controller、硬件 ASRC 都在 CPU1；
  CPU0 只跑 USB/控制台/设置/状态灯。LHDC 96k/24 1000 在 CPU1 上通过全量热路径 IRAM
  （`.iram1.lhdc` 约 24.6 KiB）、事件唤醒（10 ms 兜底，替代 1 ms 轮询）与 128 包（约 640 ms）PSRAM 队列
  降低对 Controller/BTstack 的调度与取指干扰；音频实时路径不应再往 CPU1 添加周期任务。
- `btstack` 保持 16 KiB 栈。此前 LHDC Rust FFI 的 `Context/Parameters` 按值构造，
  `lhdcv5BT_get_handle()` 峰值栈深超过 23 KiB；现已把 `enc::Context` 中的大块
  `ebuffer`、`encoded_data_ch0/ch1` 改为 `Box` 堆分配并调整访问方式。ELF 反汇编确认
  初始化链主栈帧合计约 6.6 KiB：`lhdcv5_enc_ffi_get_handle` 832 B + `Parameters::new`
  592 B + `Context::new` 4,096 B（仍含 `fdata_all_buffer_struct` 及两个 171×u32 数组
  的临时构造）+ `fdata_all_buffer_struct::new` 928 B + 下层约 128 B；加上分配器和
  BTstack 调用层后仍在 16 KiB 内，但不要在未看 `LHDC init stack HWM` 前继续缩栈。
  不要把这三个字段改回内联数组，否则会回到 23 KiB 以上。

## 4. 内存与 RAM 收紧

当前构建产物（`build/usbpods_s31.elf`）静态段参考：

- `.dram0.bss`：53,512 B；`.dram0.data`：16,148 B；DIRAM `.text`（含 IRAM 与
  `.iram1.lhdc`）：120,412 B；静态 DRAM 合计 69,660 B（较 192k 版减少约 62 KiB）。
  `usbpods_s31.bin` 0x165140（1,462,592 B；较 v1.0.8 的 0x163770 增加约 6.5 KiB，
  主要来自本轮并发/唤醒、包型选择与静态检查）。
- PCM slot 池已改为内部 heap 动态分配（`AAC-ELD` 约 11.5 KiB、`LHDC` 最大 46,080 B、
  `AAC-LC` 最大 64 KiB），不再占用 64 KiB 静态 BSS；ACL 断开后释放。
- `xIsrStack` 总计 8 KiB（双核各 4 KiB，`CONFIG_FREERTOS_ISR_STACKSIZE=4096`）；`hci_ringbuffer_storage` 约 6 KiB（0x1838）。

已经落地的内部 RAM 收紧：

- **PCM slot 池（动态内部 heap，上限 64 KiB）**：`a2dp_slots.c` 用固定状态数组
  （FREE/FILLING/READY/LEASED，最多 64 slot）管理，缓冲区按当前 codec 的
  `samples×2×bytes×slot_count` 从内部 heap 申请（AAC-ELD 6×480×4=11,520 B、SBC 8,192 B、
  LDAC 32/48 KiB、AAC-LC 64 KiB、LHDC 30–46 KiB），ACL 断开时 `audio_slot_queue_release()`
  释放；heap 分配/释放在 `s_slot_mux` 临界区外，锁内只交换指针，USB ISR 访问的仍是
  内部 SRAM，实时拷贝路径不变。`audio_slot_queue_configure_*` 返回 bool，分配失败会让
  codec 配置中止而不是静默开流。
- **CDC TX/RX 环（4 KiB + 1 KiB）**：`usb_serial.c` 启动时优先分配到 PSRAM，失败
  回退内部 RAM；只在任务上下文访问，不走 ISR/DMA。环由 FreeRTOS mutex 保护
  （`s_txr_lock` / `s_rxr_lock`），不用自旋锁，避免在关中断期间访问 PSRAM 拉长
  USB/音频中断延迟；`usb_serial_task()` 在锁内只把 128 B 拷到内部栈缓冲，
  `tud_cdc_write()` 在锁外执行。
- **编码包共享池（91,136 B）**：`codec_pkt_pool.c` 首次使用时优先从 PSRAM 分配，五个
  codec 互斥借用（最大为 LHDC 128 包 × 712 B）；owner 校验 + release 清理所有失败路径。
  内部 RAM 不增加，LHDC 发送侧获得约 640 ms 的重传/调度抖动上限（v1.0.8 基线）。
- **AAC-ELD 关闭 SBR 模块**：`aacEncOpen(0x01, ...)` 省掉未使用的工作区，init 后读回
  `AACENC_SBR_MODE` 校验为 0。
- **任务栈**：`btstack` 16384、`ldac_enc` 4096、`status_led` 2048、`eld_enc` 16384、
  `sbc_enc` 8192、`aac_enc` 16384、`lhdc_enc` 16384、`asrc` 3072；USB/console/settings
  各 4096（ASRC 3 KiB 栈依据活跃 44.1k/24 阶段实测 HWM 余量约 3 KiB 配置，复测可看 `tasks`）。
  编码任务栈都在内部 RAM 动态分配，切换 codec 时释放/重建；任务退休/释放前会打印
  `stack HWM` 日志（LHDC 句柄初始化也在连接时打印当前任务 HWM）。
- **LHDC workspace 上限收敛到 96k**：`Parameters::new()` 的 `Context::new` 上限从
  192k 降至 96k，`MAX_ENC_FRAME_SAMPLE` 960→480；workspace boxed heap 约 85.3→42.6 KiB +
  `input_cbuf/enc_in_buf/enc_out_buf` 23.0→11.5 KiB（总 heap payload 约 111.5→58.6 KiB）。
  最大单块 `fdata_q_quant_bit_num` 为 4801×i32=19,204 B；LHDC 回滚后已移除
  `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=19456`，恢复 IDF 默认 16,384，该块回到 PSRAM，
  LHDC 活跃时内部最大连续块恢复约 88 KiB（90,112 B）；`LHDC_MAX_FRAME_SAMPLES`
  与 192k-only 表/分支一并移除，初始化三角函数/零填约减半。
- **LHDC IRAM 集合**：`.iram1.lhdc` 已扩展到编码/FFT/算术编码/环形缓冲/输出位流等
  完整每帧热路径（Rust 段 0x5f92≈24,466 B + C 包装 0x72 B，共约 24,580 B）；
  热常量表（`JUMP_TABLE`、`LOG_2_TABLE`、`POWER_OF_TWO_TABLE`、`LOG2_256_TABLE`、
  `FREQUENCY_OFFSET_*`、`SCRAMBLE_ORDER` 等约 1.6 KiB）放入内部 DRAM `.dram1.lhdc`，
  避免编码器每帧读 flash rodata 与 BTstack/Controller 争用；包含
  `lhdcv5BT_encode`、`lhdcv5_enc_ffi_encode`、`lhdcv5_encoder_encode`、
  `lhdcv5_encoder_deinterleave16/24`、`lhdc_enc_encode`、`enc_process_header`、
  `lhdc_enc_top`、`lhdc_enc_freq_shift`、`lhdc_enc_lossy_frequency_operation`、
  `lhdc_enc_lossy_freq_process/freq_level`、`lhdc_enc_lossy_nbyte_estimation/out`、
  `lhdc_enc_nbyte_esti`、Kiss FFT 蝶形/`lhdc_fft`、`arith` 算术编码、`CircularBuffer`
  与 `BitOutputter` 等；其余初始化/冷路径在 flash。96k/24 全码率已通过历史实测，
  192k/24 已移除；`lhdcbench 96000 24 7` 200 帧 385,548 us。

- **硬件 ASRC（`device/bt/usbpods_asrc.c`）**：仅 16-bit codec 且硬件支持组合
  （8/16/24/32/44.1/48k → 44.1/48k）启用；88.2/96k 仍走原软件线性插值。使用
  `espressif/esp_asrc` 的 `HW_ONLY` 模式，输入环 1024 帧（4 KiB 内部 heap，SPSC 单调帧
  索引，PCM 拷贝在锁外，环满时丢新帧）+ `asrc`（CPU1）任务 3 KiB 栈；常用 chunk 240 帧
  （5 ms@48k）。硬件打开/处理失败会把 `supported()` 置假并每 2 s 重试，期间自动回退
  软件重采样；flush/改率通过 generation 使在途批量拷贝失效，任务输出入槽与
  `usbpods_asrc_flush()` 仍通过 `s_publish_mux` 短临界区串行。注意 ESP-IDF 6.1.1 本身
  只有 ASRC 寄存器 HAL 和 GDMA adapter，实际驱动/通道管理来自组件管理器依赖
  `espressif/esp_asrc` 1.2.0（会连带 `esp_audio_effects`/`gmf_fft` 进镜像）。

不建议在未测量高水位前继续缩减栈；动态 PCM slot 缓冲（最多 64 KiB）不建议搬到 PSRAM，
因为 USB ISR 会在持有 `s_slot_mux` 时写入它，外部 RAM 不适合放进短自旋锁/ISR 关键路径。
当前实现已把无连接/低需求 codec 下的占用释放出来（AAC-ELD 活跃时仅占 11,520 B，断开归零）。

## 5. 并发、锁与生命周期规则

- **FDK 句柄（AAC-LC / AAC-ELD 共用 `handleAAC`）**：统一使用 `codec_fdk_lock()` 互斥，
  初始化在 `app_init()` 中完成；配置、编码、`live_kbps`、`release` 全部遵守同一把锁。
  `aac_stop_task()`/`aaceld_stop_task()` 持锁删除编码任务，避免删除正持有互斥锁的任务。
- **LHDC**：`s_lhdc_lock` 在 `app_init()` 提前创建，保护 `handleLHDC`、帧长/位深配置和
  编码任务生命周期。任务在锁内执行 `pop slot -> encode -> release slot -> 发布 packet`，
  配置/释放持锁后再删除任务。`codec_lhdc_live_kbps()` 返回由配置/重配/切码率路径更新
  的 `s_live_kbps` 快照，BTstack 包型选择和 console 查询不再取编码锁（避免等待正在
  编码的 1–3 ms 临界区）。重配/媒体打开时重建或重配 encoder 前会先退休旧任务；
  media channel 建立后按协商 MTU 重配 wrapper（`codec_lhdc_on_media_open`）。
  包队列 payload 在锁外写好后一次性发布索引，spinlock 内不拷贝 PSRAM；队列 128 包（约 640 ms 上限，v1.0.8 基线）。
- **LDAC**：`s_ldac_lock` 同样在 `app_init()` 提前创建并覆盖 handle、slot 生命周期和包
  构建/发布；消费端
  `ldac_pkt_peek/consume` 和 `ldac_flush_build` 把 payload 拷贝放在 spinlock 外。
  `.flush` 在 SUSPEND/START 时清预编码包；发送失败用 20 次/2 ms 重试而不是直接丢包
  推进时间戳。
- **SBC/AAC/AAC-ELD**：编码任务均在对应锁内取/还 slot；AAC/AAC-ELD 发送失败同样有
  20 次/2 ms 重试，避免 ACL 满时推进时间戳丢包。包队列采用单生产者/单消费者发布：
  payload 在 spinlock 外写入队头槽位，再在短临界区内发布 head/count。任务创建失败走
  同步 fallback 时释放共享包池；ELD 任务创建失败不再打开 A2DP 流并清理句柄/包池。
- **编码任务唤醒**：`codec_wake.c` 的 `a2dp_slot_committed_hook()` 按当前 codec 分发到
  `codec_sbc/aac/aaceld/lhdc_wake()`，通过 `codec_wake_task()` 在 mux 保护下读取任务
  句柄并 notify（ISR/任务上下文安全）；任务退休先清句柄再 `vTaskDelete`。SBC/AAC/AAC-ELD/
  LHDC 改为 `ulTaskNotifyTake` 事件等待并保留 5–10 ms 兜底，包队列 pop（consume）也会
  唤醒。LDAC 在实测中出现 96k/24 990 吞吐从约 188 包/s 掉到 147–155 包/s 的回归，已
  保留原 `codec_ldac.c` 的 1/5 ms 轮询实现（不接入事件唤醒），重测恢复 187–188 包/s、
  `push_drops=0`。
- **PCM slot**：所有 slot 状态只在 `s_slot_mux` 下修改，统一使用
  `portENTER_CRITICAL_SAFE`（任务/USB ISR 共用）；`media_tracker` 重置移到自旋锁外以缩短
  临界区；`audio_slot_request_flush()` 不回收 LEASED slot；`audio_slot_release()` 仅接受
  合法且处于 LEASED 的索引，防止重复入队。
- **设置/服务**：`settings_load/saved_phone` 统一走 `settings_lock()`；所有 NVS
  `nvs_set_blob/nvs_commit` 都在锁外执行：`settings_flush()`、`pair_slots` 的
  `pair_slots_save_pending()`、`tx_power_flush()` 先在锁内复制快照/清脏标记，再释放锁写
  flash，写成功按 generation 清 dirty、写失败重新标脏；槽位表/能力/音频配置与 TX 功率
  都采用 RAM dirty 标记 + 300 ms 防抖（`settings_task` 每 50 ms 调
  `settings_tick/bt_volume_tick/pair_slots_tick/tx_power_tick`），`reboot`/`mode` 前统一
  flush。BTstack 热路径（`pair_slots_cur/audio_get/caps_set`、`apply_slot_audio_cfg`）
  不再因 flash 写卡顿持锁；console 连续输入满批或累计多批碎片后让出 1 tick，避免 CPU0
  低优先级任务饥饿。`factory` 通过 RTC_NOINIT 标记在下一次启动、`nvs_flash_init()` 之前
  擦 NVS，避免与运行中的 NVS 写入竞争。
- **HCI VHCI**：连接句柄使用 `HCI_CON_HANDLE_INVALID (0xffff)` 表示无连接，不再把合法的
  0x0000 当作哨兵（传输层 dropped-credit 表按 count>0 判空，0 号句柄也归还 credit）；
  RX 环检查 `len + 2` 空间并校验读写长度/帧边界，损坏帧 reset ring；
  ACL 包写入前额外保留 4 个最大事件的空间（`MAX_NR_HOST_EVENT_PACKETS`×261 = 1044 B），环满时优先丢 ACL 而不是丢
  `Number_Of_Completed_Packets`/`Command_Complete` 事件；被丢 ACL 通过 main-thread
  callback 发 `Host_Number_of_Completed_Packets` 归还 credit，发送命令失败时保留剩余
  计数并用 10 ms 定时器重试，不会永久泄漏。发送在
  `esp_vhci_host_check_send_available()` 为假时立即返回 -1（由上层按发送失败处理），
  同时 BTstack `hci.c` 回滚 `num_packets_sent`，不再在 BTstack 任务里阻塞等待 100 ms。
- **发送路径/停滞防护**：所有主动断链/重拨/切槽前先 `audio_link_quiesce()`（停泵、
  清 ASRC/slot/预编码包）并 `cancel_link_timers()` 取消旧链路的一次性定时器；开机/
  连接完成时移除 stale boot/slot timer；`emit_state("idle")` 在 ACL 仍存活时抑制。
  `avdtp_source_stream_endpoint_request_can_send_now()` 必须先置请求标志再同步触发 L2CAP
  事件（否则事件会丢）并返回状态；`audio_pump` 增加 `codec_ready_to_send` 看门狗（100 ms
  无 TX 进展重新请求并 emit `SEND_FAIL` trace），START 请求统一走 `request_stream_start()`
  检查返回值并短定时重试。播放期间 `gap_connectable_control(0)` 关闭 page scan，stop 时恢复；
  slot 池溢出改为一次性 trim 到 75% 低水位，避免满队列时每 slot 持续丢样；LHDC 队列
  满/发送失败/编码超预算均写 `audio_trace`。
- **包池/包型/控制台/USB 音量**：`codec_pkt_pool` 记录 owner 时间戳，busy 获取会打印 owner
  与租期，链路释放后 `codec_pkt_pool_reclaim_orphan()` 回收遗漏的 owner；每槽位音频配置
  升级到 v5（v4 自动迁移），新增 `ldac_pkt`/`lhdc_pkt`（auto/2-DH5/3-DH5），BTstack
  在 START/首包/700 ms 补发及实时改码率/改配置时按槽位偏好选择 0x230E/0x130E，
  console `slotcfg` 与 WebUI 均可修改；`console pkt`
  只接受 0x230E/0x130E/0x030E/0xCC18 等已知安全掩码，包型函数按实际语义重命名为
  `set_2dh5_only`/`set_3dh5_only`；UAC2 Feature Unit 公告 -60..0 dB，音量 0 与 MUTE
  在 PCM 回调中静音，两者刻度统一。
- **BTstack 错误路径**：`l2cap_send_prepared()` 早期错误释放预留 packet buffer；
  AVDTP 媒体发送缺 endpoint/CID 返回错误码；RTP sequence 仅在实际提交成功后递增；
  `avdtp_source_stream_send_media_payload_rtp()` 失败不推进时间戳（上层 2 ms 重试）。
- **连接池守卫**：`s_connect_pending` 覆盖 Create Connection 在途期间（含 Command
  Status error 与直接 inquiry 路径），切换槽位时取消旧 page 并等待最新目标，避免单
  HCI 连接池被占满返回 `0x56`。
- **设备时间线**：Apple AAC-ELD 按实测/参考工程保持 1 kHz 毫秒 RTP 时间戳与 START
  重置语义，不要改成标准 AAC 的 48 kHz 采样计数（会让 AirPods 静音）。

## 6. 与其他文档的关系

- 开发环境和工具配置：[development.md](development.md)
- 下一项目规划（本工程不实现）：[companion-board-plan.md](companion-board-plan.md)、[pinout.html](pinout.html)
- 测试矩阵与历史实测：[testing/headsets.md](testing/headsets.md)
- 代码审查与待办：[review.md](review.md)、[roadmap.md](roadmap.md)
