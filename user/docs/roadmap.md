# 路线图与待办

## 当前状态（2026-12-15，v1.0.7）

- 产品：USB UAC2 → BTstack A2DP Source（SBC / AAC-LC / AAC-ELD / LDAC / LHDC V5）。
- 统一双核布局：Controller 任务 + 中断、BTstack、全部编码器在 CPU1；USB、控制台、设置、
  状态灯在 CPU0。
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
- 尚未完成：MIRAGE 的 LHDC 96k/24 全码率/长时长回归、legacy NVS `lhdc_hz=4` 迁移与
  UAC2 4 档时钟拒绝 192k 上板确认（AirPods Pro 已完成 2026-12-15 回归）；`factory`
  实际擦除未在真机执行；LDAC 弱信号注入发送失败重试路径；AAC-LC/SBC 60 s 暂停恢复与
  多档位（若后续需要）；各耳机偶发短暂无声的复现定位已记录于
  [testing/headsets.md](testing/headsets.md)（暂缓处理）。

## 待办优先级

### P0：上板回归与确认

1. LDAC 96k/24 990、热切 330/660/990、Pause→Start 已测通过；补测弱信号/ACL 忙时发送失败
   重试、48k/16 与 96k/16 档位回归。
2. LHDC 192k/24 已移除，不再回归；96k/24 全码率旧构建已测通过，耳机回来后补测
   96k/24 900/1000 长时长/内容边界、legacy NVS code4 迁移和 WebUI/TUI 主机格式清理。
3. 长播 AAC-ELD / AAC-LC / SBC / LHDC 96k/24（>1 小时）与多次重连，确认之前偶发的
   `push_drops=16320` 不再出现。
4. 如需验证 `factory`：先备份 NVS 分区，再执行 factory 并确认启动后 NVS 清空、重新配对正常。
5. 跑 USB 16/24-bit 主机格式不匹配/恢复、24-bit codec 收到 16-bit 主机 PCM 的兜底与重连；
   确认主机时钟范围只有 4 档且 192k 请求被拒绝。

### P1：结构性改进

1. **LHDC 热函数 IRAM 覆盖**：当前 `.iram1.lhdc`（15,232 B，9 个热函数集合不变）包含
   编码/去交织入口，但 `lhdc_enc_encode`、`kf_bfly3/4`、`arith` 等每帧调用函数仍在 flash；
   若 96k/24 长测出现 I-cache 抖动，可在 IRAM 余量允许时继续迁移并跑 `lhdcbench` 对比。
2. **前端协议共享**：WebUI/TUI 仍各自维护协议解析与端口发现，可抽出
   `user/tools/usbpods_common/` 减少漂移。
3. **`tasks` 快照极小 TCB 窗口**：现已在系统状态返回后立即拷贝 name/core，但返回至拷贝
   完成仍有理论删除窗口；彻底解决需调度锁或受保护任务列表配置。
4. **TUI PipeWire 调用异步化**：主机格式切换的 `pw-cli`/`pw-metadata` 子进程仍在 curses
   主循环同步执行（超时已限制，节点缺失不再修改全局时钟）；可改为后台线程。
5. **栈/ISR 余量遥测**：编码任务已有退出 HWM 日志、LHDC 初始化打印 HWM；USB/console/
   settings/status_led 与 `xIsrStack` 尚无周期遥测，可纳入 `tasks`/`metrics`。
6. **遗留兼容层清理**：`a2dp_engine.h`/`btstack_avdtp_source.h` legacy 占位、
   `pico_compat.c` 旧 queue、`algorithm/resamp44/` 未参与构建；确认无依赖后归档/删除。
7. **WebUI 访问控制**：当前随机令牌只保护 `POST /api/action`（防跨站提交），页面与只读
   GET 不鉴权，已在文档和启动警告说明；若需要局域网远程访问，应加反代认证或额外口令，
   不要直接暴露 `--listen 0.0.0.0`。

### P2：产品扩展

1. 硬件编解码/加速器可行性（先确认 S31 SDK 是否有可用硬件编码器；当前软件编码满足预算）。
2. 空闲资源上的 LVGL/方屏/触摸交互：先完成 P0 回归；音频/蓝牙实时路径保持独立核心/优先级。
3. 方屏副机底板原理图/PCB：按 [companion-board-plan.md](companion-board-plan.md) 与
   [pinout.html](pinout.html) 做电气检查后打样。
4. 44.1k/24、44.1k/16 等 LHDC profile 已在旧构建实测通过；44.1k/1000 仍自动降为 900。
