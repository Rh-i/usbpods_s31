# 路线图与待办

## 当前状态（2026-12-17，v1.0.9）

- **v1.0.8 已发布**（`0x163770`，静态 DRAM 69,612 B）：
  - 硬件 ASRC 接入并在 MIRAGE AAC-LC 44.1/48k、44.1k/24、96k/16 主机输入验证
    `asrcstat drops=0 errors=0`；全部编码/ASRC/Controller/BTstack 保持 CPU1。
  - 发送停滞与链路稳定性修复：NVS 锁外提交/防抖、`audio_link_quiesce()`、
    CAN_SEND 状态与 100 ms TX 看门狗、VHCI 事件预留与丢 ACL credit 归还、
    BTstack L2CAP/HCI/AVDTP 错误路径（上游 PR #777）、slot 75% 低水位 trim、
    播放关闭 page scan、合法包型掩码 0x230E/0x130E。
  - LHDC 96k/24 1000 CPU1 布局：热函数 `.iram1.lhdc`（约 24.6 KiB）、热查找表
    迁内部 DRAM `.dram1.lhdc`（约 1.6 KiB）、事件唤醒编码任务（10 ms 兜底）、
    128 包 PSRAM 发送队列（91,136 B，约 640 ms）；发送泵保持 2 ms（5 ms 试验因
    pktq 空/重试时整帧延迟风险已回退）。
  - 状态灯 10 ms 刷新连续彩虹渐变（3 s/圈，峰值亮度 10/255）。
  - 芯片温度：`chip_temp` 在 CPU0 `settings` 任务约 1 Hz 读取 S31 内部温度
    （20..100 °C 档），`metrics temp_c` 与 WebUI 显示；实测播放中约 58–75 °C。
  - 诊断/AFH：`rates` 增加 `nocp_pkts/nocp_evt/can_evt/ring_acl/ring_evt`；
    标准 HCI 0x0C3F `afh` 命令（`afh`/`all|reset`/`set <20hex>`，链路活跃时需先
    disconnect，远端 AFH 能力可见，MIRAGE cap/class=1）。
  - 下一项目/下一工作区规划（本工程不实现）：LVGL 方屏按 `companion-board-plan.md` 第 8 节：
    RGB565 并行 IOMUX、PSRAM 帧缓冲、LVGL heap/资源 PSRAM、CPU0 低优先级局部刷新；
    本仓库只做 USBPods USB 声卡（下一步最多增加 I2S/UART 输入）。
  - 已知：LHDC 1000 仍贴 2-DH5 200 包/s 空口上限；显式 900/1000 若从机/RF 完成率低于
    200，128 包（约 640 ms）队列最终会满并触发 SLOT_DROP；当前测试 500 kbps 两帧一包
    100 包/s 稳定（`pktq=0`、`push_drops=0`）。LHDC 已回滚到 v1.0.8 基线，无自动回退
    500/预缓冲，仅保留包型选择等非 LHDC 核心改动。

- 产品：USB UAC2 → BTstack A2DP Source（SBC / AAC-LC / AAC-ELD / LDAC / LHDC V5）。
- 统一双核布局：Controller 任务 + 中断、BTstack、全部编码任务（SBC/AAC/AAC-ELD/LDAC/LHDC）
  与硬件 ASRC 任务在 CPU1；USB、控制台、设置、状态灯在 CPU0。
- 本轮已修复（详见 [review.md](review.md)）：
  - LHDC Rust `Context` 大字段 Box 化，句柄初始化主构造链约 6.6 KiB，`btstack` 保持
    16 KiB 栈；FDK/LHDC/LDAC 互斥锁提前在 `app_init()` 创建；AAC/ELD 任务持锁删除。
  - PCM slot 固定状态机；新增动态内部 heap 缓冲（AAC-ELD 11.5 KiB，LHDC 上限 46,080 B，
    AAC-LC 上限 64 KiB），ACL 断开释放，静态 DRAM 从 132,040 B 降到 66,552 B（约 -64 KiB）；
    USB ISR 仍访问内部 SRAM，性能路径不变。
  - **LHDC 192k/24 与 USB 176.4/192k 已整体移除**：LHDC 最高 96k/24（保留 44.1/48/96k
    16/24-bit 与 256–1000/auto、44.1k 1000→900、96k/16 降级策略）；Rust workspace 上限
    192k→96k、`MAX_ENC_FRAME_SAMPLE` 480，heap payload 约 111.5→58.6 KiB；LHDC 96k/24
    arena 46,080 B；legacy NVS `lhdc_hz=4` 加载归一化为 96k；UAC2 时钟范围 4 档/控制缓冲
    64 B；WebUI/TUI 同步移除 192k 选项和主机格式。
  - 单 HCI 连接池 `s_connect_pending` 守卫、Command Status 错误重试与旧 page 取消；
    VHCI RX 环边界校验、发送快速失败、丢 ACL 包时归还 controller credit。
  - AAC/ELD 发送重试；AAC-ELD 批次溢出不再丢已编码 AU；AAC 同步 fallback 检查
    `codec_ready_to_send` 与 payload；LHDC 拒绝 96k/16、bench 与流互斥；LDAC flush/
    media-open 清理；USB 24-bit/16-bit 格式不匹配时间戳分离与重连；UAC2 88.2k 时钟范围
    （176.4/192k 后续随 LHDC 192k 移除）；媒体 OPEN 重试计数不再被 disconnect 重置。
  - 音量/配对槽/settings NVS 防抖与去重；`tx_power` 同步；`factory` 改到下次启动
    NVS 初始化前擦除；`mode`/`reboot` 延迟后统一 flush；控制台严格参数解析、`rates`
    单行、`list` 锁快照、`lhdcbench` 参数/状态校验。
  - WebUI：重启后 trace 缓存清空、主机日志/固件诊断面板、动态 PCM 池显示、44.1/88.2k
    显示、离线动作拒绝、显式调试口拒绝、改名按 UTF-8 字节截断、质量预设优先当前编码、
    主机格式追平后重置重试计数；TUI：重连状态/泄漏修复、槽位配置初始读取、调试口拒绝、
    音量百分比转换、UTF-8 改名截断。
  - 构建守卫：显式 `USBPODS_HW_PROFILE` 不再被旧 `hw_profile.json` 误拒；损坏 profile
    报错；`sdkconfig.defaults.local` 配置依赖；`target_switch.py` 仅允许 esp32s31。
  - 历史真机测试发现并修复：UAC2 GET_RANGE 控制缓冲 64 B 曾截断 6 档采样率（74 B），导致
    ALSA 缺少 192k、PipeWire 退到 176.4k；当时调为 96 B。随后移除 192k 后范围收敛为
    44.1/48/88.2/96k（50 B），控制缓冲回退 64 B。WebUI/TUI 主机格式重试状态在串口重连/
    新连接时复位。
- 真机验证（v1.0.7）：
  - AAC-ELD / AirPods Pro 48k/16：活跃播放 20 s + 重连/暂停/音量/16↔24-bit 切换通过，
    `push_drops=0`、`send_fails=0`，CPU1≈65–67%，`slot_arena=11,520 B`，
    `sram_free≈214.8 KiB`、`sram_largest≈147 KiB`；断开后 `slot_arena=0`、free≈279 KiB。
  - 控制台/重启/WebUI trace 刷新/调试口拒绝/工具静态/单元检查通过。
- XM4 / LDAC 已复测（96k/24 990）：活跃播放 20 s、热切 990→660→330→990 与 Pause→Start
  通过，`push_drops=0`、`send_fails=0`，CPU1≈77–82%，`slot_arena=49,152 B`。
- AAC-LC / SBC / LHDC 全格式与全部码率档位已在 192k 移除前的旧构建用 MIRAGE 实测通过
  （当时含 192/96/48/44.1k；当前保留 96/48/44.1k × 16/24-bit 适用组合、
  256/400/500/900/1000/auto，稳态 `push_drops=0`、`send_fails=0`）；高采样率 16-bit 策略
  降级为 24-bit；旧 192k/24 纯单音边界已随该档位移除。当前 96k 上限变更无耳机，只做构建、
  Rust 单测、静态检索与可选 `lhdcbench`。
- 2026-12-15 MIRAGE LHDC 96k/24 回归完成：auto 96k/24 900、六档码率热切、
  96k/16→96k/24、48/44.1k 16/24、900/1000 各 50 s 多音压力、10 s 暂停恢复、
  192k/176.4k 拒绝与 legacy NVS `lhdc_hz=4` 实测迁移通过（详见
  [testing/headsets.md](testing/headsets.md)）。
- 2026-12-15 后续修复（未发布，见 [testing/headsets.md](testing/headsets.md)）：
  - 16-bit 编码硬件 ASRC 集成（`espressif/esp_asrc` 1.2.0，44.1/48k 等→44.1/48k；
    88.2/96k 软件线性回退；硬件失败自动回退并 2 s 重试）；已在 MIRAGE AAC-LC 48k/16
    实测 44.1k/16、44.1k/24、96k/16 主机输入，`push_drops/send_fails=0`、ASRC 比值正确。
  - 发送停滞修复：NVS 写移出热路径锁（settings/pair_slots/tx_power 快照+锁外 commit，
    槽位表/TX dirty 防抖）；断链/重拨前 `audio_link_quiesce` 停泵清队列、`cancel_link_timers`
    清旧定时器；START 请求检查返回值；CAN_SEND 请求返回状态 + pump TX 看门狗；VHCI 事件
    预留与 credit 重试；BTstack L2CAP/HCI/RTP 错误路径修复；slot 低水位 trim；播放时关闭
    page scan。
  - LHDC 96k/24 1000 抖动定位与 CPU1 优化：MIRAGE remote MTU=679、仅支持 2-DH5；
    900/1000 固定 200 包/s（1 帧/包），500 两帧/包 100 包/s；旧包型掩码 0x2000/0x1000
    非法被控制器 0x1A 拒绝，现改为合法 0x230E/0x130E。临时把 `lhdc_enc` 移到 CPU0 时
    150 s 长播稳态 200 包/s、零新增丢样；按用户要求恢复 CPU1，改用全量热路径 IRAM
    （约 24.6 KiB，编码 bench 200 帧 385.5 ms）、编码任务事件唤醒（10 ms 兜底）与
    128 包 PSRAM 发送队列；MIRAGE 恢复可连接后复测 1000 稳态。
- 尚未完成：LHDC 96k/24 1000 >1 h 长播/MIRAGE 实际听感/弱信号；ASRC 活跃栈余量；
  `factory` 实际擦除未在真机执行；LDAC 弱信号注入发送失败重试路径；AAC-LC/SBC 60 s
  暂停恢复与多档位（若后续需要）；播放中重连/切槽/扫描停滞注入回归。

- v1.0.9 收敛修订（2026-12-17 已发布；见 [review.md](review.md) 第 12 节）：
  合并句柄 0 哨兵/原子状态/SBC+AAC+AAC-ELD+LHDC 事件唤醒（LDAC 回归后保留轮询）/slot SAFE 锁/
  ASRC SPSC 环/包池孤儿回收/包型命名与 console pkt 校验/UAC2 -60 dB 与静音/
  LHDC 编解码/队列/发送泵回滚到 v1.0.8 基线（128 包/91,136 B、恢复 startup trim，
  移除本轮预缓冲/KICK/auto 回退/内部 RAM 阈值），其余最新修订保留（含每槽位
  LDAC+LHDC 包型 auto/2-DH5/3-DH5 可选、NVS v5 等）；主机侧单测 15 项与 HIL 冒烟脚本新增；
  构建通过（静态 DRAM 69,660 B、镜像 0x165140）。已烧录：重连正常，内部最大连续块恢复
  90,112 B（约 88 KiB）；LHDC/SBC/AAC、LDAC 2-DH5 实链、ASRC 活跃路径、24-bit alt 和长时
  回归待补测。

## 待办优先级

### P0：上板回归与确认

1. LDAC 96k/24 990、热切 330/660/990、Pause→Start 已测通过；补测弱信号/ACL 忙时发送失败
   重试、48k/16 与 96k/16 档位回归。
2. LHDC 192k/24 已移除，不再回归；2026-12-15 已在 MIRAGE 完成当前 v1.0.7 的
   96k/24 全档位/采样率位深组合/900·1000 长播与内容边界/legacy NVS code4 迁移/192k 拒绝
   回归；>1 h 长播和实际听感可后续补测。
3. **LHDC 96k/24 1000 常态长播与播放中重连/切槽/扫描回归**：CPU0 临时方案曾完成
   150 s 零丢样；最终 CPU1 + 全量热路径 IRAM + 事件唤醒 + 128 包队列方案需在 MIRAGE
   恢复可连接后复测 1000（当前仅槽位 1 AirPods 可连接）；仍待 >1 h 长播、弱信号/低电
   条件与播放中重连/切槽/扫描停滞注入回归；同时复测硬件 ASRC 的 CPU1 `asrc` 任务
   3 KiB 栈余量与 16-bit 重采样路径。
4. 如需验证 `factory`：先备份 NVS 分区，再执行 factory 并确认启动后 NVS 清空、重新配对正常。
5. 跑 USB 16/24-bit 主机格式不匹配/恢复、24-bit codec 收到 16-bit 主机 PCM 的兜底与重连；
   确认主机时钟范围只有 4 档且 192k 请求被拒绝。

### P1：结构性改进

1. **前端协议共享**：WebUI/TUI 仍各自维护协议解析与端口发现，可抽出
   `user/tools/usbpods_common/` 减少漂移（已补主机侧解析单测）。
2. **`tasks` 快照极小 TCB 窗口**：现已在系统状态返回后立即拷贝 name/core，但返回至拷贝
   完成仍有理论删除窗口；彻底解决需调度锁或受保护任务列表配置。
3. **TUI PipeWire 调用异步化**：主机格式切换的 `pw-cli`/`pw-metadata` 子进程仍在 curses
   主循环同步执行（超时已限制，节点缺失不再修改全局时钟）；可改为后台线程。
4. **栈/ISR 余量遥测**：编码任务已有退出 HWM 日志、LHDC 初始化打印 HWM；USB/console/
   settings/status_led 与 `xIsrStack` 尚无周期遥测，可纳入 `tasks`/`metrics`。
5. **遗留兼容层清理**：`a2dp_engine.h`/`btstack_avdtp_source.h` legacy 占位、
   `pico_compat.c` 旧 queue、`algorithm/resamp44/` 未参与构建；确认无依赖后归档/删除。
   `input_mode`/I2S/UART 入口为下一步 USBPods 输入扩展保留，不在此项清理。
6. **WebUI 访问控制**：当前随机令牌只保护 `POST /api/action`（防跨站提交），页面与只读
   GET 不鉴权，已在文档和启动警告说明；若需要局域网远程访问，应加反代认证或额外口令，
   不要直接暴露 `--listen 0.0.0.0`。

### P2：产品扩展

> 以下为下一项目/下一工作区规划；本工程只实现 USBPods USB 声卡（下一步最多增加
> I2S/UART 输入），不在本工程实现方屏副机、LVGL/触摸或副机底板。

1. 硬件编解码/加速器可行性（先确认 S31 SDK 是否有可用硬件编码器；当前软件编码满足预算）。
2. 空闲资源上的 LVGL/方屏/触摸交互：先完成 P0 回归；音频/蓝牙实时路径保持独立核心/优先级。
3. 方屏副机底板原理图/PCB：按 [companion-board-plan.md](companion-board-plan.md) 与
   [pinout.html](pinout.html) 做电气检查后打样。
4. 44.1k/24、44.1k/16 等 LHDC profile 已在旧构建实测通过；44.1k/1000 仍自动降为 900。
