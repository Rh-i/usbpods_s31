# 全工程代码审查、修复与实测记录（2026-12-14 最终版）

审查范围：`user/main/`、`user/src/`、`user/components/`、`user/tools/`、根
`CMakeLists.txt`/`cmake/`/`main/`、`user/docs/`，以及第三方移植边界
（`user/third_party/lhdcv5` 的 FFI/内存/IRAM 与 Rust 栈帧）。本轮在真机上完成了当前
构建的 AAC-ELD 测试，并重新跑了一次全工程独立复审（4 个子系统、46 条候选缺陷逐条
对抗验证）；确认的问题已修复并重新构建烧录。LHDC/AAC-LC/SBC 的旧构建矩阵实测见第 4 节；
后续已按用户决定移除 LHDC 192k/24 与 USB 176.4/192k 主机能力（当前最高 96k/24），
该变更在无耳机条件下完成构建、Rust 单测和静态/可选 bench 验证。

## 1. 本轮已修复问题

### 致命 / 高优先级

1. **LHDC 句柄初始化压穿 16 KiB `btstack` 栈**
   - 原问题：Rust `Context/Parameters` 按值构造，`lhdcv5_enc_ffi_get_handle` 11,552 B +
     `Parameters::new` 11,296 B + 下层 928 B > 23 KiB。
   - 修复：`enc/context.rs` 把 `ebuffer`、`encoded_data_ch0/ch1` 改为 `Box` 堆分配并调整
     `enc/process.rs` 解引用。反汇编确认主构造链约 **6.6 KiB**（832 + 592 + `Context::new`
     4,096 临时构造 + 928 + 下层约 128 B），`btstack` 保持 16 KiB 栈；不改回内联数组。
2. **BT Controller 中断/配置与 CPU1 布局不一致**
   - `sdkconfig.defaults.esp32s31` 使用 `CONFIG_BT_CTRL_PINNED_TO_CORE_CHOICE_1=y`，
     `cmake/verify_locked_config.cmake` 锁定 `BT_CTRL_PINNED_TO_CORE=1`。
3. **AAC/AAC-ELD 共用 `handleAAC` 锁分裂及 FDK 删除任务竞态**
   - 统一 `codec_fdk_lock()` 保护配置/编码/`live_kbps`/释放；`aac_stop_task()`/
     `aaceld_stop_task()` 持锁 `vTaskDelete`，避免删除持有互斥锁的任务。
4. **LHDC/LDAC 句柄、任务、配置竞态**
   - `s_lhdc_lock`/`s_ldac_lock` 在 `app_init()` 提前创建（`codec_lhdc_lock_init`/
     `codec_ldac_lock_init`），`live_kbps` 使用锁的局部快照，避免 CPU0 控制台与锁初始化
     竞争；LHDC 配置/删除任务在锁内完成；LDAC 配置失败路径释放 handle/包池/任务；
     LHDC 96k/16 不再被配置接受（统一 `rate >= 96000 && bits == 16` 拒绝）。
5. **单 HCI 连接池切换竞态（真机实测发现）**
   - `s_connect_pending` 覆盖 Create Connection 在途状态；Command Status 错误（BTstack
     不产生 Connection Complete）会清标志并按 pending slot/boot 重试；inquiry 直接调用
     路径也设置该标志；切槽时发 `Create Connection Cancel` 并等最新目标，不再返回
     `0x56 BTSTACK_MEMORY_ALLOC_FAILED` 并卡住。修复前实测切槽会连续 3 次 0x56 后放弃，
     修复后切回约 4–6 s 成功。
6. **PCM slot 池状态机、flush 与动态缓冲失败处理**
   - 固定数组 `FREE/FILLING/READY/LEASED` 状态机，`s_slot_mux` 保护；`audio_slot_release`
     校验索引/状态；flush 保留 LEASED；`audio_slot_request_flush` 同时清 `codec_num_frames`。
   - **内部 RAM 优化**：移除 64 KiB 静态 `s_pcm_arena`，改为按当前 codec 的
     `stride×slot_count` 从内部 heap 分配（AAC-ELD 11,520 B、SBC 8,192 B、LDAC 32/48 KiB、
     AAC-LC 64 KiB、LHDC 30–63 KiB），ACL 断开 `audio_slot_queue_release()` 归零；分配在
     `s_slot_mux` 临界区外，锁内只交换指针；返回 bool，5 个 codec 在分配失败时中止配置并
     清理句柄/包池，不再静默开流。USB ISR 访问的仍是内部 SRAM，拷贝/实时性能不变。
     静态 DRAM 由 132,040 B 降至 66,608 B（-65,432 B）；AAC-ELD 活跃时 `MEM2`
     `slot_arena=11,520`、`sram_free≈214.8 KiB`（原约 161.7 KiB）、`sram_largest≈147 KiB`
     （原约 94.2 KiB）；断开后 `slot_arena=0`、free≈279 KiB。
7. **16-bit 重采样溢出 / 24-bit 与 16-bit 主机格式互通**
   - 64 位插值；缩小 ISR 局部缓冲；24-bit 编码收到 16-bit 同采样率 PCM 做 S16→S24 扩展；
     16-bit 编码收到 24-bit PCM 截成 S16；24-bit 编码采样率不匹配时新增
     `s_last_usb_pcm_ok_ms` 与 `s_last_usb_pcm_ms` 分离，泵在丢包期间继续发静音保活，
     并统一触发重同步/重连；UAC2 Clock Source 范围曾补 88.2/176.4 kHz，后在 192k 移除时收敛为 44.1/48/88.2/96k。
8. **AAC-ELD 批次超额丢编码 AU / AAC 同步 fallback 超 payload**
   - AAC-ELD：单个 AU 超出媒体 payload 时限频报警丢弃；批次内放不下时先发布已有包，
     再把当前 AU 放入新包，不再静默丢弃已编码数据；内循环增加 streaming 检查。
   - AAC `codec_fdk_fill`：检查 `codec_ready_to_send`，按 `aacinf.maxOutBufBytes` 与协商
     payload 预留空间，输出 size 严格限制在剩余预算，失败不错误累加帧数/信用。
9. **媒体 OPEN 重试计数被断开重置**
   - `s_open_retries` 不再在 `a2dp_source_connect_addr`/DISCONNECTION_COMPLETE 清零，只在
     用户显式槽位/配对连接和媒体打开成功时清零，恢复 3 次上限。
10. **VHCI RX 环与流控**
    - RX 环检查 `len+2` 空间/读写长度/帧边界，损坏帧 reset ring；发送不可用立即返回 -1；
      ring 溢出丢弃 ACL 包时通过 main-thread callback 发
      `Host_Number_of_Completed_Packets` 归还 controller ACL credit，避免 4 次丢弃耗尽
      流控；ring 满/短读均记录并保护。
11. **AAC/AAC-ELD 发送失败重试与内部包队列**
    - AAC/ELD 增加 20 次/2 ms 重试状态机；所有 codec PSRAM 包队列 payload 在 spinlock
      外写入/发布；LDAC `.flush`、media-open 重置暂存；LHDC/LDAC/AAC/ELD/SBC 发送重试
      不推进时间戳直到最终失败；LHDC bench 与流/其他 codec 互斥（`s_bench_active`）。
12. **AAC-ELD timestamp 为故意设计（复审确认不修改）**
    - 独立复审结合参考工程/历史抓包确认为硬件验证过的 Apple ELD 行为：1 kHz 毫秒时间戳、
      START 时清零（0,0,~30…）。改成标准 48 kHz 采样计数会让 AirPods 数秒静音，因此
      保留原实现并加注释说明；同理不复原审计候选中的“修复”。

### 中优先级 / 稳定性

13. **FDK/LHDC/LDAC 任务创建/锁生命周期、AAC/ELD 媒体队列**（见上）；SBC/ELD 内循环
    加 `check_is_streaming()`，SUSPEND 后不再把旧包写入已 flush 的队列。
14. **设置/NVS**
    - 音量 300 ms 防抖 + `s_nvs_lock` 串行化；重复值不写 NVS；失败恢复 dirty 时不覆盖
      新值。配对槽音频/能力表 300 ms 防抖（tick 持锁检查时间），设置/能力写失败置 dirty
      并返回失败；`settings_saved_add` 首个条目同 MAC/名字不变时不 mark_dirty；
      `apply_slot_audio_cfg` 无变化不 mark_dirty；`tx_power_set_auto/dbm` 值不变不写 NVS。
    - `tx_power.c` 增加互斥锁保护配置与 NVS 句柄；控制器 apply 在锁外按 generation 重试，
      避免 CPU0 console 与 CPU1 BTstack 并发；`settings` list 输出加锁快照；
      `pair_slots_set` 同 MAC 空名字保留旧名字；`pair_slots_set/clear` 返回综合写结果。
    - `factory` 不再在任务运行中擦 NVS，改为 RTC_NOINIT 标记，下次启动
      `nvs_flash_init()` 前擦除（避免防抖写/BTstack TLV 竞争），擦除失败记录错误；
      `reboot`/`mode` 输出排空后统一 flush 音量/配对槽/设置再重启。
15. **控制台**
    - 新增严格 `console_parse_int()`：拒绝空串、尾随空格/垃圾、溢出/越界；`txpower`
      先校验再转 int8；`vol`/`volpct`/`ldac`/`lhdc`/`slotcfg` 全部使用；`slotcfg` 要求
      slot 后有空格/行尾、codec 拒绝尾随垃圾；`rates` 组装成单行一次写入；`list` 在锁内
      拷贝 8 项快照再打印；未知命令只打印一次 `ERR unknown`；`lhdcbench` 严格解析
      rate/bits/index 并返回 OK/ERR（流活跃时拒绝）。
16. **USB CDC / HID**
    - CDC 环 mutex 化，锁内只拷 128 B，TinyUSB 写在锁外；HID 使用 `s_hid_mux`，新键不被
      旧发送清掉；USB PCM 回调在 `!s_streaming` 时只更新时间戳不生产 slot。
17. **WebUI**
    - 设备重连/重启清空 trace 缓存并忽略旧请求残余（`_trace_wait_begin`），按 seq 回退
      检测新 boot；GET 页面与 `POST /api/action` 令牌说明修正，`--listen` 非本机打印无
      访问控制警告；`_parse_state` 把原始 `vol` 0–127 正确转百分比；`_parse_metrics`
      在主机追平时重置自动切换重试计数；离线时串口相关 action 返回失败；显式 `--port`
      指向调试口被拒绝；`_clean_name` 按 UTF-8 ≤31 字节截断；质量预设优先当前编码；
      新增诊断页固件命令按钮（tasks/stats/btinfo/codec/store/slots/status）、主机日志
      面板与动态 PCM 池显示；内存页静态分类更新（不再把 64K 算作静态）；`khz()` 显示
      44.1k/88.2k；`host_format` 重试上限与复位逻辑可用。
18. **TUI**
    - `connect()` 设置 `link_state=idle` 并读取 `slotcfg`，离线重试先关闭旧 `SerialPort`，
      离线时不再发周期命令，断线清裸 `/dev/ttyACM*` 路径；`termios.error` 被捕获并关闭
      fd；显式调试口拒绝；`EVT STATE vol` 转百分比；UTF-8 改名截断；主机格式追平重置
      重试；节点缺失不修改全局 PipeWire 时钟；频率显示 44.1k/88.2k。
19. **构建/工具**
    - `verify_locked_config.cmake` 支持显式 `USBPODS_HW_PROFILE`（跳过旧 JSON 比较），
      损坏/缺 `flash_mb` 的 profile 报错，缺 profile 且配置非 16 MB 报错；CMake 始终
      监视 `sdkconfig.defaults.local`；`target_switch.py` 仅允许 esp32s31 并说明原因；
      `hw_detect.py` 校验 `.vscode` 端口存在性，Windows 使用 `Scripts/python.exe`；
      README/工具文档端口示例改为 Espressif 调试口 by-id/产品口 by-id，补充 44.1/88.2k
      与 WebUI 鉴权说明。
20. **旧注释/文档重写**
    - 更新 README、`user/README.md`、`docs/{README,layout,development,roadmap,review}.md`、
      `docs/testing/headsets.md`、WebUI/TUI README、源码中的栈/IRAM/锁/队列/NVS/端口/兼容
      注释；`docs/layout.md` 给出动态 PCM 池、静态段精确大小和最新锁规则。

## 2. 最终复审结果

- 独立复审覆盖 4 个子系统、46 条候选；所有 high/medium 项均已按上述修复或经证据判定
  为故意行为（仅 AAC-ELD 1 kHz timestamp 一项被推翻并保留）。复审同时发现并修复了本轮
  引入的几处问题：`s_connect_pending` 在 Command Status error 时卡死、动态 PCM 池分配
  失败静默开流、AAC-ELD 批次溢出丢 AU、`lhdcbench` 与流未互斥、TUI/WebUI 若干解析与
  重连问题等。
- 代码检查：移除 LHDC/USB 192k 后完整构建通过（`usbpods_s31.bin` `0x155550`，分区剩余
  67%；较上版 0x156e40 少 6,384 B flash）；最终 ELF `.iram0.text` 110,294 B
  （`.iram1.lhdc` 15,232 B，9 个热函数属性不变）、`.dram0.data` 14,416 B、
  `.dram0.bss` 52,136 B；静态 DRAM 合计 66,552 B（优化前 132,040 B，减少 65,488 B）；
  Rust 3 项单测（`lhdc_level`、`Context` 96k 上限、`Parameters` 拒绝 192k/接受 96k）、
  配置守卫、`py_compile`、WebUI inline JS `node --check`、工具单元 smoke 全部通过。

## 3. 剩余建议 / 已知限制（非阻塞）

1. **LHDC 热路径 IRAM**：复审确认 `lhdc_enc_encode`、`kf_bfly3/4`、`arith` 等每帧函数仍在
   flash；当前 96k/24 全码率已通过，若 96k/24 长测出现 I-cache 抖动，可在 IRAM 余量允许时
   继续迁移（192k/24 已移除）。
2. **WebUI 访问控制**：随机令牌只保护 `POST /api/action`（防跨站提交）；`/` 与只读 GET
   不鉴权，`--listen 0.0.0.0` 等价无访问控制，已文档化并启动警告；远程访问应加反代认证。
3. **Rust 初始化临时对象**：`Context::new` 仍有约 4 KiB 的 `fdata_all_buffer_struct`/数组
   临时栈对象；当前主链 6.6 KiB 在 16 KiB `btstack` 内需上板看 `LHDC init stack HWM`，
   若要进一步缩栈可改 `Box::new_uninit`/原地初始化。
4. **`tasks` 快照极小 TCB 删除窗口**、**USB/console/settings/status_led/xIsrStack 周期 HWM
   遥测**、**TUI PipeWire 子进程仍同步阻塞 curses 主循环**、**WebUI/TUI 协议重复**、
   **legacy 兼容层（pico_compat queue、resamp44、legacy 占位）清理**：均为低优先级改进。
5. **待真机验证**：LDAC 弱信号发送失败重试/48k/16 回归；`factory` 实际擦除（保护现有
   配对未执行）；长时长（>1 小时）AAC-ELD/LDAC/LHDC 96k/24 稳定性与之前偶发一次性
   `push_drops=16320` 是否彻底消失；LHDC 96k/24 900/1000 长时长内容边界；legacy NVS
   `lhdc_hz=4` 迁移与 UAC2 4 档时钟（192k 请求拒绝）需耳机回来后上板确认。

## 4. 已完成的真机与工具验证

- 烧录当前构建（USB Serial/JTAG `/dev/ttyACM1`）；启动日志正常：16 MB Flash、32 MB
  PSRAM、16 KiB btstack 栈、32 MB PSRAM 自检通过。
- AAC-ELD / AirPods Pro：48k/16 256 kbps；活跃测试音频（pw-play 20 s + 80 s 长播）
  `rx≈192 KB/s`、`tx≈33–34 包/s`、`push_drops=0`、`send_fails=0`、CPU1≈65–67%；
  `tasks`：`btstack` HWM 约 12.9 KiB、`eld_enc` 约 6.7 KiB、USB/console/settings/
  status_led 余量正常。
- 暂停 10 s（PipeWire Pause）→ `SILENCE_ON`，恢复 → `SILENCE_OFF`，无丢样；音量 46↔60
  同步正常；48k/16↔48k/24 主机切换可恢复 16-bit 播放；断开后 `slot_arena=0`、free≈279 KiB；
  重连分配 11,520 B，活跃音频下 `push_drops=0`；槽位拨号中切回 AirPods 取消旧 page 无 0x56。
- **LDAC / XM4 96k/24 990**：活跃播放 20 s，`usb=96000/24`、`rx≈575.9 KB/s`、
  `tx≈187–188 包/s`、`push_drops=0`、`send_fails=0`，CPU1≈77–82%；`tasks`：`ldac_enc`
  HWM 2,156 B、`btstack` 12,892 B；`MEM2`：`slot_arena=49,152 B`、`sram_free≈202 KiB`、
  `sram_largest≈100 KiB`。热切 990→660→330→990（`kbps` 同步变化）和 Pause→Start 通过。
- **AAC-LC / SBC（MIRAGE）**：AAC-LC 48k/16 165 kbps、`rx≈192 KB/s`、`tx≈46–47 包/s`、
  `push_drops=0`、`send_fails=0`、CPU1≈49–50%、`slot_arena=65,536 B`；SBC 48k/16 bitpool 53、
  `tx≈75 包/s`、`push_drops=0`、`send_fails=0`、CPU1≈28%、`slot_arena=8,192 B`，`sbc_enc`
  HWM 6,444 B。
- **LHDC 全矩阵（MIRAGE，音乐类测试音；192k 移除前的旧构建）**：当时 6 种格式 ×
  256/400/500/900/1000/auto 全部通过，稳态 `push_drops=0`、`send_fails=0`；CPU1：192k/24
  73–89%（1000 最高，现已移除）、96k/24 60–69%、48k/24 51–61%、48k/16 51–62%、
  44.1k/24/16 47–58%；44.1k 实际 kbps 240/400/480/900/900，设置 1000 被钳到 900；
  当时 96k/16 与 192k/16 按策略协商为 24-bit；纯 440/880 Hz 单音下 192k/24 900/1000 会
  CPU1 100%、slot 满载丢样并触发 IDLE1 task WDT 警告（该 192k 档位现已移除）。
- **移除 LHDC 192k/24 / USB 176.4/192k 后（无耳机）**：Rust `Context::new` 上限
  192000→96000、`MAX_ENC_FRAME_SAMPLE` 960→480，workspace heap payload 估算 111.5→58.6 KiB
  （约 35 KiB 内部 RAM eligible、19.2 KiB 仍 PSRAM）；LHDC 动态 arena 活跃上限 63,360→
  46,080 B；`a2dp_pump` 静音常量 9,600→4,800 B（flash/rodata，非 BSS）；UAC2 时钟范围
  4 档 50 B，`CTRL_BUF_SZ` 96→64 B（BSS -32 B）；NVS legacy `lhdc_hz=4` 加载时归一化为
  96k 且启动不额外写 flash；WebUI/TUI 移除 192k 选项与 176.4/192k 主机格式，LHDC 96k/16
  禁用与 96k 24-bit 策略保留。无耳机阶段烧录验证：`/proc/asound/card2/stream0` 只列
  44.1/48/88.2/96k；console 拒绝 `slotcfg lhdc_hz 192000` 与 `lhdcbench 192000`；
  `lhdcbench` 96k/24 516 fps、48k/24 816 fps、48k/16 1,037 fps、44.1k/24 884 fps、
  44.1k/16 1,036 fps；handle 初始化实测内部 heap 降 40.8 KiB、PSRAM 降 19.5 KiB。
  详见 [testing/headsets.md](testing/headsets.md)。
- 控制台 smoke：非法 `txpower`/`vol`/`volpct`/`slotcfg` 全部 ERR；`rates` 单行；`list`
  快照；`tasks`/`trace`/`mark` 正常；`reboot` 输出后重启重连；`lhdcbench` 流活跃时
  `ERR lhdcbench`，空闲参数校验正确。
- WebUI：重启后 trace 从新 boot seq=0 开始；新诊断按钮/主机日志/动态内存显示存在并工作；
  `clear_logs` 生效；显式调试口被拒绝（TUI 同样拒绝）；`/dev/null` 串口打开返回错误而非
  抛异常；改名 UTF-8 字节截断、原始音量转百分比、离线动作失败、重试计数复位均通过单元
  smoke。
- 尚未执行：LDAC 弱信号发送失败注入/48k/16 档位、长时长稳定性、factory 擦除实测；
  详见 [testing/headsets.md](testing/headsets.md) 第 5 节。
