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

1. **LHDC 热路径 IRAM**：本轮已将 `lhdc_enc_encode`、`kf_bfly3/4`、`arith`、环形缓冲、
   输出位流等每帧函数全部迁入 `.iram1.lhdc`（约 24.6 KiB）；若 96k/24 长测仍有 I-cache 抖动，可在 IRAM 余量允许时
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

## 9. 2026-12-15 后续修复（硬件 ASRC / 发送停滞 / LHDC 1000）

- **硬件 ASRC**：新增 `user/src/device/bt/usbpods_asrc.c/.h`，基于组件管理器
  `espressif/esp_asrc` 1.2.0 的 `HW_ONLY` 模式做 16-bit 立体声重采样（8/16/24/32/44.1/48k
  → 44.1/48k）；输入环 1024 帧 + `asrc` 任务（CPU1 prio 8，3 KiB 栈）；任务输出与任务上下文
  `usbpods_asrc_flush()` 用互斥锁串行；USB ISR 路径通过 `s_publish_mux` 与任务发布段串行；硬件打开失败 `supported()` 置假并每 2 s 重试，
  调用方回退原 64 位软件线性插值（88.2/96k 始终软件）。`asrc` 任务最终也在 CPU1；
  依赖使 bin 增至约 0x163770（`.iram1.lhdc` 扩容后 IRAM `.text` 约 120,408 B），空闲
  内部 heap 减少约 8 KiB。
- **发送停滞根因与修复**：
  1. NVS flash 提交曾持有 settings/pair_slots/tx_power 锁，BTstack 配对/连接/状态热路径
     可能被 flash 写阻塞。现所有 NVS 写均在锁外快照提交；槽位表/能力/音频配置与 TX 功率
     采用 dirty + 300 ms 防抖，写失败重新标脏，重启前 flush。
  2. 重连/切槽/rate-resync 等主动断链前未停泵，teardown 期间 USB 继续供样导致 slot 持续
     丢样。新增 `audio_link_quiesce()`（停泵、清 ASRC/slot/预编码包）并在所有断链路径调用；
     `cancel_link_timers()` 在建立/释放/断开统一清旧定时器；修复 false `idle` 与成功连接后
     stale boot timer。
  3. CAN_SEND 请求未检查返回值/同步置标志时序、可能丢失唤醒；现返回状态、先置
     `request_can_send_now` 再请求，pump 增加 100 ms 无进展重请求看门狗与 trace。
  4. 修复 BTstack 错误路径：L2CAP prepared-send 失败释放 packet buffer；HCI transport
     失败回滚 `num_packets_sent`；AVDTP 缺 endpoint/CID 返回错误；RTP sequence 仅成功后
     递增；VHCI RX 环为事件预留空间，丢 ACL credit 归还失败用定时器重试。
  5. `slot` 溢出由每 slot 丢最旧改为一次 trim 到 75% 低水位，避免队列满载后持续丢帧；
     播放期间关闭 page scan，stop 恢复。
- **LHDC 1000**：`codec_lhdc_live_kbps()` 改无锁缓存；发送包队列 16→32→400（PSRAM 共享池
  91,136 B，约 640 ms 余量）；LHDC 队列满/发送失败/编码超预算写入 audio_trace。
  `codec_lhdc_on_media_open` 记录并诊断协商 payload：MIRAGE remote_mtu=679（payload=667），
  1 帧 626 B + 头 =644 B，只能走 2-DH5，2 帧 1266 B 无法装入，所以 900/1000 固定 200 包/s、
  500 两帧一包 100 包/s。
  根因定位：LHDC 编码任务与 Controller/BTstack 同在 CPU1（实测 CPU1 约 75–80%）时，
  即使有 10 个 ACL credit 缓冲和 32 包队列，空口完成率仍会被压到 185–197 包/s 并成批丢样。
  实验验证：临时把 `lhdc_enc` 移到 CPU0 时 150 s 音乐长播稳态 200 包/s、pktq 0–1、
  零新增丢样；按用户要求最终恢复 CPU1 布局，改用：① 每帧热路径全量放 `.iram1.lhdc`
  （编码/FFT/算术编码/缓冲等约 24.6 KiB，纯编码 bench 200 帧 385,548 us）；② 编码任务
  事件唤醒（slot 提交/pktq pop 立即 notify，10 ms 兜底），移除 1 ms 轮询；③ 发送队列
  32→128 包（PSRAM 91,136 B，约 640 ms 余量）。CPU1 布局下 MIRAGE 1000 长播待耳机恢复
  后复测（当前 MIRAGE 不在可连接状态）。同时修正 `Change_Connection_Packet_Type` 掩码：旧 0x2000/0x1000 因 BR 位全 0 为非法掩码，
  控制器返回 0x1A（Unsupported Remote Feature）实际从未生效；现用 0x230E（BR DM1 占位 +
  仅 2-DH5）/0x130E（仅 3-DH5），MIRAGE 接受 0x230E 并回报 Packet Type Changed；MIRAGE
  不支持 EDR3（0xCC18/0xCF1E 均被 0x1A 拒绝）。
- **VHCI/传输与 LED**：RX 环事件预留从 2 个最大事件（522 B）提高到 4 个（1044 B，与 4 个
  最大 ACL 包正好填满 5156 B 环），丢 ACL/事件时写 `SEND_FAIL` trace 计数；`hci.c` 发送失败
  分支同时清零 `acl_fragmentation_pos/total_size`。状态灯任务改为低亮度（峰值 10/255）连续
  彩虹渐变（红→橙→黄→绿→青→蓝→紫，约 3 s 一圈，10 ms 刷新，峰值亮度 10/255，常亮不闪）。

## 10. 2026-12-15 评审发现与修复

- **VHCI dropped-ACL credit 归还（高）**：原实现用 `hci_send_cmd()` 发送
  `Host_Number_Of_Completed_Packets(0x0C35)`，该命令没有 Command Complete/Status，
  会永久消耗一个 HCI command credit；且单 handle 计数会混淆重连前后的 credit。
  现改为在 transport 内按 handle 维护最多 4 项待归还计数，主线程手工组包直接经
  VHCI 发送（不经 BTstack command credit），失败 10 ms 重试；ring 的事件区扩为
  `2×MAX_NR_HOST_EVENT_PACKETS`（4 个队列事件 + 4 个预留事件），保证 4 个最大
  事件在队列时仍可接纳 4 个最大 ACL 包。
- **ASRC 处理失败回退（中）**：`esp_asrc_process()` 失败原来只重开句柄且不置
  `s_faulted`，不会触发软件回退并可能紧循环；现与打开失败一致置 `s_faulted`、
  丢弃环并 2 s 后重试，期间 `supported()==false` 走软件重采样。
- **ASRC ISR flush 竞态（中）**：新增 `s_publish_mux`，ASRC 任务在
  `s_out_mux` 内把“gen 校验 + `audio_slot_push_samples_begin()` 入槽”包成原子段；
  ISR 的 `usbpods_asrc_flush()` / `usbpods_asrc_push_s16()` 改 gen、清环、入环前
  先取 `s_publish_mux`；trace/hook 放在释放锁后的 `audio_slot_push_samples_finish()`。
  实测 AirPods AAC-ELD 48k/16 下切主机 44.1k/16 走硬件 ASRC：`asrcstat`
  `in=78960 out=85942 drops=0 errors=0`，切回 48k/16 正常，无死锁/崩溃。
- **NVS flush（中）**：`pair_slots_flush()` 改为无条件进入 `pair_slots_save_pending()`，
  等待在途 `s_save_mutex`/NVS commit 完成后再返回。
- **配对取消重试（中）**：`a2dp_source_pair_slot()` 遇在途 `Create Connection` 时发
  cancel 并每 200 ms 重试等待 `s_connect_pending` 清除，再拨目标 MAC（原来立即调用
  `a2dp_source_connect_addr()` 会因 pending 直接返回，配对目标永不连接）。
- **LHDC 编码任务唤醒**：`codec_lhdc_resync_now()` 清队列后同时清 `s_enc_waiting_space`
  并唤醒编码任务；暂停/未 streaming 分支的轮询兜底从 2 ms 改为 10 ms。
- **状态灯**：按 `esp_timer_get_time()` 绝对时间计算 hue（3 s 一圈，不再被双灯条
  ~0.6 ms 阻塞 refresh 拖成 ~4.9 s），`vTaskDelayUntil` 10 ms 节拍，峰值亮度 10/255。
- **LHDC 热路径/热表完整性**：除函数迁入 `.iram1.lhdc`（现约 24.6 KiB）外，又把
  `JUMP_TABLE`/`LOG_2_TABLE`/`POWER_OF_TWO_TABLE`/`LOG2_256_TABLE`/`FREQUENCY_OFFSET_*`/
  `SCRAMBLE_ORDER` 等每帧常量表放入内部 DRAM `.dram1.lhdc`（约 1.6 KiB），并补齐
  `log_2`、`LevelTable::level/calc`、`lhdc_enc_lossy_start` 等热函数 IRAM；静态 DRAM
  69,612 B（bss 53,488 + data 16,124），镜像 0x163770。MIRAGE 96k/24 1000 实测 8 s 窗口
  `tx=199–203 包/s`（均值约 200.8）、`push_drops=0`、`send_fails=0`、`slot_ready=0`，
  `pktq≈97–102/128`（早前积压仍在缓慢消化）；启动以来累计 `push_drops=46,560`（约
  0.49 s 音频），trace 显示最后一次 `SLOT_DROP` 在 t≈211 s，之后约 23 s 无新增丢样。
- **芯片温度显示**：新增 `service/system/chip_temp.c/.h`，通过 ESP-IDF `esp_driver_tsens`
  （`TEMPERATURE_SENSOR_CONFIG_DEFAULT(20,100)`，误差 <2 °C）在 CPU0 的 `settings_task`
  中以约 1 Hz 采样；`metrics` 增加 `temp_c`，WebUI `/api/state` 透传并在普通视图页脚
  与详细参数“关键指标”显示（实测播放中约 58–68 °C）。该功能仅增加少量静态 DRAM
  （约 32 B + 驱动代码/堆），不影响 CPU1 编码/蓝牙路径。
- **启动/扫描/计数细节**：`request_stream_start()` 早退也更新时间戳、START 在途时
  不重复发起、媒体 START 成功取消旧重试 timer；`wake poll` 要求 `local_seid != 0`；
  手动扫描清除配对/重试 timer 与目标；`pair_slots_tick()`/`tx_power_tick()` 在锁内
  读取 64 位 `s_dirty_us` 避免 32 位撕裂；slot trim 产生的丢样也会触发
  `AUDIO_TRACE_SLOT_DROP` trace。
- **其他**：新增 `asrcstat` 控制台命令（输出 in/out/drops/errors）；WebUI 增加
  `PKT_TYPE` trace 标签/解码；修正文档/注释中的包型掩码、队列大小、内存与镜像数字、
  44.1k USB 请求描述和英文重复句；`USBPODS_LED_PERIOD_MS` 标注为遗留未使用。
- **仍待处理/已知**：
  1. 配对目标等待期间收到非目标 ACL 时已改为拒绝并断开、在 DISCONNECT 后重拨目标；
     `pair_retry_handler()` 也会断开已连上的非目标 ACL。极端并发（旧 ACL 同时断开
     事件与重拨窗口重叠）仍依赖 15 s 配对超时兜底。
  2. BTstack PR #777（上游 bluekitchen/btstack）已补齐 HCI/L2CAP/AVDTP source 单元
     测试并更新 PR；AVDTP source 3 个用例在本地最小测试桩下通过，HCI/L2CAP 测试依赖
     CppUTest 完整套件（本地未安装，未跑全量 CI）。
  3. MIRAGE 在 CPU1 布局（全量 IRAM 热路径 + 事件唤醒 + 128 包队列）下的
     96k/24 1000 长播仍需耳机上线后复测；当前仅 AirPods（AAC-ELD）在线。

## 11. 2026-12-16 发送/credit 诊断、AFH Host Channel Classification 与 2 ms 泵回退

- **发送/credit 诊断**：`hci_transport_esp32_vhci_s31.c` 在 `host_recv_pkt_cb()` 中解析
  Controller 的 `Number_Of_Completed_Packets(0x13)`（ACL 完成包数/事件数）；
  `btstack_avdtp_source.c` 统计 `AVDTP_SUBEVENT_STREAMING_CAN_SEND_MEDIA_PACKET_NOW`
  事件，并在 `rates:` 输出 `nocp_pkts/nocp_evt/can_evt/ring_acl/ring_evt`。
  试验 5 ms 泵期间 MIRAGE 96k/24 1000（重连后窗口）：`tx_pkts=200/204`、
  `nocp_pkts=200/204`、`nocp_evt=200/204`、`can_evt=200/204`、`ring_acl=0`、
  `ring_evt=0`、`push_drops=0`、`send_fails=0`、`pktq=22–29`；重连后早先的
  `195/196` 低点也表现为 `tx/nocp/can_evt` 同步下降且 NOCP=CAN_SEND=TX。
  这说明主机每次 CAN_SEND 都对应一次 Controller 完成/credit 归还，没有泵漏请求
  或 VHCI 环丢包；低点来自 Controller/空口/从机侧完成节奏（与“主机无问题、从机
  问题”的现场判断一致），不需要再为批量发送增加 HCI 缓冲。
- **LHDC 音频泵间隔（5 ms 试验已回退）**：e981762 曾把 `audio_timer_interval` 从
  2 ms 改为 5 ms 以降低 CPU1 定时器唤醒；但 LHDC 帧周期恰好 5 ms，CAN_SEND 快路径
  只在 `pktq` 非空且上次发送成功时自维持。当启动 trim 清空 `pktq` 或发送进入重试时，
  下一次 CAN_SEND 只能等周期泵，5 ms 泵加定时器抖动会把包延迟一个帧周期，重试也被
  量化到约 5–10 ms（20 次由约 40 ms 拉长到约 120 ms），会造成听感卡顿/断音。
  现已恢复 `audio_timer_interval=2 ms` 与 2 ms 重试；CPU1 任务/优先级/128 包队列不变。
- **2026-12-16 复测：当前链路完成率下降的 A/B 结论**：用户反馈“卡顿和断音都有，
  之前问题比现在小”后，在同一台 MIRAGE 上刷回旧基线 `5af7784` 复测：旧基线同样
  出现 Controller 完成率约 182–199 包/s（均值约 194 < 200），`tx/nocp_pkts/can_evt`
  同步下降，`pktq` 涨满 128 后出现 `PKTQ_FULL`/`SLOT_DROP`，90 s 累计
  `push_drops=23,520`；`send_fails=0`、`ring_*=0`。说明当前变差主要来自
  从机/空口完成节奏（新代码之前即能复现），不是 e981762 单方面引入；同时确认
  5 ms 泵在 pktq 空/重试时确实有额外抖动风险，已回退 2 ms。
  当前芯片温度约 74 °C（此前长测 58–68 °C），PC WiFi 为 5 GHz ch36。
  临时实测：LHDC 900 kbps 仍约 194–202 包/s（一帧一包、占空比不变，不能解决）；
  500 kbps 两帧一包约 101 包/s、`pktq=2–5`、`push_drops=0`，说明当前链路在
  半空口速率下有余量。若从机/RF（耳机重启/距离/2.4G 干扰/温度）无法恢复到
  200 包/s，单纯调度无法无损维持 1000 kbps；需要改善从机/RF 或经确认后启用
  自动临时回退 500（当前未启用）。AFH 测试后已通过重启清除 host classification
  （`afh` 初始 `sent=0`），正常路径不会修改控制器信道分类。
- **AFH Host Channel Classification（标准 HCI 0x0C3F）**：新增 `afh` 控制台命令：
  `afh` 显示最近 map/状态/远端 AFH 能力；`afh all|reset` 恢复全部 79 信道；
  `afh set <20hex>` 设置 10 字节 Host Channel Classification（严格 20 位 hex、
  保留位 bit79=0、至少 20 个信道）。`BT_CMD_AFH_SET` 只作队列唤醒，不扩大
  `bt_cmd_t`；控制台先在临界区占单请求槽（重复请求返回 `ERR afh busy`），
  同一时刻只允许一个 HCI 命令在途；BT 主线程调用 `hci_send_cmd` 模板
  `0x0C3F "HHHHH"`，仅在成功 Command Complete 后提交 `s_afh_host_map`/`sent=1`，
  Command Status/Complete 失败不会覆盖已生效 map。
  实测：S31 Controller 在有 ACL 连接时对该命令返回 `0x0C Command Disallowed`，
  断开链路后 `afh all` 返回 `status=0x00` 并生效；因此控制台在链路活跃时先返回
  `ERR afh link active`，需先 `disconnect` 再设置。`HCI_EVENT_READ_REMOTE_SUPPORTED_FEATURES_COMPLETE`
  解析远端 features page0（按 connection handle 校验，断连/重连清缓存）：
  MIRAGE 实测 `remote_afh_cap=1 remote_afh_class=1`，断开后显示 `remote=unknown`，
  重连后恢复；说明耳机侧支持 AFH。Host Channel Classification 是本地
  Controller/master 的信道分类，不是耳机私有协议，未使用 ESP 内部 VS AFH 调试
  命令（0x0187/0x0189/0x018A）。默认 map 为全信道允许，不会自动改变现有链路。
  `afh` 输出组装为单次 console 写，map/状态/远端特性快照与 HCI 事件更新都在
  临界区保护，`a2dp_source_get_afh_info()` 各输出指针独立处理。
- **审查边界/未修改项**：
  1. 未做“一次 CAN_SEND 连发多包”：BTstack 单 HCI packet buffer 与 transport
     packet-sent 回调逐包周转，且实测 `can_evt==nocp==tx` 无漏请求；批量发送需要
     额外 HCI 缓冲/协议栈改造，不符合当前 RAM/稳定性约束。
  2. 未拆分/重写 LHDC 编码算法：`enc_avg≈1.4–1.9 ms` 仍有余量，偶发 `enc_max`
     6–9 ms 主要是 CPU1 被 BTstack/Controller 抢占，拆分 Rust 编码器风险高且无
     证据表明它是当前 TX 低点原因；保持 CPU1 布局和优先级 6。
  3. 未启用自动回退 500 kbps；128 包 PSRAM 队列、75% 低水位 trim、18 dBm、
     page scan 关闭、2-DH5 掩码 0x230E、CPU1 任务集合均保持不变。
  4. 新增静态状态仅 NOCP/ring 计数器、CAN_SEND 计数、AFH map/状态/远端特性缓存
     共约百字节量级（静态 DRAM 69,612 B = bss 53,488 + data 16,124）；无新增大块
     RAM/IRAM，最终镜像 `0x163770`。
  5. 审查后同时修复：`rates` 行改用 400 B 缓冲并一次性 `console_out()` 带 CRLF
     写出，避免 `console_printf` 320 B 截断吞掉换行；LHDC 编码统计 `s_enc_us_sum`
     改用 64 位并在临界区更新/读取，消除约 4 小时溢出（`enc_avg/max/over*` 为会话
     累计语义，不随 1 s 窗口清零）；AFH/LHDC 输出与状态机按上述修正。

## 12. v1.0.9 代码收敛与审查修订（2026-12-17 发布）

本轮范围严格限定为 USBPods USB 声卡工程：`third_party/` 未修改。修改如下：

- **HCI 句柄 0 哨兵**：`btstack_avdtp_source.c` 的 `s_con_handle` 改用
  `HCI_CON_HANDLE_INVALID (0xffff)` 并替换所有 0 值判断；`hci_transport_esp32_vhci_s31.c`
  的 dropped-credit 表改为按 `count>0` 判空，0x0000 合法句柄也会归还 credit；
  `a2dp_source_con_handle()` 文档同步；console 链接判断改用无效句柄。
- **slot 锁与临界区**：`a2dp_slots.c` 中 `s_slot_mux` 全部统一为
  `portENTER_CRITICAL_SAFE/portEXIT_CRITICAL_SAFE`（任务与 USB ISR 共用）；`media_tracker`
  重置移出自旋锁；`trace_drop_since` 的限频时间戳改原子。
- **ASRC**：`usbpods_asrc.c` 输入环改单调帧索引 SPSC 结构，PCM 拷贝移出 `s_mux` 自旋锁，
  用 generation 让 flush/改率使在途拷贝失效；环满改为丢弃新帧（producer 不推进 consumer
  的 tail）；`s_ready/s_faulted` 改原子变量。
- **跨核状态与编码任务唤醒**：`cur_codec`、`s_streaming`、采样率、USB PCM 时间戳、UAC2
  格式/音量/静音/计数、codec `active`/队列计数/LHDC 等待空间标志改用 C11 `_Atomic` 或
  原子读写；新增 `codec/codec_wake.c/.h`，`a2dp_slot_committed_hook()` 分发到
  SBC/AAC/AAC-ELD/LHDC 编码任务；这些编码任务改 `ulTaskNotifyTake` 事件等待
  （5–10 ms 兜底），包队列 consume 也唤醒；任务退休先在同一 mux 下清句柄再 `vTaskDelete`；
  LHDC 满队列等待改用 atomic acquire/release + exchange 握手。LDAC 曾尝试同样的改动，
  实测 96k/24 990 吞吐从约 188 包/s 降到 147–155 包/s 并持续 `SLOT_DROP`，已回退
  `codec_ldac.c` 到基线轮询实现，重连复测恢复 `tx≈187–188/s`、`push_drops=0`。
- **包池/包型/UAC2**：`codec_pkt_pool` 记录 owner 租期、busy 获取日志、链路释放后
  `codec_pkt_pool_reclaim_orphan()` 回收遗漏 owner；包型函数按实际语义重命名为
  `a2dp_source_set_2dh5_only()`（0x230E）/`set_3dh5_only()`（0x130E），`console pkt` 只接受
  0x230E/0x130E/0x030E/0xCC18；UAC2 Feature Unit 公告 -60..0 dB，音量 0/主机 MUTE 时 PCM
  回调静音，内部换算与范围一致。
- **LHDC 回滚到 v1.0.8 基线**：`codec_lhdc.c` 与 `a2dp_pump.c` 恢复 v1.0.8 实现
  （`LHDC_PKT_QUEUE=128`、PSRAM 共享包池 91,136 B/约 640 ms、startup resync/trim
  恢复），移除本轮新增的 4 包预缓冲/BT_CMD_LHDC_KICK、auto 回退 500 kbps 与
  `AUDIO_TRACE_LHDC_RESYNC/FALLBACK`，并移除 LHDC 专用
  `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=19456`（恢复默认 16,384，Rust workspace
  回 PSRAM，内部最大连续块恢复约 88 KiB / 90,112 B）。保留的适配：`codec_lhdc.c`
  仍经 `codec_lhdc_wake` 接入最新 `codec_wake.c` 分发，包型接口改为
  `a2dp_source_force_packet_type()`。其余最新修订（句柄哨兵/SAFE 锁/ASRC SPSC/
  原子状态/包池孤儿回收/UAC2/LDAC+LHDC 包型选择）保留。
- **LDAC/LHDC 包型可选**：`pair_slot_audio_t` 升级 v5（旧 v4 NVS 自动迁移）新增
  `ldac_pkt`/`lhdc_pkt`（auto/2-DH5/3-DH5）；`btstack_avdtp_source.c` 统一
  `active_pkt_pref()`/`ldac_use_2dh5_only()`/`lhdc_use_2dh5_only()` 与
  `a2dp_source_force_packet_type()`，在 START、首包、700 ms 补发、实时改码率及
  槽位配置变更时应用 0x230E/0x130E；console `slotcfg` 与 WebUI 编码设置均可选。
  MIRAGE 实测 2-DH5 命令 status=0，3-DH5 返回 status=0x1A（不支持 EDR3/3-DH5）。
- **文档/注释**：修正 roadmap P1 过时的 IRAM 待办、layout `xIsrStack` 明确为总计 8 KiB（双核各 4 KiB）、
  `aac_enc` 栈 20→16 KiB、`bt_core_mode.c` 64→128 包及事件唤醒描述、development JTAG
  备选说明；testing/headsets 记录本轮上板结果、LDAC 回归/回退
  与 LHDC resync 修复。
- **测试**：新增 `user/tools/tests/test_host_tools.py`（主机侧 WebUI/TUI 解析单测 +
  源码不变量检查）与 `user/tools/hil_smoke.py`（产品口控制台 HIL 冒烟，不烧录）；
  执行 `python3 -m unittest discover -s user/tools/tests -p 'test_*.py'`（15 项）通过。
- **构建与上板验证（回滚后）**：`idf.py build` 通过；`usbpods_s31.bin` `0x165140`（1,462,592 B），
  `.dram0.bss` 53,512 B、`.dram0.data` 16,148 B（静态 DRAM 69,660 B），
  DIRAM `.text` 120,412 B。烧录后 WebUI 连接正常；AirPods Pro AAC-ELD 48k/16 256 kbps
  播放 `push_drops=0`、`send_fails=0`，`slot_arena=11,520 B`、`sram_free≈194.6 KiB`、
  `sram_largest=129,024 B`，`tasks` 栈余量正常；UAC2 `amixer -c 2` 验证
  `PCM Playback Volume` 为 -60..0 dB、`PCM Playback Switch` off/on 可写回；WF-1000XM4
  LDAC 96k/24 990 连接播放 `tx≈187–188 包/s`、`push_drops=0`、`send_fails=0`、
  `nocp==can_evt==tx`。WebUI/console `ldac_pkt`/`lhdc_pkt` 读写往返与 LHDC 实时切换已
  验证；MIRAGE 3-DH5 被耳机以 0x1A 拒绝。回滚后上板重连正常：LHDC 96k/24 1000、
  `sram_free=155,575 B`、`sram_largest=90,112 B`（约 88 KiB）、`slot_arena=46,080 B`、
  `ps_used=115,940 B`。LHDC/SBC/AAC、LDAC 2-DH5 实链、ASRC 活跃路径、24-bit alt 和
  长时回归仍待补测。

## 13. v1.0.10 编码包队列调整（2026-12-18 发布）

- `codec_ldac.c`：`LDAC_PKT_QUEUE` 4 → 100 包（约 530 ms @188 包/s），
  `ldac_pkt_t` 为 908 B，100 包占用 90,800 B。
- `codec_lhdc.c`：`LHDC_PKT_QUEUE` 128 → 100 包（约 500 ms @200 包/s），
  `lhdc_pkt_t` 为 712 B，100 包占用 71,200 B。
- 共享 PSRAM 编码包池 `CODEC_PKT_POOL_BYTES` 保持 91,136 B，不增加内部 RAM；更新
  `codec_pkt_pool`、`bt_core_mode.c` 注释与主机侧测试断言，并同步 WebUI 版本号
  `1.0.10`。
- PCM slot 缓冲、编码器任务和双核布局保持不变。`idf.py build` 通过：
  `usbpods_s31.bin` `0x1651a0`（1,462,688 B），静态 DRAM 69,660 B；主机侧 15 项单测
  通过。未在本轮重新烧录做耳机长测；LDAC/LHDC 长播发送侧余量仍以实测为准。
