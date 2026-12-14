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
├── tools/           WebUI、TUI、环境脚本、hw_detect、target_switch、udev
├── config/          hw_profile.json（本机生成，忽略）
└── TODO.md          副机/设计笔记（个人笔记）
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

当前统一布局（`bt_core_mode.c` 只保留统一布局，旧的 normal/lhdc-high 名称仅兼容解析）：

| 核心 | 任务 | 优先级 | 说明 |
|---|---|---|---|
| CPU0 | `usb` | 7 | TinyUSB `tud_task_ext`、CDC 排空、HID 媒体键；USB 等时 RX 中断也在此核 |
| CPU0 | `console` | 3 | CDC 行命令解析，20 ms 轮询 RX 环 |
| CPU0 | `settings` | 2 | 设置防抖提交、音量防抖 NVS 提交、CPU 统计 |
| CPU0 | `status_led` | 2 | WS2812 周期刷新 |
| CPU1 | `btstack` | 10（16 KiB 栈） | BTstack run loop、AVDTP/A2DP/AVRCP；承载 LHDC Rust 句柄初始化（大块 Context 已 Box 到堆） |
| CPU1 | Controller 任务 + 控制器中断 | 控制器默认优先级 | `CONFIG_BT_CTRL_PINNED_TO_CORE_CHOICE_1=y` 且 `bt_cfg.btdm.task_run_cpu=1` |
| CPU1 | `sbc_enc` / `aac_enc` / `eld_enc` / `ldac_enc` / `lhdc_enc` | 6 | 各编码器独立任务；栈分别为 8/20/16/4/16 KiB |
| CPU1 | `lhdc_bench` | 5 | 控制台诊断任务，32 KiB 栈，仅 `lhdcbench` 命令临时创建 |

说明：

- USB High-Speed 音频 RX 完成回调 `tud_audio_rx_done_isr()` 实际在 USB ISR 上下文执行
  （TinyUSB 在 DCD ISR 中直接调用 `audiod_xfer_isr`），因此该路径只做原始数据拷贝、
  必要的 16-bit 重采样/位深扩展和 slot 入队，不调用可能阻塞的 API。
- 编码任务与 BTstack、Controller 同在 CPU1，高码率 LHDC 96k/24 下 CPU1 负载仍较明显；
  音频实时路径不应再往 CPU1 添加周期任务。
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

- `.dram0.bss`：52,136 B；`.dram0.data`：14,416 B；`.iram0.text`：110,294 B；
  `.iram1.lhdc`（链接时并入 `.iram0.text`）：15,232 B；静态 DRAM 合计 66,552 B
  （优化前为 132,040 B，减少 65,488 B / 约 64 KiB）。`usbpods_s31.bin` 0x155550。
- PCM slot 池已改为内部 heap 动态分配（`AAC-ELD` 约 11.5 KiB、`LHDC` 最大 46,080 B、
  `AAC-LC` 最大 64 KiB），不再占用 64 KiB 静态 BSS；ACL 断开后释放。
- `xIsrStack` 8 KiB；`hci_ringbuffer_storage` 约 5 KiB。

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
- **编码包共享池（11,392 B）**：`codec_pkt_pool.c` 首次使用时优先从 PSRAM 分配，五个
  codec 互斥借用；owner 校验 + release 清理所有失败路径。
- **AAC-ELD 关闭 SBR 模块**：`aacEncOpen(0x01, ...)` 省掉未使用的工作区，init 后读回
  `AACENC_SBR_MODE` 校验为 0。
- **任务栈**：`btstack` 16384、`ldac_enc` 4096、`status_led` 2048、`eld_enc` 16384、
  `sbc_enc` 8192、`aac_enc` 20480、`lhdc_enc` 16384；USB/console/settings 各 4096。
  编码任务栈都在内部 RAM 动态分配，切换 codec 时释放/重建；任务退休/释放前会打印
  `stack HWM` 日志（LHDC 句柄初始化也在连接时打印当前任务 HWM）。
- **LHDC workspace 上限收敛到 96k**：`Parameters::new()` 的 `Context::new` 上限从
  192k 降至 96k，`MAX_ENC_FRAME_SAMPLE` 960→480；workspace boxed heap 约 85.3→42.6 KiB +
  `input_cbuf/enc_in_buf/enc_out_buf` 23.0→11.5 KiB（总 heap payload 约 111.5→58.6 KiB，
  其中约 35 KiB 内部 RAM eligible、约 19.2 KiB 仍在 PSRAM）；`LHDC_MAX_FRAME_SAMPLES`
  与 192k-only 表/分支一并移除，初始化三角函数/零填约减半。
- **LHDC IRAM 集合**：以下 9 个热函数仍标注 `.iram1.lhdc`（链接后该段 15,232 B；较
  192k 版 15,856 B 缩小 624 B，函数集合不变）：`lhdc_enc_top`、`lhdc_enc_freq_shift`、
  `lhdc_enc_lossy_frequency_operation`、`lhdc_enc_nbyte_esti`、`kf_bfly5`、
  `lhdcv5_enc_ffi_encode`、`lhdcv5_encoder_encode`、`lhdcv5_encoder_deinterleave24`、
  `lhdcv5_encoder_deinterleave16`（两个 deinterleave 被内联进 `lhdcv5_encoder_encode`）。
  其余冷路径在 flash；96k/24 全码率已通过实测，192k/24 已移除。

不建议在未测量高水位前继续缩减栈；动态 PCM slot 缓冲（最多 64 KiB）不建议搬到 PSRAM，
因为 USB ISR 会在持有 `s_slot_mux` 时写入它，外部 RAM 不适合放进短自旋锁/ISR 关键路径。
当前实现已把无连接/低需求 codec 下的占用释放出来（AAC-ELD 活跃时仅占 11,520 B，断开归零）。

## 5. 并发、锁与生命周期规则

- **FDK 句柄（AAC-LC / AAC-ELD 共用 `handleAAC`）**：统一使用 `codec_fdk_lock()` 互斥，
  初始化在 `app_init()` 中完成；配置、编码、`live_kbps`、`release` 全部遵守同一把锁。
  `aac_stop_task()`/`aaceld_stop_task()` 持锁删除编码任务，避免删除正持有互斥锁的任务。
- **LHDC**：`s_lhdc_lock` 在 `app_init()` 提前创建，保护 `handleLHDC`、帧长/位深配置和
  编码任务生命周期（`live_kbps` 使用锁的局部快照）。任务在
  锁内执行 `pop slot -> encode -> release slot -> 发布 packet`，配置/释放持锁后再删除
  任务；`live_kbps` 在锁内重新判空 handle。重配/媒体打开时重建或重配 encoder 前会先
  退休旧任务；media channel 建立后按协商 MTU 重配 wrapper（`codec_lhdc_on_media_open`）。
  包队列 payload 在锁外写好后一次性发布索引，spinlock 内不拷贝 PSRAM。
- **LDAC**：`s_ldac_lock` 同样在 `app_init()` 提前创建并覆盖 handle、slot 生命周期和包
  构建/发布；消费端
  `ldac_pkt_peek/consume` 和 `ldac_flush_build` 把 payload 拷贝放在 spinlock 外。
  `.flush` 在 SUSPEND/START 时清预编码包；发送失败用 20 次/2 ms 重试而不是直接丢包
  推进时间戳。
- **SBC/AAC/AAC-ELD**：编码任务均在对应锁内取/还 slot；AAC/AAC-ELD 发送失败同样有
  20 次/2 ms 重试，避免 ACL 满时推进时间戳丢包。包队列采用单生产者/单消费者发布：
  payload 在 spinlock 外写入队头槽位，再在短临界区内发布 head/count。任务创建失败走
  同步 fallback 时释放共享包池；ELD 任务创建失败不再打开 A2DP 流并清理句柄/包池。
- **PCM slot**：所有 slot 状态只在 `s_slot_mux` 下修改。`audio_slot_request_flush()` 不
  回收 LEASED slot；`audio_slot_release()` 仅接受合法且处于 LEASED 的索引，防止重复入队。
- **设置/服务**：`settings_load/saved_phone` 统一走 `settings_lock()`；`pair_slots` 的
  校验与修改在 `s_mutex` 内，音频配置/能力表的 NVS 写入改为 RAM dirty 标记 + 300 ms
  防抖（`pair_slots_tick/flush`）；音量 NVS 同样在 settings 任务 300 ms 防抖提交
  （`bt_volume_tick/flush`，NVS 写入由 `s_nvs_lock` 串行化），`reboot` 前统一 flush。
  settings 任务每 50 ms 轮询三者；console 连续输入满批或累计多批碎片后让出 1 tick，
  避免 CPU0 低优先级任务饥饿。`tx_power` 的配置/NVS 有独立 mutex，控制器应用在锁外
  按 generation 重试；`factory` 通过 RTC_NOINIT 标记在下一次启动、`nvs_flash_init()`
  之前擦 NVS，避免与运行中的 NVS 写入竞争；`mode`/`reboot` 都在重启前 flush 三个防抖存储。
- **HCI VHCI**：RX 环检查 `len + 2` 空间并校验读写长度/帧边界，损坏帧 reset ring；
  环满导致 ACL 包被丢弃时，会通过 main-thread callback 发
  `Host_Number_of_Completed_Packets` 归还控制器 ACL credit，防止流控卡死。
  发送在 `esp_vhci_host_check_send_available()` 为假时立即返回 -1（由上层按发送失败
  处理），不再在 BTstack 任务里 `vTaskDelay` 阻塞最长 100 ms。
- **连接池守卫**：`s_connect_pending` 覆盖 Create Connection 在途期间（含 Command
  Status error 与直接 inquiry 路径），切换槽位时取消旧 page 并等待最新目标，避免单
  HCI 连接池被占满返回 `0x56`。
- **设备时间线**：Apple AAC-ELD 按实测/参考工程保持 1 kHz 毫秒 RTP 时间戳与 START
  重置语义，不要改成标准 AAC 的 48 kHz 采样计数（会让 AirPods 静音）。

## 6. 与其他文档的关系

- 开发环境和工具配置：[development.md](development.md)
- 方屏硬件与引脚：[companion-board-plan.md](companion-board-plan.md)、[pinout.html](pinout.html)
- 测试矩阵与历史实测：[testing/headsets.md](testing/headsets.md)
- 代码审查与待办：[review.md](review.md)、[roadmap.md](roadmap.md)
