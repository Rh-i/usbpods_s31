# ESP32-S31 USB 蓝牙声卡移植方案（第一版）

> 版本：2026-12-06  
> 范围：ESP32-S31 单芯片 USB 蓝牙声卡 dongle；无屏、无 SD、无 Wi-Fi/AI；第一版只做 USB 声卡形态。  
> 边界：本文覆盖架构设计（第 1–6 章）与工程实施（第 7–12 章，含里程碑、测试、风险与许可证）。  
> 基准：本方案以 [`rh_plan/01-S31-USB声卡方案.md`](../../../rh_plan/01-S31-USB声卡方案.md)（2026-12-01）为背景，但按 2026-12-06 确认的第一版范围收窄；02/03 与 `rk3506设计.md` 只作为历史背景，不进入本方案。  
> 标注约定：**无标注** = 官方数据手册、公开源码或本仓库代码可直接核对；**[待实测]** = 必须在 S31 样机上验证；**[待确认]** = 需要产品/项目侧拍板，本文给出默认值。  
> 代码引用：`file:line` 均相对于仓库根目录 `/home/rh/AAA/Obsidian/MP4/RP2350B/USBPods-Pico2W`。行号会随代码演进漂移，移植时以函数名和文件为准。

---

## 1. 目标、范围、非目标、假设、待确认项

### 1.1 产品目标

一根插在电脑上的 USB 蓝牙声卡 dongle：

- 电脑把它识别为一个 USB 复合设备：UAC2 声卡、CDC ACM 串口、HID 消费类设备同时存在；
- 电脑播放的 48 kHz / 16 bit / 两声道 PCM 经 USB 进入 dongle，由 dongle 编码成 SBC 或 AAC-LC，再通过经典蓝牙 A2DP Source 送到耳机；
- 耳机上的播放/暂停、上一首、下一首、音量键经 AVRCP 收到后，由 dongle 转成 USB HID 消费类报告发给电脑；
- 电脑通过同一个 USB 连接上的 CDC 串口，用文本命令完成扫描、配对、连接、断开、遗忘、状态查询和设置；
- 设备无屏幕、无 SD 卡、无 Wi-Fi、无 AI 功能，由 USB 母线供电。

第一版的核心判断是：**蓝牙侧复用现有 A2DP/AVDTP 发送引擎、codec 注册表和 flush/PB 策略；USB 侧先评估 `usb_device_uac`，默认移植现有 TinyUSB UAC2 类并重做复合描述符，G1 决策门再定 A/B；平台层从 pico-sdk/裸机重写为 ESP-IDF/FreeRTOS。**

### 1.2 第一版范围（必须实现）

| 领域 | 第一版必须实现 | 关键约束 |
|---|---|---|
| USB 设备 | UAC2 + CDC ACM + HID 消费类，三者同时枚举、同时存在 | 单配置；HS 为主，提供 FS other-speed 描述符；总线供电 |
| UAC2 音频 | 两声道、只播放、不录音；48 kHz / 16 bit | 枚举时只声明 48 kHz 一档；不做运行时换档 |
| CDC | 标准 ACM 串口，文本控制台 | Windows 10/11 用 `usbser.sys`，Linux 为 `ttyACM`；115200 8N1 只是名义参数 |
| HID | 消费类媒体键，report ID 1 | 只保留 Consumer Control；删除 WebHID/厂商集合 |
| 蓝牙角色 | 经典蓝牙 A2DP Source；AVRCP Target + Controller | 不做 HFP、不做多点、不做手机中继 |
| 码流 | SBC + AAC-LC；AAC-LC 优先，SBC 回退 | 48 kHz / 16 bit / 立体声；LDAC、AAC-ELD、LHDC、aptX 不构建 |
| 蓝牙操作 | inquiry 扫描、配对、连接、断开、遗忘、开机回连 | 单耳机；建议 2 个可回连槽位 + 8 条历史记录 |
| 控制通道 | CDC 文本控制台 | 第一版不做 Qt、不做 `A5 5A` 二进制帧、不做 Web UI |
| 设置存储 | NVS 保存 codec 开关、回连开关、音量、设备列表、flush 阈值 | 链路密钥由 BTstack TLV over NVS 保存 |
| 目标系统 | Windows 10 1703+ / Windows 11、主流 Linux（内核 5.x+） | macOS、游戏机、UAC1 旧主机不在第一版 |
| 平台 | ESP-IDF v6.1.x（S31 preview）、BTstack v1.8.3、TinyUSB/esp_tinyusb | S31 仍是 preview target，必须锁定 IDF tag |
| 硬件 | ESP32-S31-WROOM-3-N16R16V，16 MB Flash + 16 MB PSRAM，板载天线 | USB 2.0 HS OTG，片内 UTMI PHY；USB 母线供电 |

### 1.3 非目标（第一版不做）

| 不做 | 处理/原因 |
|---|---|
| UAC1 | 目标只有 Windows 10 1703+/11 与 Linux；不构建 `src/tinyusb/uac1_device.c`，不保留 UAC1 配置 |
| 44.1 kHz | 第一版固定 48 kHz；主机侧由操作系统重采样。`src/resamp44.c` 不编译 |
| 96 kHz / 24 bit / 32 bit、192 kHz | 删除高采样率/高位深通路和对应缓冲 |
| 录音方向、麦克风、I2S 输入/输出 | UAC2 只做播放；无 I2S、无 DAC、无麦克风 |
| LDAC、AAC-ELD、LHDC V5、aptX/aptX HD | 不移植编码器、不做授权、不做码率档位；只保留 `codec_registry` 和构建开关扩展点 |
| HFP、SCO 通话、PBAP、多点连接 | 只做 A2DP 音乐声卡 |
| BLE、LE Audio、Wi-Fi、802.15.4、AI 语音 | 射频只服务经典蓝牙；删除 Wi-Fi 初始化 |
| 屏幕、触摸、LVGL、SD 卡、文件系统、本地音乐解码 | 无屏、无 SD |
| Qt 上位机、WebHID/WebUSB、AACP、手机中继、授权/license、Full 版功能 | 仓库是 Lite 版，这些是空实现或 Full 功能；第一版不链接 |
| `A5 5A / ver / type / seq / len / payload / CRC16` 二进制协议 | 第一版用 CDC 文本控制台；二进制协议留给后续 Qt/上位机阶段 |
| OTA/DFU/Web 升级 | 第一版用 esptool/USB Serial-JTAG 或 CDC 命令预留；不做无线升级 |
| macOS、PS5/Switch、KVM/游戏机兼容 | 不在第一版目标；不承诺 UAC1 |
| 低延迟游戏模式（<100 ms） | 第一版以稳定性优先；A2DP 本身 100–200 ms 不可控 |

### 1.4 假设

| 项 | 假设 | 影响 |
|---|---|---|
| 主控/模组 | ESP32-S31-WROOM-3-N16R16V；双核 RISC-V 320 MHz、512 KB SRAM、16 MB PSRAM、16 MB Flash、板载 PCB 天线 | 若实际为 N8R8 或其他 PSRAM 容量，缓冲/日志预算要重算 |
| USB | 芯片自带 USB 2.0 HS OTG（480 Mbit/s），片内 UTMI 高速 PHY；只有一组 OTG D+/D−；另有独立 USB Serial/JTAG | 不需要外部 ULPI；HS 为主，FS/LS 通过同一 PHY；USB Serial/JTAG 只做调试/烧录 |
| 蓝牙 | 经典 BR/EDR + BLE 5.4；Class 1；最多 7 条 ACL；A2DP 走 ACL | 第一版只用 BR/EDR；不做 BLE |
| 供电 | USB 母线 5 V，板级 3.3 V；蓝牙发射 + CPU/PSRAM 峰值按 500 mA 级预留 | 峰值若超过 500 mA，需要重新评估连接器/线缆/电源 |
| SDK | ESP-IDF v6.1.x（优先 v6.1.1），S31 为 preview target，使用 `idf.py --preview set-target esp32s31` | IDF 版本变动可能改 Kconfig/API；必须锁 tag |
| 蓝牙栈 | BTstack v1.8.3，Classic-only，out-of-tree 接入 ESP-IDF | BTstack 商业许可需单独确认 |
| 编码器 | FDK-AAC 2.0.3（仓库现成），RISC-V 交叉编译；SBC 用 BTstack 内置编码器 | FDK 的 RISC-V 性能/内存要在样机上实测 |
| USB 描述符 | 单配置；`bcdUSB=0x0200`；HS 配置 + FS other-speed；UAC2 只声明 48k/16/2ch；adaptive 基线，feedback EP 预留 | Windows 对 HS-capable 设备的 qualifier 敏感 |
| 蓝牙拓扑 | 同一时刻只连接一台耳机；A2DP + AVRCP 共享一条 ACL | AVDTP 连接数、L2CAP 通道数按单链路裁剪 |
| 控制台 | CDC 文本行命令；115200 8N1 名义参数；`\n` 结尾；单行 ≤128 B | 不做二进制帧；不做 Qt |
| 存储 | NVS 保存应用设置；BTstack TLV 保存链路密钥；不做 RP2350 设置迁移 | 重新配对即可 |
| 构建 | `USBPODS_S31_V1` 构建开关；UAC1/ELD/LDAC/LHDC/relay/HFP/WebHID 全部不编译 | 减少代码体量和链接依赖 |

### 1.5 待确认项

以下问题不阻塞第 2–6 章的架构设计；括号内是本文采用的默认值。确认后只需改对应小节，不需要重写整体方案。

| # | 问题 | 本文默认 | 影响 |
|---|---|---|---|
| Q1 | USB 形态用 USB-A 直插还是 USB-C？是否需要 RGB 状态灯或实体配对键？ | USB-A 直插、板载天线；RGB 可选、实体键可选 | 外壳、CC 电阻、ESD、BOM、天线净空 |
| Q2 | VID/PID、产品名、序列号规则？是否沿用 “USBPods” 品牌？ | 原型用台架 VID/PID；量产自有或 Espressif 授权 VID/PID；产品名 “USBPods S31”（暂定） | Windows 按 VID/PID/bcdDevice 缓存描述符；品牌/驱动/升级工具 |
| Q3 | BTstack 是否商用？是否已安排 BlueKitchen 商业许可？ | 先按 BTstack 设计；若不能商用，第一版切 Bluedroid/`esp_bt_audio` | 直接决定蓝牙栈和 A2DP 引擎复用程度 |
| Q4 | AAC-LC 编码器用现有 FDK-AAC 还是 Espressif `esp_audio_codec`？ | FDK-AAC，复用 `codec_aac.c`；若 RISC-V 实时性不达标再换 | CPU/内存、LATM 打包、许可 |
| Q5 | 第一版配对设备数量：2 个槽位还是 8 台列表？ | 2 个可回连槽位 + 8 条历史记录 | NVS 结构、控制台列表、回连策略 |
| Q6 | 无屏配对确认：Just Works 自动完成，还是数字比较在 CDC 控制台输入 `y/n`？ | 默认 Just Works；需要数字比较时由控制台显示并等待确认 | SSP IO capability、配对成功率和安全性 |
| Q7 | UAC2 同步方式：adaptive 基线，还是第一版就做 async + 显式反馈？ | adaptive 基线，feedback EP 预留；若要求连续播放 >1 h 无丢帧，建议第一版直接做 async | USB 描述符、feedback 端点、长跑漂移 |
| Q8 | HS 音频端点用 `bInterval=4`（1 ms 一包，196 B）还是 `bInterval=1`（125 µs，28 B）？ | `bInterval=4`，1 ms 一包；`bInterval=1` 作为后续低延迟优化 | DWC2 ISO 调度、PTI、Windows/Linux 兼容性 |
| Q9 | CDC 控制台用“行命令”还是沿用现有单键菜单？ | 行命令（`scan`、`pair`、`status` 等），单键快捷方式可选 | 可脚本化、测试效率、未来 Qt 协议 |
| Q10 | 固件升级路径：esptool、USB Serial-JTAG、CDC 命令还是 USB DFU？ | 第一版 esptool/USB Serial-JTAG；预留 CDC `reboot dfu` | 外壳开孔、测试点、生产流程 |
| Q11 | 是否需要 44.1 kHz 兼容档？ | 不做；主机侧重采样到 48 kHz | 省掉 `resamp44.c` 和 44.1 路径 |
| Q12 | 第一版是自用/开源，还是对外销售？是否需要 BT SIG、USB-IF、FCC/CE？ | 按原型/自用设计；认证另行评估 | AAC 专利、BTstack 商业许可、USB-IF、射频认证 |
| Q13 | 是否接受 ESP-IDF v6.1.x 的 S31 preview 状态？是否保留 RP2350 双芯片 fallback？ | 接受 preview 并锁 tag；RP2350 只作技术兜底、不作产品路线 | 进度风险、工具链稳定性 |
| Q14 | 16 MB PSRAM 的具体型号/位宽？USB VBUS 检测、ESD、天线净空是否已锁定？ | 按 WROOM-3-N16R16V 设计；VBUS 检测按 IDF 要求加 | 硬件改板风险 |

### 1.6 与 `rh_plan/01` 的取舍

| `rh_plan/01` 的内容 | 本文处理 | 理由 |
|---|---|---|
| USB 复合设备 UAC2 + CDC + HID | 保留 | 第一版核心约束 |
| Qt 上位机负责全部交互 | 改为 CDC 文本控制台 | 第一版不做 Qt；文本控制台足够完成配对/状态/设置 |
| 码流 SBC + AAC + LDAC，aptX 实验分支 | 裁剪为 SBC + AAC-LC | 第一版只做 USB 声卡；LDAC/aptX 后续 |
| 48/16 到 96/32 档位握手、两种换档模式 | 删除，固定 48/16 | 固定格式后不需要运行时换档，也不需要重新枚举 UX |
| 8 台配对设备 | 建议 2 个可回连槽位 + 8 条历史记录 | 现有 Lite 只有 2 槽位；存储预留 8 条，后续可扩展 |
| `A5 5A` 二进制帧协议 | 删除/后置 | 与 CDC 文本控制台冲突；二进制协议留给 Qt 阶段 |
| I2S 输入、纯 UART dongle 退化形态 | 删除 | 第一版只做 USB 声卡 |
| 蓝牙发送引擎主体保留、平台层重写 | 保留 | 方向正确；`btstack_avdtp_source.c` 的 slot/pump/AVDTP 骨架可复用 |
| USB 声卡约 1400 行重写、esp_tinyusb 没有音频类 | 改为“先评估 `usb_device_uac`，再移植现有 UAC2 类” | `usb_device_uac` 有 UAC2/HS，但 audio-only；不能直接当复合方案 |
| 自动冲刷/增强冲刷/PB 标记/200 ms 重测 | 保留 | 弱链路“短暂空洞但不断连”的关键；S31 控制器行为必须重标 |
| 单芯片可行、难度中等偏高 | 保留并下调 | 第一版去掉 LDAC/96k/Qt，负载更轻；但 USB HS 复合、BTstack S31 端口、AAC RISC-V 仍是主要工作量 |

---
## 2. 总体架构

### 2.1 架构原则

1. **单芯片、双核、职责分离**：S31 的蓝牙控制器固定在 core 0；BTstack 主机、A2DP/AVDTP 发送泵和 SBC/AAC 编码放在 core 1 的 BTstack run loop 任务；TinyUSB、CDC 控制台、设置提交放在 core 0。跨核只通过 PCM slot 队列、命令队列和事件队列通信。
2. **USB 与蓝牙用缓冲解耦**：USB 回调只把 PCM 推进 `audio_slot` 池，绝不做编码、打印、BTstack 调用；编码和发送由 BTstack 定时器按自己的节拍取数据。这样 USB 的 1 ms 节拍和 A2DP 的 5–10 ms 节拍互不阻塞。
3. **BTstack 单线程**：所有 `hci_*`、`l2cap_*`、`avdtp_*`、`a2dp_*`、`avrcp_*` 调用只在 BTstack run loop 任务里执行。USB 任务、控制台任务、设置任务要操作蓝牙时，一律走命令队列 + `btstack_run_loop_execute_on_main_thread()`。
4. **codec 注册表是唯一扩展点**：第一版注册表只保留 `codec_aac_ops` 和 `codec_sbc_ops`，顺序 AAC → SBC；SBC 永远最后、不可关闭。后续加 LDAC/AAC-ELD/LHDC 时只新增 `codec_xxx.c` 和注册表一行，不改 transport。
5. **热路径不分配内存**：FDK 编码器在 SET_CONFIGURATION 接受时一次性打开/初始化；编码循环里不再 `malloc`。USB/BT DMA 缓冲、slot 池、任务栈放内部 SRAM；PSRAM 只放非 DMA、非实时数据。
6. **第一版从简**：不拆独立编码任务，不做运行时换档，不做 UAC1，不做 feedback（但预留端点/描述符开关），不做低延迟游戏模式。

### 2.2 分层框图

```text
┌────────────────────────────── 电脑 ──────────────────────────────┐
│ Windows 10/11 或 Linux：UAC2 声卡 + CDC ACM 串口 + HID 消费类     │
└───────────────┬──────────────────────────────────┬───────────────┘
                │ USB 2.0 HS（复合设备，480 Mbit/s） │
┌───────────────▼──────────────────────────────────▼───────────────┐
│ ESP32-S31                                                        │
│                                                                  │
│  TinyUSB 设备栈（DWC2 HS，RHPORT0）                               │
│   ├─ UAC2 OUT（48k/16/2ch，192 B/ms）──► audio_slot 池            │
│   ├─ UAC2 中断 IN（音量/静音状态）                                 │
│   ├─ CDC ACM ◄──► 文本控制台（命令/事件）                          │
│   └─ HID IN ◄── AVRCP 按键事件                                    │
│                                                                  │
│  audio_slot 池（free/ready 队列，SBC 64×512 B / AAC 8×4096 B）     │
│         │                                                        │
│         ▼                                                        │
│  BTstack run loop 任务（core 1）                                  │
│   ├─ A2DP/AVDTP 发送泵（5 ms 节拍，samples_ready 信用）            │
│   ├─ codec 注册表：AAC-LC → SBC                                  │
│   │    ├─ AAC-LC：FDK-AAC，1024 samples/帧，LATM                  │
│   │    └─ SBC：BTstack 内置编码器，128 samples/帧                 │
│   ├─ AVRCP Target/Controller                                     │
│   └─ RTP 打包 / can-send-now / 恢复逻辑                           │
│         │ HCI ACL                                                │
│         ▼                                                        │
│  BTstack ESP32 VHCI 传输 ◄──► S31 蓝牙控制器（core 0）             │
│                                                                  │
│  NVS：应用设置 + BTstack TLV 链路密钥                              │
│  CDC 控制台 / 设置任务 / LED / 监控                                │
└───────────────┬──────────────────────────────────────────────────┘
                │ 经典蓝牙 A2DP（EDR）
         ┌──────▼──────┐
         │  蓝牙耳机    │
         └─────────────┘
```

### 2.3 模块职责与第一版处理

| 层 | 模块/现有文件 | 职责 | 第一版处理 |
|---|---|---|---|
| L0 启动/板级 | `src/main.c` | Pico 时钟、电压、看门狗、无线探测、主循环、500 µs USB 节拍 | **重写**为 `main/app_main.c`：ESP-IDF 启动、NVS、BT 控制器、BTstack、USB、任务创建 |
| L1 USB 设备 | `src/tinyusb/uac.c` | UAC2 请求、Clock Source、Feature Unit、音量/静音、RX 回调、HID 键队列 | **保留类逻辑，改平台接口**；删除 WebHID、connmode 2/3、UAC1 分支 |
| L1 USB 描述符 | `src/tinyusb/usb_descriptors.c/.h`、`tusb_config.h` | 设备/配置/字符串、UAC2/CDC/HID 描述符、端点 | **重做复合描述符**：单 UAC2 配置，HS + FS other-speed，删 UAC1/WebUSB/厂商 HID |
| L1 CDC | `src/tinyusb/usb_serial.c` | 非阻塞 `printf` 环形缓冲、CDC 输入 | **保留环形缓冲思路**，改 FreeRTOS 临界区；删 UART 镜像/1200 bps BOOTSEL（S31 用 USB Serial-JTAG） |
| L2 PCM 暂存 | `src/btstack/btstack_avdtp_source.c` | 16 槽 PCM 池、free/ready 队列、USB 软件音量、EP 关闭冲刷 | **保留 push/pop/flush 语义**；槽池改为按时间统一 170 ms（SBC 64×512 B、AAC 8×4096 B）；并发改 FreeRTOS |
| L3 编解码 | `src/btstack/codec/codec.h`、`codec_registry.c`、`codec_sbc.c`、`codec_aac.c` | 统一 `codec_ops_t`，SBC/AAC-LC | **SBC 全文件复用**；AAC 逻辑复用，FDK 重编 RISC-V；注册表裁到 AAC → SBC |
| L4 A2DP/AVDTP | `src/btstack/btstack_avdtp_source.c` | 发送节拍、RTP 时间戳、缓存/节奏、恢复、AVDTP 事件 | **保留骨架**；删 Pico 依赖、Core1 ELD、LDAC/LHDC/relay/HFP 分支；`l2cap_set_flushable_local_cid` 保留 |
| L5 蓝牙控制 | `src/btstack/btstack_hci.c` | HCI 事件、扫描/配对/回连、链路键、本地名 | **保留状态机**；删 Pico watchdog/LED/CYW43 tx power/relay 归属；链路键改 NVS |
| L6 控制面 | `src/console.c`、`src/settings.c` | 按键菜单、设置持久化、音量映射 | **重写控制台为 CDC 行命令**；设置存储改 NVS，保留 RAM 缓存 + dirty + 防抖语义 |
| L6 状态 | `src/pico_w_led.c` | RGB 状态灯、settings shim | LED 部分改 ESP-IDF RMT/LEDC；settings shim 必须迁到 `settings.c` 或板级层，不能随 LED 一起丢 |
| 构建 | `CMakeLists.txt`、`btstack_config.h` | Pico SDK、源码列表、板卡选择、补丁检查 | **重写为 ESP-IDF CMake**；BTstack out-of-tree；FDK 作为组件；删 UF2/网页发布 |
| 补丁 | `sdk-patches/btstack-usbpods.patch` | flush 不断链、按 CID PB、SSRC=0、AVDTP reject 诊断 | **移植到 BTstack v1.8.3**；HFP-AG 补丁不需要；TinyUSB RP2040 补丁不需要 |
| 桩 | `src/lite_stubs.c` | AAP/relay/license/WebHID 空实现 | 第一版不需要；新工程直接不链接这些模块，必要时保留空函数避免 transport 大改 |

### 2.4 PCM 下行数据流（电脑 → 耳机）

```text
① 主机 UAC2 OUT
   48 kHz × 2 ch × 2 B = 192 B/ms；HS bInterval=4 时每 1 ms 一个 196 B 包
   TinyUSB 回调 tud_audio_rx_done_pre_read_cb()（src/tinyusb/uac.c:862）
        │ tud_audio_read(spk_buf, n)
        ▼
② audio_slot_push_samples(src, stereo_pairs)
   （src/btstack/btstack_avdtp_source.c:880）
   - 按 slot_frame_int16 切块；SBC 128 samples、AAC 1024 samples
   - 半满块留在 filling_slot_idx；满块进 ready_queue
   - 队列满：丢最旧 slot，计数 usb_slot_push_drops
        │
        ▼
③ BTstack 5 ms 发送节拍
   avdtp_audio_timeout_handler_inner()（:1874）
   - 按墙钟补 samples_ready += elapsed_ms × 48000 / 1000（:2236-2244）
   - 上限 50 ms 或 4×codec 帧，防止暂停后无限累积（:2252-2270）
        │
        ▼
④ codec fill
   SBC：fill_sbc_audio_buffer()（src/btstack/codec/codec_sbc.c:82）
        - 每次取 128 samples，编码成 SBC 帧，写入 codec_storage[1+count]
        - 首字节是 A2DP SBC payload header（帧数）
   AAC：codec_fdk_fill()（src/btstack/btstack_avdtp_source.c:1324）
        - 每次取 1024 samples，FDK aacEncEncode() 输出 LATM/MCP1
        - 一个 RTP 放一个 AAC AU；rtp_timestamp += 1024
        │
        ▼
⑤ can-send-now 门控 + 发送
   a2dp_source_stream_endpoint_request_can_send_now()
   → AVDTP_SUBEVENT_STREAMING_CAN_SEND_MEDIA_PACKET_NOW（:3214）
   → a2dp_demo_send_media_packet()（:666）
   → codec send()（SBC codec_sbc.c:60；AAC codec_aac.c:86）
   → a2dp_source_stream_send_media_payload_rtp()
        │
        ▼
⑥ RTP → L2CAP → HCI ACL → VHCI → S31 控制器 → 耳机
```

关键点：

- **USB 是主机推给设备，蓝牙是设备按节拍推给耳机**；两者通过 slot 池解耦。
- **codec 不直接读 USB 缓冲**，只从 slot 池取数据；这样 USB 抖动不会直接变成蓝牙发送抖动。
- **不同 codec 的帧长不同**，slot 大小在 SET_CONFIGURATION 接受后按 codec 重新配置（`audio_slot_queue_configure_with_count()`）。
- **AAC 的编码时机**：现有实现是“有 1024 samples 且 `codec_storage_count == 0` 时编码一帧，然后请求发送”；SBC 是“填到接近 MTU 再请求发送”。第一版保持这个门控。

### 2.5 控制数据流

| 方向 | 路径 | 关键函数/文件 |
|---|---|---|
| 电脑音量/静音 → 耳机 | UAC2 Feature Unit SET → `volume[]/mute[]` + `need_change_bt_volume` → `audio_control_task()` → `set_bt_volume()` → AVRCP absolute volume | `src/tinyusb/uac.c:480-521,964-1045`；`btstack_avdtp_source.c:3439` |
| 耳机音量 → 电脑 | AVRCP 绝对音量回调 → `is_bt_sink_volume_changed` → `audio_control_task()` 更新 `volume[0]` → UAC2 中断 EP `tud_audio_int_write()` | `src/tinyusb/uac.c:1004-1033` |
| 耳机按键 → 电脑 | AVRCP Target 收到 play/pause/next/prev → `usb_hid_consumer(usage)` → HID 队列 → `hid_media_task()` → `tud_hid_report()` | `src/tinyusb/uac.c:156-223` |
| CDC 命令 → 固件 | CDC RX → 行缓冲 → 控制台任务解析 → 命令队列 → BTstack 任务执行 → `OK`/`ERR`/`EVT` 回写 | `src/tinyusb/usb_serial.c:100-180`；`src/console.c:303-434` |
| 设置变更 → NVS | 任意任务改 RAM 缓存 + `settings_mark_dirty()` → 设置任务 200 ms 防抖 → `nvs_set_blob()`/`nvs_commit()` | 现有语义见 `src/settings.c:261-297`；S31 改 NVS 后端 |
| 配对/连接事件 → 控制台 | HCI/AVDTP 事件 → 事件队列 → 控制台任务打印 `EVT ...` | `src/btstack/btstack_hci.c:217-513`；`btstack_avdtp_source.c:2680-3408` |

#### 2.5.1 CDC 文本控制台命令

第一版使用行命令，`\n` 结尾，单行 ≤128 B，大小写不敏感。同步命令返回 `OK`/`ERR <code>`；异步事件用 `EVT ...` 主动上报。

| 命令 | 参数 | 作用 |
|---|---|---|
| `help` | — | 打印命令列表 |
| `status` | — | 固件版本、连接状态、耳机名称/地址、codec、采样率、音量、RSSI（可选） |
| `stats` | — | 计数器、栈/heap 水位、flush 统计 |
| `scan` | — | 开始经典蓝牙 inquiry（约 10 s） |
| `scan stop` | — | 停止扫描 |
| `list` | — | 列出 2 个槽位 + 8 条历史记录 |
| `pair <mac>` | 6 字节地址 | 配对并连接；失败返回错误码 |
| `pair confirm <code>` / `pair cancel` | 数字比较 | 确认/取消 SSP |
| `connect <mac>` | 6 字节地址 | 连接已配对设备（一次性，不占槽位） |
| `disconnect` | — | 断开当前链路 |
| `forget <mac>` | 6 字节地址 | 删除链路密钥、槽位和历史记录 |
| `codec aac on` / `codec aac off` | — | 下次连接是否允许 AAC-LC；SBC 永远启用 |
| `reconnect on` / `reconnect off` | — | 开机/断链自动回连 |
| `vol <0-127>` | 0–127 | 设置 AVRCP 绝对音量 |
| `flush <ms>` | 0–1280 | 设置自动冲刷超时；0=关闭 |
| `reboot` | — | 重启 |
| `factory` | — | 恢复出厂：清 NVS 应用设置 + 链路密钥 |

异步事件示例：

```text
EVT SCAN 11:22:33:44:55:66 -62 WH-1000XM5
EVT SCAN_END
EVT CONN CONNECTED 11:22:33:44:55:66
EVT CODEC AAC 192
EVT AVRCP PLAY
EVT DISC 11:22:33:44:55:66 reason=0x13
EVT ERR NVS
```

#### 2.5.2 NVS schema

| namespace | key | 类型 | 内容 |
|---|---|---|---|
| `usbpods` | `cfg` | blob | `{magic, version, flags, volume, last_dev[6], flush_ms, reserved}` |
| `usbpods` | `devs` | blob | 8 × `{mac[6], name[24], flags}`，MRU 顺序 |
| `btstack` | BTstack TLV | blob | 链路密钥、设备 DB；由 `btstack_tlv_esp32` 管理 |

`cfg.flags` 第一版至少包含：

- `AAC_EN`：允许 AAC-LC（默认 1）；
- `RECONNECT_EN`：开机/断链回连（默认 1）；
- `SWVOL_EN`：耳机不支持绝对音量时用软件音量（默认 0，探测后自动置 1）；
- `CONSOLE_ECHO`：CDC 回显（默认 0）；
- `LED_EN`：RGB 状态灯（默认 1，若硬件无灯则忽略）。

版本迁移：`version` 不匹配时用默认值覆盖未知字段；不做 RP2350 设置迁移；`factory` 清空 `usbpods` namespace 并删除 BTstack TLV 中的链路密钥。

### 2.6 与现有 RP2350 架构的差异

| 现有（RP2350B + CYW43439） | S31（ESP-IDF/FreeRTOS） | 处理 |
|---|---|---|
| 裸机 `main()` + 500 µs 定时器中断跑 `tinyusb_task()`（`src/main.c:267-279,507-508`） | TinyUSB 独立任务 `usb_task`，循环 `tud_task()` | 删除 Pico repeating timer；DWC2 中断 + 任务 |
| BTstack 整个 run loop 跑在 CYW43 后台 IRQ（`CMakeLists.txt:224-233`） | BTstack run loop 任务，core 1 | 原先“同上下文串行”的并发论证失效；push/flush 必须加锁 |
| Core 1 ELD 编码循环（`btstack_avdtp_source.c:1025-1113`） | 第一版不启动 Core1；编码在 BTstack 任务内 | 删除 `core1_encoder_active` 和 encoded_frame 队列，或保留为空扩展 |
| `pico/util/queue` + `hardware/sync` 临界区 | FreeRTOS queue/SPSC 环 + `portMUX_TYPE` | slot 池、CDC 环、设置缓存都要改 |
| `watchdog_hw->scratch[]` 取证 | ESP-IDF `esp_task_wdt` + coredump + 计数器 | 保留阶段标记思路，换实现 |
| 裸 Flash 4 KB 扇区设置存储 + BTstack TLV 最后 2 扇区 | NVS + BTstack TLV over NVS | 设置结构重定义；删除 JEDEC/QE/XIP |
| Pico SDK / arm-none-eabi | ESP-IDF / riscv32-esp-elf | 构建系统、启动、链接脚本全部重写 |
| UAC2 + UAC1 双配置（`usb_descriptors.c`） | 单 UAC2 配置 + FS other-speed | 删除 UAC1 app driver 和配置 B |
| 500 µs USB 节拍、20 ms 按键定时器 | 1 ms USB SOF、5 ms 音频泵、200 ms 设置防抖 | 时基统一到 `esp_timer_get_time()`/FreeRTOS tick |

### 2.7 工程结构建议

```text
s31-usbpods/
├── CMakeLists.txt                 # ESP-IDF 顶层
├── sdkconfig.defaults
├── partitions.csv                 # factory + nvs + coredump
├── components/
│   ├── btstack/                   # out-of-tree，BTSTACK_ROOT
│   ├── btstack_config/
│   │   └── include/btstack_config.h
│   └── fdk-aac/                   # 3rd-party/fdk-aac 的 RISC-V 构建
└── main/
    ├── CMakeLists.txt
    ├── app_main.c                 # 启动顺序、任务创建
    ├── board/
    │   ├── board.c/.h             # GPIO、LED、VBUS 检测
    │   └── usb_phy.c              # S31 USB PHY 初始化
    ├── usb/
    │   ├── uac2.c                 # 从 src/tinyusb/uac.c 移植
    │   ├── usb_descriptors.c/.h   # 新复合描述符
    │   └── usb_serial.c           # CDC 环形缓冲
    ├── bt/
    │   ├── btstack_hci.c          # 从 src/btstack/btstack_hci.c 移植
    │   ├── btstack_avdtp_source.c # 从 src/btstack/btstack_avdtp_source.c 裁剪
    │   ├── a2dp_engine.h
    │   └── codec/
    │       ├── codec.h
    │       ├── codec_registry.c
    │       ├── codec_sbc.c
    │       └── codec_aac.c
    ├── console/
    │   └── console.c              # 行命令解析
    ├── settings/
    │   └── settings.c/.h          # NVS 后端
    └── diag/
        └── stats.c                # 计数器、栈水位、heap 水位
```

BTstack 不复制进 IDF 的 `components/`，用环境变量 out-of-tree：

```bash
export BTSTACK_ROOT=/path/to/btstack
export IDF_PATH=/path/to/esp-idf
idf.py --preview set-target esp32s31
idf.py build
```

BTstack 的 `port/esp32/project-skeleton/CMakeLists.txt` 已经展示 `BTSTACK_ROOT` + `BTstack_project.cmake` 的用法；S31 复用同一套，只需补第 4 章的端口补丁。

### 2.8 第一版构建开关

| 开关 | 第一版值 | 说明 |
|---|---|---|
| `USBPODS_S31_V1` | 1 | 启用 S31 第一版裁剪；关闭 UAC1/ELD/LDAC/LHDC/relay/HFP/WebHID |
| `USBPODS_LITE` | 不定义 | 新工程不链接 `lite_stubs.c`；直接不编译 Full 模块 |
| `HAVE_AAC_FDK` | 1 | 启用 AAC-LC 路径；必须 target-wide 定义，不能只给某个文件 |
| `CFG_TUD_AUDIO` | 1 | UAC2 |
| `CFG_TUD_CDC` | 1 | CDC ACM |
| `CFG_TUD_HID` | 1 | 消费类 HID |
| `CFG_TUD_VENDOR` | 0 | 不做 WebUSB/WebHID |
| `CFG_TUD_AUDIO_ENABLE_FEEDBACK_EP` | 0（第一版） | adaptive 基线；切 async 时改 1 |
| `ENABLE_CLASSIC` | 1 | BTstack Classic |
| `ENABLE_BLE` | 0 | 第一版不用 BLE |
| `ENABLE_L2CAP_ENHANCED_RETRANSMISSION_MODE` | 1（待实测） | 现有工程启用；若 S31 控制器/ERTM 有问题，A2DP 不依赖它，可关 |
| `ENABLE_HFP_WIDE_BAND_SPEECH`、`ENABLE_SCO_OVER_HCI` | 0 | 不做 HFP |
| `MAX_NR_AVDTP_CONNECTIONS` | 1 | 单耳机 |
| `MAX_NR_AVDTP_STREAM_ENDPOINTS` | 3 | 第一版 AAC/SBC 两个，留 1 个余量 |
| `MAX_NR_L2CAP_CHANNELS` | 6 | AVDTP 信令/媒体、AVCTP、SDP 临时通道，留余量 |
| `MAX_NR_CONTROLLER_ACL_BUFFERS` | 8（待实测） | 按 S31 `Read_Buffer_Size` 回读调整 |
| `HCI_HOST_ACL_PACKET_NUM` | 8 | 主机侧流控 credit；内存够可升到 12 |

---
## 3. USB 复合设备（UAC2 + CDC + HID）

### 3.1 S31 USB 能力与约束

| 项目 | 事实 | 对第一版的意义 |
|---|---|---|
| 控制器 | USB 2.0 High-Speed OTG，480 Mbit/s；集成 UTMI 高速收发器；支持 HS/FS/LS | 不需要外部 ULPI PHY；FS/LS 通过同一 HS PHY 实现 |
| 端点 | EP0 + 15 个额外端点；最多 8 个 IN 端点同时活跃 | 第一版 7–8 个端点，余量充足 |
| 端口 | 设备模式使用 RHPORT0；S31 的 OTG D+/D− 为模组第 40/41 脚（芯片 44/45，最终以模组 v0.7 数据手册为准） | PCB 按 90 Ω 差分、短走线、ESD |
| 调试口 | 独立 USB Serial/JTAG（GPIO33/34），不是 OTG | 烧录/日志走这个口，不占用产品 USB |
| TinyUSB | 上游已加入 ESP32-S31：DWC2、RHPORT0、强制 HS、UTMI PHY、16 endpoints、DMA | 可用 `espressif/tinyusb` 或 ESP-IDF 自带 TinyUSB |
| esp_tinyusb | Espressif 的 TinyUSB 封装有 CDC/HID/MSC/MIDI/vendor，**没有 Audio Class 的 Kconfig** | 不能指望 `esp_tinyusb` 直接开 UAC2；要自带 `tusb_config.h` + 音频类 |
| HS-capable | 设备必须提供 Device Qualifier + Other Speed Configuration | 缺失时 Windows 可能 Code 10/43；这是第一版必做项 |

硬件注意：USB 480 MHz 的谐波接近 2.4 GHz，天线净空要远离 USB 走线和 PSRAM；USB 差分对按 90 Ω、ESD 阵列、VBUS 自恢复保险丝/ TVS 设计。S31 模组数据手册仍是 pre-release，USB 引脚和 PSRAM 配置以实物/最新版为准。

### 3.2 功能组合与接口布局

第一版只做一个配置，接口顺序如下：

| 接口号 | 功能 | 备用设置 | 端点 | 说明 |
|---|---|---|---|---|
| 0 | UAC2 Audio Control | alt 0 | 中断 IN 0x83 | Clock Source、Input Terminal、Feature Unit、Output Terminal |
| 1 | UAC2 Audio Streaming | alt 0（零带宽）、alt 1（48k/16/2ch） | ISO OUT 0x01 | 只做播放；alt 0 关闭流 |
| 2 | CDC Communication | alt 0 | 中断 IN 0x84 | ACM 通知 |
| 3 | CDC Data | alt 0 | Bulk IN 0x85 / Bulk OUT 0x04 | 串口数据 |
| 4 | HID | alt 0 | 中断 IN 0x86 | Consumer Control，report ID 1 |

IAD 安排：

- 音频 IAD：first interface 0，interface count 2，覆盖 AC + AS；
- CDC IAD：first interface 2，interface count 2，覆盖 Communication + Data；
- HID 不需要 IAD。

> 为什么不把 HID 放在音频和 CDC 中间：Windows 对复合设备的接口顺序不敏感，但音频功能放最前、CDC/HID 按类驱动排列，最接近 TinyUSB 官方 `cdc_uac2`/`composite` 示例，调试时容易对照。最终顺序以枚举结果为准，但**同一版固件必须固定**，否则 Windows 会按 VID/PID/bcdDevice 缓存旧配置。

### 3.3 端点分配

| 端点 | 方向 | 类型 | HS 最大包长 | `bInterval`（HS） | FS other-speed | FIFO | 用途 |
|---|---|---|---|---|---|---|---|
| EP0 | IN/OUT | Control | 64 B | — | 64 B | 64 B | 标准请求/类请求 |
| 0x01 | OUT | Isochronous | 196 B | 4（1 ms） | 196 B，`bInterval=1` | 512 B | UAC2 音频 PCM |
| 0x82 | IN | Isochronous | 4 B | 4（1 ms） | 4 B，`bInterval=1` | 16 B | UAC2 feedback（第一版不声明） |
| 0x83 | IN | Interrupt | 8 B | 6（4 ms） | 8 B，`bInterval=6` | 8 B | UAC2 音量/静音状态 |
| 0x84 | IN | Interrupt | 16 B | 6（4 ms） | 16 B，`bInterval=6` | 16 B | CDC ACM 通知 |
| 0x85 | IN | Bulk | 512 B | — | 64 B | 512 B | CDC 数据 IN |
| 0x04 | OUT | Bulk | 512 B | — | 64 B | 256 B | CDC 数据 OUT |
| 0x86 | IN | Interrupt | 8 B | 6（4 ms） | 8 B，`bInterval=6` | 8 B | HID 消费类报告 |

统计：

- 第一版（adaptive，无 feedback）：IN 端点 0x83/0x84/0x85/0x86 = 4 个，加 EP0 = 5 个；OUT 端点 0x01/0x04 = 2 个；总端点 7 个。
- 加 async feedback 后：IN 增加 0x82，共 5 个 + EP0 = 6 个；总端点 8 个。
- S31 上限是 EP0 + 15 个额外端点、最多 8 个 IN 同时活跃；7–8 个总端点余量很大。

注意：

- 端点号必须同时出现在 `tusb_config.h`、`usb_descriptors.c/.h`、`EPNUM_*` 宏三处；不要只改一处。
- 0x82 是 feedback 专用；第一版不声明时，不要把它写进配置描述符的 `bNumEndpoints`，否则 Windows 会等一个永远不会来的反馈包。
- CDC 的 notification EP 和 HID/UAC2 的 interrupt EP 都是 interrupt 类型，端点号不能冲突。
- 第一版不占用 vendor HID/WebUSB 端点；以后加功能时重新排端点，不要现在占满。

### 3.4 描述符设计

#### 3.4.1 设备描述符

| 字段 | 第一版值 | 说明 |
|---|---|---|
| `bLength` | 18 | 标准设备描述符 |
| `bDescriptorType` | 1 | DEVICE |
| `bcdUSB` | `0x0200` | USB 2.0；HS 设备也可声明 0x0200 |
| `bDeviceClass/SubClass/Protocol` | `0xEF/0x02/0x01` | MISC / Common / IAD；复合设备标准写法 |
| `bMaxPacketSize0` | 64 | EP0 |
| `idVendor` | **[待确认]** | 原型可用台架 VID；量产用自有或 Espressif 授权 VID |
| `idProduct` | **[待确认]** | 每个描述符形态独立 PID；不要和旧 RP2350 固件共用 |
| `bcdDevice` | `0x0100` 起 | 描述符/字符串变更必须 bump；Windows 按 VID/PID/bcdDevice 缓存 |
| `iManufacturer` | 1 | 厂商字符串 |
| `iProduct` | 2 | 产品名，暂定 “USBPods S31” |
| `iSerialNumber` | 3 | 唯一序列号；建议 MAC/eFuse 派生 |
| `bNumConfigurations` | 1 | 单配置；不保留 UAC1 配置 |

`bmAttributes` 在配置描述符里设为 **bus-powered**；`bMaxPower` 第一版填 **250（即 500 mA）**。如果实测峰值超过 500 mA，必须改连接器/供电方案，不能只改描述符。

#### 3.4.2 UAC2 Audio Control 描述符

| 实体 | ID | 关键字段 | 说明 |
|---|---|---|---|
| Clock Source | 0x04 | `bmAttributes=0x01`（internal programmable），`bmControls=SAM_FREQ + CLK_VALID` | 只支持 48 kHz；`GET CUR/RANGE` 返回 48000 |
| Input Terminal | 0x01 | type = USB Streaming，`bAssocTerminal=0`，`bCSourceID=0x04` | 电脑到设备的音频入口 |
| Feature Unit | 0x02 | source 0x01；master + 2 声道；mute + volume | 音量范围 -50 dB..0 dB，步进 1 dB（256 单位） |
| Output Terminal | 0x03 | type = Speaker，source 0x02，`bCSourceID=0x04` | 逻辑输出；不接 I2S/DAC |
| 中断 IN | 0x83 | 8 B，`bInterval=6` | 音量/静音状态变化通知主机 |

AC 头：

- `bcdADC = 0x0200`；
- `bCategory = AUDIO_FUNC_HEADSET`（现有 `usb_descriptors.h:78` 的写法可复用）；
- `wTotalLength` = Clock + IT + FU + OT 的长度之和；
- `baInterfaceNr(1) = 1`，指向 Audio Streaming 接口。

#### 3.4.3 UAC2 Audio Streaming 描述符

| 字段 | 值 | 说明 |
|---|---|---|
| 接口 | 1，alt 0 / alt 1 | alt 0 零带宽；alt 1 一个格式 |
| `bTerminalLink` | 0x01 | 指向 Input Terminal |
| `bFormatType` | 1 | FORMAT_TYPE_I |
| `bNrChannels` | 2 | 立体声 |
| `bmChannelConfig` | `0x00000003`（FL/FR）或 0（non-predefined） | 若 Windows 兼容性异常，回退 0；现有代码用 non-predefined |
| `bSubframeSize` | 2 | 16 bit 在 16 bit 槽 |
| `bBitResolution` | 16 | 16 bit |
| `bSamFreqType` | 1 | 单一采样率 |
| `tSamFreq` | 48000 | `0x00BB80` |
| 端点 | 0x01 OUT ISO | `bmAttributes = ISO / ADAPTIVE / DATA` |
| `wMaxPacketSize` | 196 | 192 B/ms + 4 B 余量 |
| `bInterval` | 4 | HS 下 2^(4-1)=8 微帧 = 1 ms；FS other-speed 用 1 |

CS AS Isochronous EP：

- `bmAttributes = AUDIO_CS_AS_ISO_DATA_EP_ATT_NON_MAX_PACKETS_OK`；
- `bLockDelayUnits = 0`，`wLockDelay = 0`；
- 不做 encoder/decoder latency 控制，不做 pitch 控制。

> `196 B` 不是随便加的余量：48k/16/2ch 精确值是 192 B/ms，但主机调度/包边界可能让单包略大于 192；现有 RP2350 代码用 `TUD_AUDIO_EP_SIZE(48000,2,2)=192` 在 FS 下工作，HS 复合描述符建议显式写 196，避免 Windows 对 `wMaxPacketSize` 与格式不匹配报 Code 10。`bInterval=1` 时为 28 B（24 B + 4 B），不能和 196 B 混用。

#### 3.4.4 CDC ACM 描述符

- 标准 CDC ACM：Communication Class 接口 + Data Class 接口；
- `bcdCDC = 0x0110`；
- ACM、Union、Call Management 功能描述符齐全；
- 通知端点 0x84，16 B，`bInterval=6`；
- 数据端点 0x85 IN / 0x04 OUT，HS 512 B，FS 64 B；
- 默认 line coding：115200 baud、1 stop bit、no parity、8 data bits；
- `bmCapabilities` 支持 line coding / serial state（具体位按 TinyUSB `TUD_CDC_DESCRIPTOR` 宏）。

CDC 是唯一产品控制通道；UART 只作为调试排针，不承载产品协议。

#### 3.4.5 HID 描述符

- 只保留 Consumer Control，report ID 1；
- 报告 2 字节位图；使用 TinyUSB `TUD_HID_REPORT_DESC_CONSUMER(HID_REPORT_ID(1))`；
- 删除现有 `usb_descriptors.c:211-278` 的 vendor page 0xFF00 集合（WebHID 配置通道）；
- 端点 0x86 IN，8 B，`bInterval=6`；
- `HID_ITF_PROTOCOL_NONE`，无 boot protocol；
- Windows/Linux 原生 `hidusb`/`usbhid`，无需驱动。

常用 usage：

| 功能 | Consumer usage |
|---|---|
| Play/Pause | 0x00CD |
| Next | 0x00B5 |
| Previous | 0x00B6 |
| Volume Up | 0x00E9 |
| Volume Down | 0x00EA |
| Mute | 0x00E2 |

#### 3.4.6 Device Qualifier 与 Other Speed Configuration

S31 是 HS-capable 设备，必须提供：

- Device Qualifier（`bDescriptorType=6`）：`bcdUSB=0x0200`、class/subclass/protocol 与设备描述符一致、EP0=64、`bNumConfigurations=1`；
- Other Speed Configuration：与 HS 配置相同的接口/端点拓扑，但包长按 FS 规则：
  - 音频 ISO OUT 196 B，`bInterval=1`；
  - CDC Bulk 64 B；
  - HID/UAC2 中断 8 B，CDC 通知 16 B，`bInterval=6`。

Windows 在 HS 设备上可能请求 qualifier；缺失或长度不对会报 Code 10/43。Linux 一般能容忍，但不要依赖“Linux 能跑”来判断 Windows 没问题。

#### 3.4.7 字符串与序列号

- `iManufacturer`：厂商名；
- `iProduct`：产品名（暂定 “USBPods S31”）；
- `iSerialNumber`：唯一序列号，建议 `bt_mac` 或 eFuse ID 派生；
- 字符串描述符用 UTF-16LE；
- 不要在字符串里放会频繁变化的信息（如当前码流），否则 Windows 缓存会混乱。

#### 3.4.8 描述符一致性检查清单

以下是描述符一致性检查项：

- `wTotalLength` 与 `sizeof(configuration)` 一致；用 `_Static_assert` 卡住；
- IAD 的 `bFirstInterface/bInterfaceCount` 只覆盖音频/CDC 各自的接口，不能把 HID 包进去；
- 每个接口的 `bNumEndpoints` 与实际端点描述符数量一致；
- 端点地址唯一，IN 端点最高位为 1；
- `bInterval` 与 HS/FS 语义一致（ISO 的 4 vs 1；interrupt 的 6）；
- `wMaxPacketSize` 不超过端点类型上限；
- 字符串索引都在字符串表中；
- `bMaxPower` 不超过实际供电；
- `bcdDevice` 与上次发布不同。

### 3.5 UAC2 时钟与反馈

#### 3.5.1 时钟源

UAC2 的 Clock Source 是逻辑音频时钟，不直接对应 S31 的 I2S（第一版没有 I2S）。第一版：

- Clock Source ID 0x04，类型 internal programmable；
- `GET CUR` 返回 48000；
- `GET RANGE` 返回一个子范围：min=48000、max=48000、res=0；
- `SET CUR` 只接受 48000，其他值 STALL；
- `GET CLK_VALID` 返回 1；
- 不支持 `SET` 其他控制选择器。

现有实现见 `src/tinyusb/uac.c:374-441`；S31 保留同样的请求语义，只把 `current_sample_rate` 固定为 48000。

#### 3.5.2 adaptive 基线（第一版）

- 端点 `bmAttributes` 声明 adaptive；
- 不声明 feedback 端点；
- 主机按 48 kHz 名义速率发送 192 B/ms；
- 设备按 BTstack 发送泵的 48 kHz 信用消费；
- slot 池吸收两者的短期抖动和长期漂移。

**必须明确的限制**：adaptive 无反馈并不能真正“锁”住主机和蓝牙的时钟。slot 池只能吸收有限漂移；170 ms 容量在 ±50 ppm 下约 28–57 分钟就会被填满或抽空（取决于初始深度），之后靠丢最旧 slot / 插静音/时间戳跳变维持。现有 RP2350 固件在短时播放上可用，但第一版必须把“长跑漂移”作为已知问题。

#### 3.5.3 async + feedback 升级路径

如果产品要求连续播放数小时无丢帧，第一版就应直接做 async + feedback；否则按 adaptive 基线实现，但预留以下开关：

| 项目 | adaptive 基线 | async 升级 |
|---|---|---|
| 端点属性 | ADAPTIVE | ASYNCHRONOUS |
| feedback EP | 不声明 | 0x82 IN ISO，4 B，`bInterval=4` |
| TinyUSB 配置 | `CFG_TUD_AUDIO_ENABLE_FEEDBACK_EP=0` | `=1` |
| 回调 | 无 | `tud_audio_feedback_params_cb()`，`AUDIO_FEEDBACK_METHOD_FIFO_COUNT` |
| 控制律 | 无 | 以 slot 池深度为误差，PI 控制器，输出 clamp 在 ±500–1000 ppm |
| 端点号 | 不占用 0x82 | 占用 0x82，仍在 8 IN 上限内 |

实现要点：

- feedback 值用 UAC2 的 16.16 定点；具体标称值按 TinyUSB 的 FIFO_COUNT 方法换算，不要手写 Q16.16 常量；
- 以 slot 池“目标深度”（例如 3 个 AAC slot / 12 个 SBC slot）为设定值，误差 = 实际深度 - 目标深度；
- 反馈更新周期 1 ms（`bInterval=4`）或每个 ISO 包；更新太慢会振荡，太快会放大 USB 抖动；
- 输出限幅：单次调整不超过 ±100 ppm，累计不超过 ±1000 ppm；
- 如果 feedback 端点被主机拒绝，回退 adaptive 描述符并记录日志。

#### 3.5.4 为什么不用 synchronous

synchronous 要求设备把音频时钟锁到 USB SOF；本设备没有本地 DAC，蓝牙耳机的 DAC 时钟又独立，无法用 SOF 锁。adaptive 是“主机为主、设备缓冲”的折中；async 是“设备为主、主机按反馈发送”的正确长期方案。

### 3.6 `usb_device_uac` 评估与 fallback

`usb_device_uac` v1.3.2（ESP-IoT-Solution）事实：

| 项目 | 结论 |
|---|---|
| 类版本 | UAC2.0（`bcdADC=0x0200`） |
| 格式 | 16-bit、24-in-24、24-in-32、32-bit；最多 8 speaker / 4 mic |
| 采样率 | 编译期固定，不支持运行时动态配置 |
| 同步 | 默认 async + ISO feedback，按 UAC FIFO 剩余空间同步 |
| S31 支持 | v1.3.0 起支持 S31；v1.3.1 修正 RHPORT0；v1.3.2 修 mic 断流 |
| 复合设备 | `CONFIG_USB_DEVICE_UAC_AS_PART` 只给接口号占位；`tusb_config.h` 和 `usb_descriptors.c` 仍要自己写 |
| 任务模型 | 10 ms 级 FIFO/任务模型，和现有 1 ms slot 引擎不匹配 |
| 依赖 | 依赖 TinyUSB 0.19，与 esp_tinyusb 3.0.1 自带的 TinyUSB 版本冲突 |
| 许可证 | Apache-2.0 |

结论：

- **不是 drop-in 复合方案**：默认 audio-only；开 `AS_PART` 后组件价值只剩音频类回调/FIFO/feedback 逻辑；
- **M0 先用它做金丝雀**：在 S31 上跑 `usb_uac` 示例，确认 UAC2 HS 枚举、feedback、Windows/Linux 播放正常，证明硬件和 DWC2 没问题；
- **M1 的默认候选是 B：移植现有 TinyUSB UAC2 类**，复用现有描述符/Feature Unit/Clock Source/CDC/HID 复合逻辑；
- **G1 决策**：如果 A 的 `AS_PART` 能在不引入 TinyUSB 版本冲突的前提下，通过 UAC2+CDC+HID 复合与 30 min 长跑，则优先采用 A；否则走 B；
- **C（自研 UAC2）第一版不做**。

三条路线对比：

| 维度 | A：`usb_device_uac` | B：移植现有 TinyUSB UAC2 | C：自研 UAC2 |
|---|---|---|---|
| UAC2 功能 | 有 | 有 | 全部自己写 |
| HS | 有（RHPORT0） | 有（DWC2，需实测） | 有，但 DWC2 细节自己扛 |
| 复合 | `AS_PART` 只给接口号，描述符自己拼 | 现有复合框架可改 | 完全自己写 |
| 同步 | async + feedback | 现有 adaptive；可加 feedback | 任意 |
| 复用率 | 约 40% | 约 60–70% | 0 |
| 风险 | 中 | 中高（HS 描述符/qualifier/长跑） | 高 |
| 结论 | 先评估；通过则优先 | 默认主路线（G1 复核） | 第一版不做 |

Fallback 触发条件（设计上的兜底）：

1. B 路线在 S31 上无法让 UAC2+CDC+HID 同时枚举，且问题定位在 UAC2 类/描述符而不是 DWC2/PHY：改用 A 的 UAC2 类 + 自己的复合描述符；
2. A 也无法复合，或 A 依赖的 TinyUSB 0.19 与 ESP-IDF 冲突无法收敛：直接基于上游 TinyUSB 的 UAC2 类重写薄封装；
3. 若 HS 等时端点在某些主机/线缆上不稳定：保留 FS other-speed 配置作为降级路径，但产品目标仍是 HS。

从 A 可借的经验：

- S31 USB PHY 初始化：`USB_PHY_CTRL_OTG`、`USB_OTG_MODE_DEVICE`、`USB_PHY_TARGET_INT`、`USB_PHY_SPEED_HIGH`；
- `TINYUSB_PORT_HIGH_SPEED_0` / RHPORT0；
- EP size 按完整音频帧对齐（避免 Windows 多通道 Code 10）；
- feedback 用 FIFO count 方法；
- 音频 OUT FIFO 预充到半满再启动，避免开流爆音。

### 3.7 Windows/Linux 枚举

#### Windows 10/11

- UAC2 由 `usbaudio2.sys` 驱动；Windows 10 1703+ 与 Windows 11 原生支持；
- CDC 由 `usbser.sys` 驱动，设备管理器出现 “端口（COM 和 LPT）”；
- HID 由 `hidusb.sys` 驱动，出现 “人体学输入设备”；
- 复合设备由 `usbccgp.sys` 拆分，依赖 IAD；
- 设备管理器不应有黄色感叹号；`usbview` 可看配置/接口/端点。

常见失败：

| 现象 | 可能原因 | 处理 |
|---|---|---|
| Code 10/43 | 缺 Device Qualifier、端点包长不合法、IAD 覆盖错误 | 补 qualifier；核对 196 B/28 B；检查 IAD 接口数 |
| 只有 CDC/HID，没有音频 | `bcdADC`/AS 描述符错误，或 Windows 选了 UAC1 驱动 | 确认 `bcdADC=0x0200`、`bInterfaceClass=0x01`、AS 格式正确 |
| 音频设备有感叹号 | `wMaxPacketSize` 与格式不匹配、`bInterval` 非法 | 用 196 B + `bInterval=4`；对比 TinyUSB `cdc_uac2` 示例 |
| 播放无声/爆音 | 端点未开 alt 1、FIFO 太小、feedback 缺失但声明 async | 检查 `SET_INTERFACE alt=1`；FIFO ≥2 包；adaptive 不声明 feedback |
| 插拔后设备消失 | 描述符缓存/端点重入 | 换 PID/bcdDevice；检查 DWC2 端点重入 |

#### Linux

- `snd-usb-audio` 驱动 UAC2；`aplay -l` 应出现声卡；
- `cdc_acm` 驱动 CDC，出现 `/dev/ttyACM*`；
- `usbhid` 驱动 HID，出现 `/dev/input/event*`；
- `lsusb -t` 应显示 `480M`，不是 `12M`；
- `dmesg` 不应出现 `cannot get freq`、`usb_set_interface failed`、`clock source invalid`。

PipeWire/ALSA 的 EP close 行为：主机暂停/切换应用时可能关闭 alt 0，再打开 alt 1。固件必须在 alt 0 时立即冲刷 slot 池（见 5.2），否则下次开流会先播放旧 PCM，产生额外延迟。

### 3.8 USB 缓冲与 DMA

| 缓冲 | 大小 | 放置 | 说明 |
|---|---|---|---|
| UAC2 ISO OUT FIFO | 512 B | 内部 SRAM，DMA 对齐 | 2×196 B 向上取整；不要放 PSRAM |
| UAC2 feedback FIFO | 16 B | 内部 SRAM | 仅 async 时 |
| UAC2 中断 EP | 8 B | 内部 SRAM | 音量/静音状态 |
| CDC RX FIFO | 256 B | 内部 SRAM | `CFG_TUD_CDC_RX_BUFSIZE` |
| CDC TX FIFO | 512 B | 内部 SRAM | `CFG_TUD_CDC_TX_BUFSIZE` |
| HID EP | 8 B | 内部 SRAM | 消费类报告 |
| 控制缓冲 | 64 B | 内部 SRAM | `CFG_TUD_AUDIO_FUNC_1_CTRL_BUF_SZ` |
| 描述符/字符串 | 约 2–4 KB | Flash/RO | 不占 RAM |

DMA 规则：

- USB ISO/FIFO 缓冲用 `heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)` 或静态数组，4 字节对齐；
- 不放 PSRAM：PSRAM 有 cache/延迟问题，DWC2 DMA 不能直接访问；
- 若 S31 内部 SRAM 有 cache 属性，按 ESP-IDF 的 `esp_cache_msync()`/DMA 一致性要求处理；以 IDF v6.1 S31 文档为准 **[待实测]**；
- ISO 端点双缓冲；第一版 `bInterval=4`，不启用 DWC2 PTI（`CONFIG_TINYUSB_DWC2_PTI_ENABLE` 仅 `bInterval=1` 时评估）；
- suspend/resume：`tud_suspend_cb()` 停泵、`tud_resume_cb()` 重新武装；第一版不做 remote wakeup。

---
## 4. 蓝牙：BTstack 在 S31 上的集成

### 4.1 S31 的 Classic 能力与边界

ESP32-S31 数据手册明确列出 Classic BR/EDR：

- Basic Rate 1 Mbps、EDR 2/3 Mbps；
- ACL、SCO、eSCO 逻辑传输；
- AFH、功率控制、SSP、E0/AES-CCM、Secure Connections、Sniff、角色切换；
- 最多 2 条同步链路、作为 Central 最多 7 条 ACL、最多 3 个 piconet；
- Class 1 输出。

ESP-IDF 侧：

- ESP-IDF v6.1 把 S31 列为 preview support；S31 target 需要 `idf.py --preview set-target esp32s31`；
- IDF 的 Classic 支持提交加入 BR/EDR 控制器、`libbredr_app`、`libble_app`、`libbtdm_common`、Bluedroid 适配和 HCI/VHCI/H4；
- `a2dp_source` 与 `a2dp_source_aac` 示例的 Supported Targets 已包含 ESP32-S31；
- S31 的 HFP 目前只支持 HCI 音频路径（不做 PCM/I2S 直通）；第一版不做 HFP，不受影响；
- S31 官方 status 列出 BR/EDR CPB 不支持（IDF-15191）。A2DP 媒体走 ACL，不走 CPB，因此不影响第一版。

结论：**A2DP Source 的控制器前提成立；风险不在“有没有 Classic”，而在 BTstack 的 S31 端口是否把 VHCI、Classic 源码和控制器模式正确接起来。**

### 4.2 蓝牙栈选型：BTstack vs Bluedroid/`esp_bt_audio`

| 维度 | BTstack v1.8.3 | `esp_bt_audio` v1.2.0 / Bluedroid |
|---|---|---|
| S31 支持证据 | 源码有 `CONFIG_IDF_TARGET_ESP32S31`，README 列 S31 双模；无公开 S31 实测 | Espressif 官方 S31 Classic sdkconfig、A2DP Source/AAC 示例；官方支持度更高 |
| 现有 A2DP 引擎复用 | **高**：`btstack_avdtp_source.c` 的 slot/pump/RTP/恢复基本可搬 | **低**：Bluedroid 接管 A2DP/AVDTP，现有引擎不用 |
| 现有 codec 复用 | **高**：`codec_*` 直接挂回 BTstack SEP | **中**：编码器可复用，但要适配 `esp_a2d_source_audio_data_send()` |
| 后续 LDAC/AAC-ELD/LHDC | **高**：codec 注册表 + vendor SEP 已有 | **中**：`esp_a2d_*` 有 vendor codec ops，但 `esp_bt_audio` 未暴露 |
| flush/PB 控制 | **高**：可移植 per-CID PB + flush 不断链 | **低**：只有链路级 `L2CA_SetFlushTimeout()`，无公开 per-CID PB |
| 链路恢复 | 现有 jam-breaker/Enhanced Flush 可复用 | 需重写；Bluedroid 内部行为不透明 |
| S31 成熟度 | 新，待实测 | 官方示例齐全，但 S31 仍是 preview |
| 许可证 | 非商业免费；商业产品需 BlueKitchen 商业许可 | Espressif 组件，无 BTstack 商业许可问题 |
| RAM/代码量 | 可控，可裁到 Classic-only | Bluedroid 体积大，但 512 KB SRAM 够 |
| 第一版风险 | 控制器/VHCI/Classic 未实测 | 失去现有 QoS 策略；A2DP 行为受 Bluedroid 限制 |

**推荐 BTstack**，理由按权重：

1. 保留现有 4.4k 行 A2DP Source 引擎、codec 注册表、flush/PB 补丁、链路恢复逻辑；
2. 保留 per-CID flush/PB：媒体 PB=0b10、信令 PB=0b00、200 ms 自动冲刷，是弱链路“短暂空洞但不断连”的关键；Bluedroid 公开 API 做不到；
3. 后续 vendor codec 扩展更顺：`avdtp_source_create_stream_endpoint(AVDTP_AUDIO, AVDTP_CODEC_NON_A2DP, ...)` + vendor ID/codec ID 匹配；
4. BTstack v1.8.3 已有 S31 分支，移植面比想象中小；
5. Classic-only 可裁得比 Bluedroid 小，HCI 包在手里，flush/PB 问题可定位。

**硬性 fallback**：如果 BTstack 的 HCI up + inquiry + 配对 + A2DP SBC 在 S31 上无法稳定（不是“能编译”，而是连续播放稳定），切 `esp_bt_audio`/Bluedroid。切换代价：

- 现有 `btstack_avdtp_source.c` 不直接用；A2DP/AVDTP 由 Bluedroid 接管；
- codec 模块可复用，但要改发送层：SBC 用 `esp_audio_codec` SBC，AAC 输出 raw AAC 让 Bluedroid 加 LATM；
- flush/PB 只能用链路级 `L2CA_SetFlushTimeout()`，弱链路表现下降；
- codec 发送层、恢复逻辑和诊断工具都要重新适配。

### 4.3 BTstack S31 端口

#### 4.3.1 版本与工程结构

- BTstack v1.8.3（2026-10-23）；v1.8.2 没有 S31 配置；
- out-of-tree：`BTSTACK_ROOT` 指向 BTstack 仓库，`main/CMakeLists.txt` include `BTstack_project.cmake`；
- 项目自带 `components/btstack_config/include/btstack_config.h`，不要直接改 BTstack 仓库，方便升级；
- 只编译 Classic 所需源码，不编译 BLE 主机/LE 相关模块。

#### 4.3.2 必须核对的四个端口缺口

BTstack v1.8.3 对 S31 的支持是“源码有、未实测”。移植时逐项核对：

| # | 位置 | 现状/风险 | 补丁/处理 |
|---|---|---|---|
| 1 | `port/esp32/components/btstack/CMakeLists.txt` | Classic 源码只在 `CONFIG_BTDM_CTRL_MODE_BTDM` 时加入；S31 若配 BR/EDR only，`src/classic` 不编译 | 改为 `if(CONFIG_BTDM_CTRL_MODE_BTDM OR CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY)` |
| 2 | `port/esp32/components/btstack_config/include/btstack_config.h` | S31 的 `ENABLE_CLASSIC` 分支需确认；若复制到项目配置后丢了 S31 判断，Classic 不生效 | 项目 `btstack_config.h` 显式 `#define ENABLE_CLASSIC`，不定义 `ENABLE_BLE` |
| 3 | `port/esp32/components/btstack/hci_transport_esp32_vhci.c` | 控制器模式选择/初始化是否覆盖 S31 + BR/EDR only；VHCI 同步分支的发送假设 | 确认 `esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT)`；补 S31 分支；加发送队列/`can_send` |
| 4 | `port/esp32/components/btstack/btstack_tlv_esp32.c` + 分区 | NVS 分区名/namespace 是否与项目一致；链路密钥 TLV 是否能读写 | 统一 `nvs` 分区；启动先 `nvs_flash_init()`；校验 `NVM_NUM_LINK_KEYS` |

> 这四处不是“可选优化”，第 1、3 处不补会直接链接失败或 HCI 起不来。以 v1.8.3 实际源码为准逐行核对；若上游后续版本已修，删除对应补丁。

#### 4.3.3 `sdkconfig.defaults` 关键项

```text
CONFIG_IDF_TARGET="esp32s31"
CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ=320
CONFIG_FREERTOS_HZ=1000

CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y
CONFIG_SPIRAM=y
CONFIG_SPIRAM_MODE_OCT=y
CONFIG_SPIRAM_SPEED_80M=y

# 只要控制器，不要 Bluedroid/NimBLE 主机
CONFIG_BT_ENABLED=y
CONFIG_BT_CONTROLLER_ONLY=y
CONFIG_BT_CONTROLLER_ENABLED=y
CONFIG_BT_BLUEDROID_ENABLED=n
CONFIG_BT_NIMBLE_ENABLED=n

# S31 的 porting_btdm Kconfig 以 BTDM_CTRL_MODE_* 作为用户入口；
# BT_CTRL_BREDR_ENABLE / BT_CTRL_BLE_ENABLE 是派生符号，不要手写
CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY=y
CONFIG_BTDM_CTRL_MODE_BTDM=n
CONFIG_BT_CTRL_PINNED_TO_CORE_CHOICE_0=y   # 控制器 core 0；BTstack 主机/编码 core 1

CONFIG_BTSTACK_INTERNAL_BT=y
CONFIG_BTSTACK_AUDIO=n
CONFIG_BTSTACK_HCI_DUMP_STDOUT=n           # 调试时再开

CONFIG_PARTITION_TABLE_CUSTOM=y
CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.csv"

# 关掉不用的无线
# CONFIG_ESP_WIFI_ENABLED is not set
# CONFIG_IEEE802154_ENABLED is not set
```

> `CONFIG_BT_CTRL_BREDR_ENABLE` / `CONFIG_BT_CTRL_BLE_ENABLE` 在 `components/bt/porting_btdm/Kconfig.in` 里是派生符号（无 prompt），默认值来自 `CONFIG_BTDM_CTRL_MODE_*`。用户只设 `CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY=y`，不要手写派生符号。若某个 IDF 版本移除了旧宏、只保留 `BT_CTRL_*`，再给 BTstack port 加映射；v6.1/master 仍以旧宏为用户入口。

#### 4.3.4 `btstack_config.h` 第一版建议

```c
#define ENABLE_CLASSIC
/* 第一版不做 BLE */
/* #define ENABLE_BLE */

#define ENABLE_L2CAP_ENHANCED_RETRANSMISSION_MODE   /* 待实测；A2DP 不依赖，可关 */

#define ENABLE_HCI_CONTROLLER_TO_HOST_FLOW_CONTROL
#define HCI_HOST_ACL_PACKET_LEN 1024
#define HCI_HOST_ACL_PACKET_NUM 8
#define HCI_ACL_PAYLOAD_SIZE (1024 + 4)
#define HCI_ACL_CHUNK_SIZE_ALIGNMENT 4
#define MAX_NR_CONTROLLER_ACL_BUFFERS 8

#define MAX_NR_HCI_CONNECTIONS 2
#define MAX_NR_AVDTP_CONNECTIONS 1
#define MAX_NR_AVDTP_STREAM_ENDPOINTS 3
#define MAX_NR_AVRCP_CONNECTIONS 1
#define MAX_NR_L2CAP_CHANNELS 6
#define MAX_NR_L2CAP_SERVICES 3
#define MAX_NR_SERVICE_RECORD_ITEMS 4

#define NVM_NUM_LINK_KEYS 8
#define MAX_NR_BTSTACK_LINK_KEY_DB_MEMORY_ENTRIES 8
#define NVM_NUM_DEVICE_DB_ENTRIES 8

#define HAVE_EMBEDDED_TIME_MS
#define ENABLE_LOG_INFO
#define ENABLE_LOG_ERROR
#define ENABLE_PRINTF_HEXDUMP
```

说明：

- `MAX_NR_AVDTP_STREAM_ENDPOINTS 3`：第一版 AAC/SBC 两个，留 1 个余量；不要沿用现有的 6（含 relay sink）。
- `MAX_NR_L2CAP_CHANNELS 6`：AVDTP 信令 + 媒体 + AVCTP + SDP 临时 + 余量；现有 9 是双链路/relay 的值。
- `MAX_NR_CONTROLLER_ACL_BUFFERS 8`、`HCI_HOST_ACL_PACKET_NUM 8` 是初始值；上电后读 `HCI_Read_Buffer_Size`，按控制器实际缓冲调整。
- `ENABLE_L2CAP_ENHANCED_RETRANSMISSION_MODE` 若导致 S31 控制器异常，先关；A2DP 媒体使用 basic L2CAP mode，不依赖 ERTM。
- `HAVE_BTSTACK_STDIN` 不需要；CDC 控制台自己读串口。
- `ENABLE_SCO_OVER_HCI`、`ENABLE_HFP_WIDE_BAND_SPEECH` 不定义。

#### 4.3.5 HCI 传输与控制器初始化

BTstack 的 ESP32 VHCI 传输在 `transport_open()` 中做控制器初始化。S31 的顺序：

```c
esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
ESP_ERROR_CHECK(esp_bt_controller_init(&cfg));
ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));

esp_vhci_host_register_callback(&vhci_host_cb);
```

要点：

- S31 走 **synchronous VHCI** 分支（`ENABLE_ESP32_VHCI_ASYNCHRONOUS` 只给 ESP32/C3/S3）；BTstack 认为控制器有常规 Host-to-Controller 流控，`transport_can_send_packet_now` 可能为 NULL；
- 不要直接在 VHCI 接收回调里跑 BTstack 协议栈：回调里只把 HCI 包拷进 ring buffer，通知 BTstack run loop 任务；
- 发送侧建议实现一个有界队列（8–16 个包）+ `transport_can_send_packet_now()`，在 `esp_vhci_host_check_send_available()` 为 false 时返回 false，避免同步发送阻塞 run loop **[待实测]**；
- 控制器固件不需要应用手动加载：IDF 的 `bt` 组件链接 `libbredr_app.a`、`libble_app.a`、`libbtdm_common.a`，`esp_bt_controller_init()` 负责初始化；
- 启动顺序：`nvs_flash_init()` → `esp_bt_controller_init/enable` → `btstack_init()`；BTstack TLV 依赖 NVS 已可用；
- 第一版不做 BLE，不调用 `esp_bt_controller_mem_release(ESP_BT_MODE_BLE)` 之类的释放，除非确认 Classic-only 构建需要且不会影响控制器。

### 4.4 A2DP Source / AVDTP 集成

#### 4.4.1 初始化顺序

```text
app_main
  ├─ nvs_flash_init
  ├─ settings_init（读应用设置）
  ├─ usb_phy_init / tinyusb_init（USB 先可用，便于看日志）
  ├─ esp_bt_controller_init
  ├─ esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT)
  ├─ btstack_init
  ├─ hci_init
  ├─ l2cap_init
  ├─ avdtp_source_init / a2dp_source_init
  ├─ avrcp_init（Target + Controller）
  ├─ sdp_init + A2DP/AVRCP service records
  ├─ 创建 usb_task / btstack_task / console_task / settings_task
  └─ hci_power_control(HCI_POWER_ON)
```

BTstack 的 run loop 任务在 `btstack_init` 之后创建，调用 `btstack_run_loop_execute()`；`hci_power_control()` 在任务启动后调用。所有 BTstack API 都在这个任务里。

#### 4.4.2 AVDTP 事件与动作

| 事件 | 动作 |
|---|---|
| `BTSTACK_EVENT_STATE` = WORKING | 设置本地名（`USBPods XXXX`）、记录 MAC、启动回连定时器 |
| `HCI_EVENT_CONNECTION_COMPLETE` | 成功则 `avdtp_source_connect()`；失败按回连策略重试 |
| `AVDTP_SUBEVENT_SIGNALING_CONNECTION_ESTABLISHED` | `avdtp_source_discover_stream_endpoints()`；记录 con handle；初始化会话状态 |
| `AVDTP_SUBEVENT_SIGNALING_SEP_FOUND` | 只收 `AVDTP_SINK`；加入 `remote_seps[]` |
| `AVDTP_SUBEVENT_SIGNALING_SEP_DICOVERY_DONE` | 对第一个 SEP 调 `avdtp_source_get_all_capabilities()` |
| `AVDTP_SUBEVENT_SIGNALING_CAPABILITIES_DONE` | 扫描下一个 SEP；全部完成后 `set_next_capablity_and_start_stream()` |
| `AVDTP_SUBEVENT_SIGNALING_MEDIA_CODEC_*_CAPABILITY` | 缓存能力位图/码率/object type/vendor ID；供 codec `available()` 使用 |
| `AVDTP_SUBEVENT_SIGNALING_MEDIA_CODEC_*_CONFIGURATION` | 对应 codec 的 `on_configuration()`：初始化编码器、`audio_slot_queue_configure_with_count()`、`avdtp_source_open_stream()` |
| `AVDTP_SUBEVENT_STREAMING_CONNECTION_ESTABLISHED` | 注册媒体 CID 为可冲刷（`l2cap_set_flushable_local_cid`）；`codec_aac_on_media_open()`；`avdtp_source_start_stream()`；`avrcp_connect()` |
| `AVDTP_SUBEVENT_SIGNALING_ACCEPT` = START | `a2dp_demo_timer_start()`；`is_streaming=true`；启动 5 ms 泵 |
| `AVDTP_SUBEVENT_STREAMING_CAN_SEND_MEDIA_PACKET_NOW` | `a2dp_demo_send_media_packet()` |
| `AVDTP_SUBEVENT_SIGNALING_ACCEPT` = SUSPEND | 暂停泵；立即尝试一次 re-START；3 s 后自愈重试，最多 3 次 |
| `AVDTP_SUBEVENT_STREAMING_CONNECTION_RELEASED` | `l2cap_set_flushable_local_cid(0)`；停泵；释放编码器（省 RAM） |
| `AVDTP_SI_SET_CONFIGURATION` reject | 记录 reject 原因；`src_codec_reject_mask` 标记该 codec；尝试下一个（最终 SBC） |

现有骨架见 `src/btstack/btstack_avdtp_source.c:2804-2868,2898-2906,3047-3067,3214-3268,4004-4086`。

#### 4.4.3 codec 注册表与选择

第一版注册表：

```c
const codec_ops_t * const codec_registry[] = {
    &codec_aac_ops,   /* AAC-LC 优先 */
    &codec_sbc_ops,   /* 强制基线，必须最后 */
    NULL,
};
```

选择逻辑（`set_next_codec()`，`btstack_avdtp_source.c:4004`）：

1. 从注册表顶部向下走；
2. 跳过用户关闭的 codec（`settings()->codec_dis`，SBC 永远启用）；
3. 跳过本次会话已被耳机拒绝的 codec（`src_codec_reject_mask`）；
4. 第一个 `available()` 为真的 codec 调 `configure()`；
5. 全部失败则回退 SBC；
6. `SET_CONFIGURATION` 异步 reject 时，标记该 codec，继续下一个；最多两轮，避免在蓝牙上下文里死循环。

AAC → SBC 的回退是产品要求：耳机不支持 AAC、AAC 配置被拒、AAC 编码器初始化失败，都必须自动落到 SBC 48/16。

#### 4.4.4 `btstack_avdtp_source.c` 移植改动

| 现有内容 | S31 处理 |
|---|---|
| `pico/multicore.h`、`pico/util/queue.h`、`hardware/sync.h`（`:54-56`） | 删除；slot 队列改 FreeRTOS/SPSC，临界区改 `portMUX_TYPE` |
| `watchdog_hw->scratch[]`（`:1868,2190,2472` 等） | 删除或改 `stats` 阶段计数器；崩溃取证用 ESP coredump |
| Core1 ELD 编码循环（`:1025-1113`）、`encoded_frame_queue` | 第一版不编译；保留 `a2dp_engine.h` 的 frame 队列接口作为后续扩展 |
| LED/console/settings/relay/AAP/HFP 头（`:60-66`） | 换成本项目接口；relay/AAP/HFP 不编译 |
| CYW43 `bt_link_tx_power()`（`:1485-1491`） | 删除；S31 不需要 |
| `l2cap_set_flushable_local_cid` / `gap_enable_link_watchdog(200)`（`:2598-2604,4390`） | 保留调用；S31 控制器行为重测（4.8） |
| ELD/LDAC/LHDC/relay 分支 | 用 `#if USBPODS_S31_V1` 裁掉 |
| 大量 `printf` | 关键错误保留；常规状态改环形缓冲/低优先级任务输出，避免阻塞 HCI |

### 4.5 AVRCP 与 HID

- A2DP Source 初始化时同时初始化 AVRCP Target 和 Controller；
- AVRCP 连接在媒体 L2CAP 建立后发起（不要在 AVDTP 信令一建立就抢链路；现有代码在 `STREAMING_CONNECTION_ESTABLISHED` 后 `avrcp_connect()`，见 `btstack_avdtp_source.c:2868`）；
- AVRCP Target：接收耳机按键（play/pause/next/prev/volume），转成 HID 消费类报告；
- AVRCP Controller：接收电脑 UAC2 音量/静音，发 AVRCP absolute volume 给耳机；
- 如果耳机不支持绝对音量，回退“软件音量”：在 `audio_slot_push_samples()` 里对 PCM 乘 Q15 增益，保持主机滑块可用；
- HID 报告只做 Consumer Control，report ID 1；现有 `usb_hid_consumer()` 逻辑可复用（`src/tinyusb/uac.c:156-223`）。

音量映射：

- UAC2 Feature Unit 范围 -50 dB..0 dB，1 dB 步进；
- AVRCP absolute volume 0–127；
- 现有 `s_db_to_pct[51]` / `pct_to_att_db()`（`src/tinyusb/uac.c:945-962`）可复用；
- 双向同步要有防抖/回环抑制：主机 SET 引起的 AVRCP 更新不要再反过来覆盖主机滑块；耳机上报的音量更新才写 UAC2 中断 EP。

### 4.6 配对、链路密钥与回连

#### 4.6.1 扫描

- 经典蓝牙 inquiry，最长 10 s；
- 结果包含地址、名称（EIR）、RSSI、Class of Device；
- 控制台 `scan` 启动，`scan stop` 停止；结果以 `EVT SCAN ...` 输出；
- 可按 CoD 过滤音频设备，但不要只依赖 CoD（有些耳机 CoD 不标准）；控制台列出全部结果，用户按地址选择。

#### 4.6.2 配对

- `pair <mac>`：先 `gap_connect()`，由 SSP 完成配对；
- 默认 IO capability：`NoInputNoOutput` → Just Works 自动确认；
- 如果需要数字比较：IO capability 改 `DisplayYesNo`，在 CDC 控制台打印 6 位验证码，等待 `pair confirm <code>` / `pair cancel`；超时 30 s 取消；
- `gap_ssp_set_authentication_req()`、`gap_ssp_set_auto_confirmation()` 按模式设置；
- 配对成功后保存链路密钥，写入 BTstack TLV（NVS）；
- 配对失败/超时/用户取消都要回到 IDLE，不能卡在 CONNECTING。

#### 4.6.3 槽位与设备列表

建议模型：

- **2 个可回连槽位**（slot 1/2）：保存 MAC + 名称，开机只回连当前槽位；
- **8 条历史记录**：保存最近配对/连接过的耳机，供控制台 `list` 查看、`connect <mac>` 一次性连接、`forget <mac>` 删除；
- 配对新耳机时优先放空槽位；两个槽位都满时替换当前槽位，并清掉被替换设备的链路密钥（若另一个槽位没在用同一 MAC）；
- `forget` 删除槽位记录 + 历史记录 + 链路密钥；
- NVS 结构预留 8 条，即使第一版 UI 只操作 2 个槽位。

现有 Lite 行为见 `src/btstack/btstack_hci.c:57-122`；S31 保留“槽位是收藏、历史是一性连接”的语义。

#### 4.6.4 回连

- 开机 HCI up 后约 3 s 尝试回连当前槽位；
- 重试间隔 1/2/5/10 s，最多 3 次；用户 `connect` 重置计数；
- 回连失败不重启、不死循环；控制台输出 `EVT DISC ... reason=...`；
- 播放中耳机断开：停泵、释放编码器、保留链路密钥；若 `reconnect on`，按上述策略重连；
- 电脑 USB 重新枚举不影响蓝牙回连（USB 和 BT 独立）。

#### 4.6.5 可发现性

- 默认不可发现（`gap_discoverable_control(0)`）；A2DP Source 是主动去连耳机，不需要一直可被发现；
- 控制台 `pair` 可打开 60 s 可发现窗口，方便某些只支持“被搜索”的耳机；
- 本地名 “USBPods XXXX”，XXXX 取 MAC 后两字节；Class of Device 用 Audio/Video 大类 + Loudspeaker/Headset 小类（现有 `0x200414` 可参考）。

### 4.7 控制器 flush、PB 标志与 200 ms 阈值

#### 4.7.1 现有机制

现有 RP2350 + CYW43439 上验证过的机制（详见 `docs/05-SDK补丁详解.md`）：

1. `gap_enable_link_watchdog(200)` 设置自动冲刷超时 200 ms；
2. 所有 ACL 包默认 PB=0b00（不可自动冲刷），只有 AVDTP 媒体 CID 注册后标 PB=0b10（可自动冲刷）；
3. 控制器在 200 ms 内发不出去的媒体包被丢弃，上报 `HCI_EVENT_FLUSH_OCCURRED`；
4. 补丁让 BTstack 收到 flush 事件**不断链**，耳机用解码器掩盖空洞；
5. 队列严重堵塞时，先发 Enhanced Flush（0x0C5F），只丢可冲刷包，保留信令/AACP；无效再退到 HCI_Flush（0x0C03）；
6. 计数器：`usbpods_flushable_tx_count`、`usbpods_flush_occurred_count`、`usbpods_enhanced_flush_done_count`。

PB 标志：

| PB | 含义 | 用途 |
|---|---|---|
| `0b00` | 上层 PDU 第一段，不可自动冲刷 | AVDTP 信令、AVRCP、L2CAP 控制 |
| `0b01` | 续段 | 分段 ACL 的后续片段 |
| `0b10` | 上层 PDU 第一段，可自动冲刷 | AVDTP 媒体（RTP） |
| `0b11` | 保留 | 不使用 |

关键 HCI 命令/事件：

| 名称 | Opcode/Event | 用途 |
|---|---|---|
| Write Automatic Flush Timeout | 0x0C28 | 设置 200 ms（单位 0.625 ms） |
| Read Automatic Flush Timeout | 0x0C27 | 回读验证；BTstack 命令表没有，现有工程自定义 |
| HCI_Flush | 0x0C03 | 丢弃该 handle 所有 ACL 包（含信令），兜底 |
| Enhanced Flush | 0x0C5F | 只丢可自动冲刷包，保留非冲刷包 |
| Flush Occurred | 事件 0x11 | 自动冲刷发生 |
| Enhanced Flush Complete | 事件 0x39 | 手动 Enhanced Flush 完成 |

#### 4.7.2 S31 上已知与未知

| 项目 | 现有证据 | S31 状态 |
|---|---|---|
| Classic ACL/SCO/eSCO | S31 数据手册明确支持 | 已确认 |
| Write Automatic Flush Timeout | Bluedroid 有 `L2CA_SetFlushTimeout()`，说明控制器应支持标准命令 | **[待实测]** 命令成功、回读一致 |
| Non-flushable PB flag（bit 54） | BTstack 通过 `HCI_Read_Local_Supported_Features` byte 6 bit 6 判断 | **[待实测]** S31 是否置位 |
| Enhanced Flush | 标准 HCI 命令；Bluedroid 头文件有定义 | **[待实测]** 是否支持、0x39 是否上报 |
| Flush Occurred 语义 | 标准事件 | **[待实测]** 是否按 200 ms 触发、是否只对 PB=0b10 生效 |
| 200 ms 阈值 | CYW43439 上验证 | **[待重标]** S31 控制器缓冲/调度不同，可能 200/300/500 ms 更合适 |
| VHCI 同步发送 | BTstack v1.8.3 对 S31 走 synchronous 分支 | **[待实测]** ACL 满/SCO 并发时是否丢包/阻塞 |

#### 4.7.3 上机必须确认的行为

1. HCI up 后打印 `hci_non_flushable_packet_boundary_flag_supported()`，并 dump `HCI_Read_Local_Supported_Features` 8 字节，重点看 byte 6 bit 6（bit 54）。
2. 连接耳机后回读自动冲刷超时：期望 320 slots（200 ms / 0.625 ms）；失败或回读 0 说明控制器没存。
3. HCI dump 抓 ACL 包头：信令/AVRCP PB=0b00，媒体 PB=0b10；`usbpods_flushable_tx_count` 随媒体包增长。
4. 弱链路（拉开距离/加衰减）下 `usbpods_flush_occurred_count` 增长但连接不断；音乐短暂空洞后恢复。
5. 队列堵塞时触发 Enhanced Flush，确认 0x39 上报；信令/AVRCP 不丢；无效再 HCI_Flush。
6. 200/300/500/800 ms 扫参，选择“弱链路不积压超过 ~300 ms、正常近距离不误 flush”的值。

#### 4.7.4 Fallback 矩阵

| 失败项 | 影响 | Fallback |
|---|---|---|
| 自动冲刷超时命令不支持 | 无法自动丢过期媒体包 | 关闭自动冲刷（timeout=0），所有包 PB=0b00；靠队列丢弃 + AVDTP 恢复；手动 Enhanced Flush 兜底 |
| bit 54 不支持 | PB=0b00 可能被控制器当作 0b10；信令也可能被冲刷 | 关闭自动冲刷；只用 Enhanced Flush（如果支持）；否则接受链路级 flush + AVDTP 重建 |
| Enhanced Flush 不支持 | 手动兜底只能 HCI_Flush，会丢信令 | 尽量不用手动 flush；加大队列、降低码率、提前丢帧；弱链路接受短断连/重建 |
| 200 ms 太激进 | 正常突发被误 flush | 提高到 300–500 ms；或只在队列深度超过阈值时启用 |
| VHCI 同步发送丢包 | ACL 满时丢包/卡顿 | 加发送队列/流控；或改用 H4 UART 传输（S31 支持 HCI UART） |

#### 4.7.5 阈值配置

- 第一版默认 200 ms，和现有工程基线一致，便于对比；
- 不硬编码：放 NVS `flush_ms`，控制台 `flush <ms>` 可调，范围 0–1280（0=关闭）；
- 量产默认值在样机弱链路实测后决定；
- 判据：弱链路不积压、不断连、空洞可恢复；正常距离不出现 flush。

---
## 5. 音频管线与编解码

### 5.1 格式与帧尺寸

第一版固定：

| 项目 | 数值 | 说明 |
|---|---|---|
| 采样率 | 48 kHz | UAC2 只声明 48k；不做 44.1/96k |
| 位深 | 16 bit | PCM 16 bit，内部不扩到 24/32 bit |
| 声道 | 2 | 立体声 |
| USB 数据率 | 192 B/ms | 48 samples × 2 ch × 2 B |
| SBC 帧 | 128 samples = 2.667 ms | 16 blocks × 8 subbands |
| AAC-LC 帧 | 1024 samples = 21.33 ms | FDK AAC-LC |
| RTP 时间戳时钟 | 48 kHz | SBC 每帧 +128；AAC 每帧 +1024 |

### 5.2 PCM slot 队列

#### 5.2.1 设计目标

- USB 回调（core 0）是单生产者，BTstack 发送泵（core 1）是单消费者；
- 队列容量按**时间**统一为约 170 ms，避免 SBC 16 槽只有 43 ms、AAC 16 槽却有 341 ms 的不对称；
- 队列满时丢最旧数据，保持低延迟；队列空时暂停发送，不用“静音帧”冒充音频；
- flush 必须能在一个临界区内完成，不能阻塞 USB 回调。

#### 5.2.2 池布局

第一版建议一个 32 KB 的 PCM arena，按当前 codec 选择两种布局之一：

| codec | 单槽样本 | 单槽字节 | 槽数 | 总容量 | 时间容量 |
|---|---|---|---|---|---|
| SBC | 128 samples × 2 ch | 512 B | 64 | 32 KB | 170.7 ms |
| AAC-LC | 1024 samples × 2 ch | 4096 B | 8 | 32 KB | 170.7 ms |

需要把 `AUDIO_SLOT_COUNT_MAX` 从现有 16 改为按 codec 设置（SBC 64、AAC 8）；队列元素仍是 `uint8_t` 索引，64 个槽不会溢出。

实现方式二选一：

- **联合体/arena**：`uint8_t pcm_arena[32768]`，`slot_pool` 指向当前布局；`slot_frame_int16` 和 `active_slot_count` 在 `audio_slot_queue_configure_with_count()` 里设置；
- **两套静态数组 + 指针**：`int16_t sbc_pool[64][256]`（32 KB）和 `int16_t aac_pool[8][2048]`（32 KB）不能同时存在（会占 64 KB）；用 union 或动态选择一块。

现有代码是固定 `audio_slot_t slot_pool[16]`，每槽 `AUDIO_SLOT_MAX_INT16=2048`，共 64 KB（`src/btstack/btstack_avdtp_source.c:693-713`）。第一版建议改成上述 32 KB arena；如果为了少改代码保留 64 KB 固定池，也仍在 512 KB SRAM 预算内，只是 SBC 仍只有 16 槽（43 ms），adaptive 漂移余量偏小。

#### 5.2.3 队列与状态

```text
free_queue  ──► 取空槽 ──► filling_slot_idx（半满）
                              │ 满 slot_frame_int16
                              ▼
                          ready_queue ──► 发送泵 codec fill
                                              │
                                              ▼
                                          audio_slot_release()
                                              │
                                              └──► free_queue
```

状态：

| 状态 | 含义 | 迁移 |
|---|---|---|
| FREE | 槽在 free_queue | `push` 取走 → FILLING |
| FILLING | 正在写入，未满 | 写满 → READY；flush → FREE |
| READY | 在 ready_queue，等待编码 | `pop` → ENCODING |
| ENCODING | 编码器正在读 | `release` → FREE；flush 丢弃 → FREE |

并发：

- `free_queue`/`ready_queue` 用 FreeRTOS `QueueHandle_t`（元素 `uint8_t` 索引）或自建 SPSC ring；
- `filling_slot_idx`、`filling_offset` 只由 USB 任务写；
- `audio_slot_request_flush()` 可能来自 USB 任务（EP close）或 BTstack 任务（链路断开），用 `portMUX_TYPE` 临界区 + `slot_pool_frozen` 标志；
- `samples_ready` 用 `_Atomic uint32_t`（现有 `a2dp_engine.h:21-45` 的写法在 RISC-V/GCC 可用）；
- 不要在 USB 回调里 `xQueueSend` 阻塞；用 `xQueueSendFromISR`/非阻塞版本，满则丢最旧。

#### 5.2.4 push / pop / flush 语义

**push**（USB 回调，core 0）：

1. 如果 `slot_pool_frozen`，直接丢弃并计数 `usb_slot_push_drops`；
2. 按 `slot_frame_int16` 切块，先填 `filling_slot_idx`；
3. 写满后 `xQueueSend(ready_queue)`；若 ready 满，丢最旧 ready 槽，再放新槽，计数 `usb_slot_ready_full_drops`；
4. 如果 free 空，丢最旧 ready 槽或当前半满槽，计数 `usb_slot_push_drops`；
5. 可选软件音量：只有耳机不支持 AVRCP 绝对音量、或用户选择 `SWVOL_EN`（对应现有 `USBSET_SWVOL`）时，在 push 里乘 Q15 增益；默认不做，避免双重衰减。

**pop**（BTstack 任务，core 1）：

1. `xQueueReceive(ready_queue, &idx, 0)`；
2. 返回 `audio_slot_data(idx)` 给 codec；
3. codec 编码完成后 `audio_slot_release(idx)` 回 free_queue。

**flush**（EP close / 链路断开）：

S31 上 flush 的调用方和 slot 消费者不在同一任务，不能照搬现有“USB 上下文里直接清队列”的写法（现有代码靠 push/flush 同上下文串行，见 `btstack_avdtp_source.c:417-427`）。第一版分两段：

1. **请求段**（USB 任务或 BTstack 任务）：在 `portMUX_TYPE` 临界区里置 `slot_pool_frozen = true`、`flush_pending = true`；如果是 USB EP close，同时 `is_streaming = false`、`usb_stop_delay = 101`。**不碰 free_queue/ready_queue**，也不释放任何槽。
2. **执行段**（只在 BTstack 任务、发送泵顶部、没有 codec fill/send 在飞时）：
   - 清空 ready_queue 和 free_queue；
   - 丢弃 `filling_slot_idx`，重置 offset；
   - 重新把全部槽放回 free_queue；
   - `samples_ready = 0`；`codec_ready_to_send = 0`；`codec_storage_count = 0`；`codec_num_frames = 0`；
   - `flush_pending = false`；`slot_pool_frozen = false`。

这样 flush 和 push 的竞争由 `slot_pool_frozen` 挡住：freeze 后 USB push 直接丢弃并计数；flush 执行时消费者不在读 slot，不会把正在编码的槽放回 free_queue。BTstack 任务内部触发的 flush（链路断开）可以直接执行第二段，因为它本来就是消费者。`is_streaming`、`usb_stop_delay` 等跨任务标志用 `_Atomic` 或临界区保护，不能依赖普通 `volatile`。

现有实现见 `audio_slot_flush_exec()`（`btstack_avdtp_source.c:782-830`）；S31 保留语义，改并发原语。第一版不做 80 ms live-close grace：PipeWire 会在 close 前把 PCM 排空，grace 反而让发送泵饿死（现有注释已记录该回退，`uac.c:577-585`）。

#### 5.2.5 预充与水位

- 开流后不要立刻发包：等 ready_queue 达到预充水位再启动泵；
- SBC 预充 12 槽（32 ms），AAC 预充 3 槽（64 ms）；
- 高水位：SBC 48 槽（75%）、AAC 6 槽（75%）；超过时丢最旧；
- 低水位：SBC 16 槽（25%）、AAC 2 槽（25%）；低于时统计 underrun 风险，但不停止当前包；
- 稳态目标深度：SBC 16–24 槽（43–64 ms）、AAC 2–4 槽（43–85 ms）；容量 170 ms 只作为抖动/漂移余量。

### 5.3 SBC 编码

- 使用 BTstack 内置 SBC encoder（`btstack_sbc_encoder_*`），现有 `src/btstack/codec/codec_sbc.c` 可整文件复用；
- 能力模板：`0xFF, 0xFF, 2, 53`（采样率/声道模式/块长/子带/分配方式全支持，bitpool 2–53）；第一版通过 `avdtp_set_preferred_sampling_frequency(48000)` 锁 48k；若要让耳机不选 44.1，可把能力位图裁到只保留 48k（按 AVDTP SBC 规范编码）；
- 首选 Joint Stereo（`avdtp_set_preferred_channel_mode(AVDTP_SBC_JOINT_STEREO)`），对普通音乐优于普通 Stereo；
- 16 blocks、8 subbands、Loudness allocation；bitpool 由耳机能力和 MTU 决定；
- 每帧 128 samples；一个 RTP 可放 1–N 帧，首字节是 SBC payload header（帧数）；
- 发送：`a2dp_demo_send_media_packet_sbc()`（`codec_sbc.c:60`），`rtp_timestamp += num_frames × 128`；
- 最大 payload 656 B；`max_media_payload_size - 1 - codec_storage_count >= frame_size` 才继续填，避免超 MTU（现有代码已修过 82 B 帧边界问题）；
- 泵节拍第一版 5 ms；`audio_timer_interval = 5`；`audio_slot_queue_configure_with_count(128, 64)`；
- CPU 预算：SBC 编码在 320 MHz RISC-V 上应远低于单核 10% **[待实测]**；瓶颈更可能在 HCI/L2CAP 发送而不是编码。

### 5.4 AAC-LC 编码

#### 5.4.1 FDK 配置

现有 `codec_aac.c` 的参数（`src/btstack/codec/codec_aac.c:193-285`）：

| 参数 | 值 |
|---|---|
| 库 | FDK-AAC 2.0.3 |
| `aacEncOpen(&handle, 0x01, channels)` | encoder-only，2 声道 |
| `AACENC_AOT` | 2（AAC-LC） |
| `AACENC_BITRATE` | 默认 192 kbps；受 payload/MTU 上限约束 |
| `AACENC_SAMPLERATE` | 48000 |
| `AACENC_CHANNELMODE` | 2 声道 |
| `AACENC_BITRATEMODE` | 0（CBR） |
| `AACENC_PEAK_BITRATE` | 同目标码率，限制单帧峰值 |
| `AACENC_AFTERBURNER` | false（第一版省 CPU） |
| `AACENC_TRANSMUX` | `TT_MP4_LATM_MCP1` |
| `AACENC_HEADER_PERIOD` | 1 |
| `AACENC_AUDIOMUXVER` | 1 |

- A2DP AAC 用 LATM/MCP1，不是 ADTS；每个 RTP 放一个 AAC AU；
- `AAC_LATM_HDR_RESERVE = 16`（`codec_aac.c:55`），为 StreamMuxConfig 留空间；
- payload budget = `avdtp_max_media_payload_size()`，合法范围 160–1024，默认 656；
- 码率上限 = `(payload_budget - 16) × 8 × sample_rate / 1024`；48k/656 B 约 240 kbps；
- 耳机能力里的 `bit_rate` 是上限，0 表示未指定，不能回 0；默认 192 kbps；超过上限则截到上限；
- object type 从耳机能力位图选择（MPEG-2 LC 0x80 / MPEG-4 LC 0x40），不要硬编码一个；
- `codec_aac_on_media_open()`（`codec_aac.c:410`）在媒体 L2CAP 建立、真实 MTU 已知后重新应用码率。

#### 5.4.2 编码循环

- 泵每 5 ms 跑一次；`samples_ready` 每 tick 增加约 240 samples；
- 只有当 `samples_ready >= 1024` 且 `codec_storage_count == 0` 时编码一帧；
- 每 tick 最多编码 1 个 AAC-LC AU（`max_aus = 1`），避免一次编码多帧占用 BTstack 任务过久；
- 编码完成后把 `codec_ready_to_send=1`，调 `a2dp_source_stream_endpoint_request_can_send_now()`；
- `CAN_SEND_MEDIA_PACKET_NOW` 回调里发送一帧，`rtp_timestamp += 1024`；
- 如果发送未被批准，保持 staged data，不要重复编码；超过 3 s 无发送批准则丢 staged、计数、触发恢复（现有 `src_tx_stall_drops` 语义）。

#### 5.4.3 FDK 内存与 Flash

调研阶段用 ESP-IDF RISC-V 工具链交叉编译 FDK 2.0.3 的实测数据（32 位）：

| 项目 | 数值 | 说明 |
|---|---|---|
| 全量库 `.text` | 约 1.13 MB | 16 MB Flash 足够 |
| 编码器子集 `.text` | 约 412 KB | 只链接 encoder，不链接 decoder |
| `aacEncOpen` 后 | 约 119 KB | 含编码器实例/内部结构 |
| 初始化后 | 约 123 KB | `aacEncEncode(NULL,...)` 之后 |
| 首帧峰值 | 约 131 KB | 第一次编码的临时分配 |
| 默认动态 RAM | 85,616 B | 调研测量值（当时按 8 声道最坏情况配置）；S31 上需复测 |
| 2 声道专用 | 28,304 B | 理论可省约 57 KB；需在 S31 构建上复测 |

构建注意：

- `FDK_ARM_ARCH` 是**死定义**：FDK 2.0.3 源码没有任何引用，真正生效的是 `3rd-party/fdk-aac/libFDK/include/FDK_archdef.h:225` 的 `__riscv` 分支；S31 构建应删除 `target_compile_definitions(fdk-aac PUBLIC FDK_ARM_ARCH)`，且不要定义 `__arm__`；
- 交叉编译已通过，无 libgcc 64 位乘除辅助调用，`mulh` 内联；
- 只编译 encoder 子集，裁掉 decoder/SBR/PS 等不用的模块，减少 Flash 和初始化；
- `aacEncOpen()` 时明确传 2 声道；如果实测动态 RAM 仍按 8 声道分配，检查 FDK 的 `maxChannels` 参数和编译期声道上限；
- 在 SET_CONFIGURATION 接受时打开/初始化编码器，并预编码一帧静音，强制完成首次分配；不要等到第一帧音乐再分配；
- 重新连接时先 `aacEncClose()` 再 `aacEncOpen()`，避免泄漏第二个实例（现有代码已处理，`codec_aac.c:199-202`）；
- FDK 内部通过 `FDKcalloc/FDKmalloc` 分配，不直接接受 `heap_caps_malloc`。要让编码器留在内部 SRAM，可把 `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` 设到高于 FDK 峰值，或给 FDK 的分配宏接 `heap_caps_malloc(MALLOC_CAP_INTERNAL)` 包装；否则默认 `malloc` 可能落到 PSRAM，编码延迟要实测。

#### 5.4.4 CPU 预算

| 项目 | 预算 | 说明 |
|---|---|---|
| AAC-LC 单 AU 编码 P99 | < 12 ms | 1024 samples = 21.33 ms 音频；实时因子 < 0.56 |
| AAC-LC 单 AU 编码平均 | 4–8 ms | 320 MHz RISC-V，`AFTERBURNER=false` **[待实测]** |
| 单核占用（AAC 192k） | < 35% | 含 BTstack/USB 中断之外的编码任务 |
| 单核占用（SBC） | < 10% | SBC 压力小 |
| 总 CPU（AAC + BT + USB） | < 60% 单核 | 留余量给 HCI/重传/日志 |

如果 P99 > 16 ms 或持续 underrun：

1. 降低 AAC 码率（192 → 160/128 kbps）；
2. 确认 `AACENC_AFTERBURNER=false`；
3. 裁 FDK 模块/编译选项；
4. 仍不达标则评估 `esp_audio_codec`（AAC-LC 48k stereo 90 kbps 约 51.4 KB heap、ESP32-S3 240 MHz 约 12.9% CPU；S31 320 MHz 预计余量更大，但 LATM 打包要自己接）。

许可注意：FDK-AAC 的代码许可证与 AAC-LC 专利许可（Via LA 等）是两件事，FDK 或 `esp_audio_codec` 都不豁免 AAC 专利；本工程 GPL-3.0-only + 链接例外仍需遵守。对外销售前单独做法务确认。

### 5.5 发送泵与节奏

#### 5.5.1 信用记账

现有 `avdtp_audio_timeout_handler_inner()`（`btstack_avdtp_source.c:1874`）的核心逻辑：

```text
update_period_ms = now - context->time_audio_data_sent   // 实际经过时间，不用固定 tick
num_samples = update_period_ms * 48000 / 1000
acc_num_missed_samples += (update_period_ms * 48000) % 1000
while (acc_num_missed_samples >= 1000) { num_samples++; acc -= 1000; }
samples_ready += num_samples
```

- 用实际经过时间，不用固定 5 ms；这样定时器抖动不会累积成节奏误差；
- `samples_ready` 上限 50 ms 或 4×codec 帧（取大者）；超过时截断；
- 只有 `!is_usb_streaming` 时才 scrub ready_queue 的积压；串流中积压是活数据，不能丢。

#### 5.5.2 5 ms 泵

第一版统一 `audio_timer_interval = 5`：

- SBC：5 ms 内约 240 samples，够 1–2 个 128-sample 帧；填到接近 MTU 再请求发送；
- AAC：5 ms 内约 240 samples，约 4–5 个 tick 凑满 1024；每 tick 最多编码 1 个 AU；
- 定时器用 BTstack `btstack_run_loop_set_timer()`，时基 `btstack_run_loop_get_time_ms()`（底层 `esp_timer_get_time()`）；
- BTstack 任务优先级高于 USB/控制台，5 ms 定时误差应在 ±1 ms 内 **[待实测]**；
- 如果 FreeRTOS tick/日志导致抖动，先把日志搬出 BTstack 任务，再考虑提高任务优先级或改 10 ms 泵。

#### 5.5.3 发送与背压

- `codec_ready_to_send=1` 后，只有 `CAN_SEND_MEDIA_PACKET_NOW` 才发送；
- 发送回调里不要编码、不要 `printf`、不要阻塞；
- 如果连续 3 s 没有发送批准：丢弃 staged 数据、`samples_ready=0`、计数 `src_tx_stall_drops`、触发恢复；
- 如果 L2CAP/控制器队列满，BTstack 自己的流控会挡住 `can-send-now`；不要在应用层无限重试；
- 媒体包 RTP 头 12 B；SSRC 固定 0（与 macOS 空口行为一致，现有补丁 `sdk-patches/btstack-usbpods.patch`）；payload type 用 A2DP 动态类型（通常 96）。

### 5.6 延迟预算

| 环节 | 估计 | 说明 |
|---|---|---|
| USB 主机音频栈 | 5–20 ms | Windows WASAPI / Linux PipeWire 不同 |
| dongle slot 池 | 20–60 ms | 稳态深度；容量 170 ms 只作余量 |
| 编码 | 1–12 ms | SBC 很快；AAC 1024 帧一次编码 |
| BTstack/控制器队列 | 10–40 ms | ACL 缓冲、flush timeout 影响 |
| 空口 + 耳机缓冲 | 100–200 ms | A2DP 本身延迟，不可控 |
| 合计 | 约 150–300 ms | 第一版不追求低延迟；目标典型 <250 ms |

如果希望更低延迟：

- 降低 slot 稳态深度（SBC 8–12 槽、AAC 2 槽），但 adaptive 漂移余量变小；
- 不做 44.1/96k，避免重采样延迟；
- 不使用 UAC2 feedback 不会降低 A2DP 延迟，反而增加缓冲需求；
- 真正的低延迟需要耳机支持低延迟模式（aptX LL/LDAC LL/LE Audio），不在第一版。

### 5.7 CPU 与内存预算

#### 5.7.1 内部 SRAM 预算

| 项目 | 估算 | 说明 |
|---|---|---|
| BTstack + HCI + VHCI ring | 40–60 KB | Classic-only；ACL 8×1024 + 事件/命令队列 |
| FDK AAC 编码器 | 100–131 KB 峰值 | 2 声道优化后可能 ~74 KB；以实测为准 |
| PCM slot arena | 32 KB | SBC 64×512 或 AAC 8×4096 |
| USB FIFO/描述符 | 16–24 KB | ISO/CDC/HID/控制 + TinyUSB 内部 |
| 任务栈 | 30–36 KB | BTstack 16 KB、USB 8 KB、控制台 4 KB、设置 4 KB、监控 4 KB |
| `.data/.bss` + 系统/日志/NVS/驱动 | 60–80 KB | ESP-IDF 自身、CDC 环 4 KB、日志环 2 KB、静态数据 |
| **合计** | **约 280–370 KB** | 512 KB 内部 SRAM 留约 140–230 KB 余量 |

如果 FDK 峰值 131 KB 且保留 64 KB 固定 slot 池（比 32 KB arena 多 32 KB），合计约 316–401 KB，仍可放入 512 KB；但内部 SRAM 的最大连续块会变小，USB/DMA 分配要早做、用 `heap_caps` 指定能力。

#### 5.7.2 PSRAM 使用

16 MB PSRAM 主要放：

- 非实时日志/诊断历史；
- coredump 分区之外的转储缓冲；
- 未来 OTA/文件系统/Web UI；
- 可选的大块 PCM 历史（不推荐用于实时 slot）；
- FDK 的堆可以尝试放 PSRAM 以省内部 SRAM，但 cache miss 会增加编码时间，必须实测 **[待实测]**。

不要放 PSRAM：

- USB ISO/CDC/HID FIFO；
- BT VHCI ring；
- 中断/高频访问的 slot 元数据；
- 任务栈（除非确认 ESP-IDF 支持且性能可接受）。

#### 5.7.3 栈与堆监控

- BTstack 任务栈 16 KB（FDK 编码在任务内，虽然大块内存在 heap，但函数局部/临时数组要留余量）；
- USB 任务 8 KB；控制台 4 KB；设置 4 KB；监控 4 KB；
- 用 `uxTaskGetStackHighWaterMark()` 在 `stats` 里打印；
- 用 `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)` 监控内部 SRAM 最大块；
- 目标：运行 10 分钟后 BTstack 栈高水位 > 4 KB，内部 SRAM 最大块 > 80 KB。

### 5.8 音频通路错误处理

| 故障 | 检测 | 处理 |
|---|---|---|
| USB underrun（slot 空） | 泵取不到 slot | 暂停发送；`rtp_timestamp` 按墙钟前进；恢复时继续，不插静音帧；计数 `usb_underruns` |
| USB overrun（slot 满） | push 时 free 空/ready 满 | 丢最旧 ready 槽；计数 `usb_slot_push_drops`/`usb_slot_ready_full_drops` |
| 主机 EP close（alt 0） | `tud_audio_set_itf_close_EP_cb()` | 立即 flush；停泵；保留蓝牙连接；等 alt 1 重开 |
| 主机暂停（无 PCM 但 EP 未关） | `usb_stop_delay` 计数 | 超过 ~100 ms 视为停流；`set_usb_streaming(false)`；flush 策略与 EP close 一致 |
| AAC 编码错误 | `aacEncEncode()` 返回非 OK | 丢弃当前 slot；计数；连续 N 次错误则关闭/重开编码器；仍失败回退 SBC |
| 发送停滞 | `codec_ready_to_send` 持续 3 s 无批准 | 丢 staged；`samples_ready=0`；`src_tx_stall_drops++`；触发恢复/suspend |
| 控制器 flush | `HCI_EVENT_FLUSH_OCCURRED` | 不断链；计数；触发恢复；音乐短暂空洞由耳机掩盖 |
| 蓝牙断开 | `HCI_EVENT_DISCONNECTION_COMPLETE` | 停泵；flush slot；释放编码器；按回连策略重试 |
| 耳机 SUSPEND | AVDTP SUSPEND accept | 暂停泵；立即 re-START；3 s 后自愈重试，最多 3 次 |
| 内存不足 | `malloc`/`heap_caps_malloc` 返回 NULL | 释放编码器/日志；回退 SBC；必要时重启并记录 coredump |

原则：

- **A2DP 没有“静音帧”语义**：underrun 时不要发送全零 PCM 冒充音乐，否则耳机可能把它当内容播放；正确做法是暂停发送 + 时间戳按墙钟前进。
- **flush 是正常 damage signal，不是错误**：弱链路下控制器丢旧媒体包是设计行为；只要连接不断、空洞可恢复，就不要把它升级成断开。
- **所有计数器都要能在 CDC `stats` 里看到**，否则现场无法判断是 USB、编码还是蓝牙的问题。

---
## 6. 任务/中断/RTOS 划分、内存布局、时序与错误恢复

### 6.1 任务与中断划分

| 任务/上下文 | 核心 | 优先级 | 栈 | 职责 | 约束 |
|---|---|---|---|---|---|
| `btstack_task` | core 1 | 10 | 16 KB | BTstack run loop、HCI 事件、AVDTP/A2DP 发送泵、SBC/AAC 编码、AVRCP | 所有 BTstack API 只在这里调用；编码每 tick 有界 |
| `usb_task` | core 0 | 6 | 8 KB | `tud_task()`、USB 中断后半部、UAC2/CDC/HID 回调 | 不调用 BTstack；只推 PCM/命令/事件 |
| `console_task` | core 0 | 3 | 4 KB | CDC 行缓冲、命令解析、`OK/ERR/EVT` 输出 | 不阻塞 USB；命令排队给 BTstack |
| `settings_task` | core 0 | 2 | 4 KB | NVS 防抖提交、设备列表、恢复出厂 | 只写自己的 RAM 快照 + NVS |
| `monitor_task` | core 0 | 1 | 4 KB | 心跳检查、栈/heap 水位、计数器、coredump 标记 | BTstack/USB 任务各自 `esp_task_wdt_reset()`；monitor 检查心跳，不能代替被监控任务喂狗 |
| `led_timer` | 任意 | — | — | RGB 灯效 | `esp_timer` 或低优先级 timer，不阻塞 |
| USB DWC2 ISR | core 0 | 中断 | — | ISO/Bulk/Control 完成、SOF | 只做端点搬运/通知，不 `printf`、不 BTstack |
| VHCI 回调 | core 0/控制器 | 中断 | — | HCI 包收发 | 只拷 ring + 通知任务 |
| `esp_timer` | 任意 | 中断/任务 | — | 5 ms 泵、1 s 统计、超时 | BTstack timer 底层时基 |

核心分配理由：

- S31 的蓝牙控制器固定 core 0（`CONFIG_BT_CTRL_PINNED_TO_CORE_CHOICE_0`）；USB DWC2 中断也在 core 0，但 USB 主要是 DMA + 短 ISR，不会长时间占用；
- BTstack 主机 + 编码放 core 1，避免编码（AAC 单帧 4–12 ms）阻塞控制器/USB；
- 如果实测 USB SOF 与控制器在 core 0 争抢导致 ISO 丢包，可把 `usb_task` 改 pin core 1、`console_task` 留 core 0；这是调度参数，不改架构 **[待实测]**；
- 中断里绝不调用 BTstack、绝不 `printf`、绝不 `malloc`。

### 6.2 内存布局

#### 6.2.1 Flash 分区

16 MB Flash 建议：

| 分区 | 大小 | 用途 |
|---|---|---|
| bootloader | 默认 | ESP-IDF |
| partition table | 0x1000 | 自定义 |
| `factory` app | 4 MB | 第一版单 app；留 OTA 时再扩 |
| `nvs` | 64 KB | 应用设置 + BTstack TLV 链路密钥 |
| `coredump` | 64 KB | panic coredump |
| `storage` | 剩余 | 预留日志/未来 OTA/文件 |

`partitions.csv` 示例：

```text
# Name,   Type, SubType, Offset,  Size, Flags
nvs,      data, nvs,     0x9000,  0x10000,
phy_init, data, phy,     0x19000, 0x1000,
factory,  app,  factory, 0x20000, 0x400000,
coredump, data, coredump,0x420000,0x10000,
storage,  data, spiffs,  0x430000,0xB00000,
```

具体 offset 以 IDF `gen_esp32part.py` 校验为准；`factory` 4 MB 对 BTstack + FDK + TinyUSB 足够。

#### 6.2.2 内部 SRAM

| 区域 | 估算 | 放置方式 |
|---|---|---|
| `.data/.bss`、ESP-IDF 静态 | 60–80 KB | 链接器默认 |
| BTstack/HCI/VHCI | 40–60 KB | 静态 + 启动时 heap_caps |
| FDK 编码器 | 100–131 KB 峰值 | FDK 内部 `FDKcalloc/FDKmalloc`；用 `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` 或分配包装放内部 SRAM；configure 时分配 |
| PCM arena | 32 KB | 静态 `uint8_t pcm_arena[32768]` 或内部 heap |
| USB FIFO | 16–24 KB | `MALLOC_CAP_INTERNAL` + `MALLOC_CAP_DMA` |
| 任务栈 | 30–36 KB | FreeRTOS 静态/动态 |
| 日志/CDC 环 | 6 KB | 内部 SRAM |
| 系统余量 | 约 143–228 KB | 留给 TLS/未来/碎片 |

分配顺序：

1. 启动早期分配 USB DMA 缓冲（最大连续块最重要）；
2. 再初始化 BTstack/VHCI ring；
3. SET_CONFIGURATION 时分配 FDK；
4. 最后创建任务/日志；
5. 不要在运行中反复 `malloc/free` FDK；重连时 `aacEncClose()` 后重新 `aacEncOpen()`，但尽量复用同一块 heap。

#### 6.2.3 PSRAM

- `CONFIG_SPIRAM=y`，16 MB；
- `CONFIG_SPIRAM_USE_MALLOC=y`；
- 通过 `heap_caps_malloc(size, MALLOC_CAP_SPIRAM)` 显式分配非实时数据；
- 默认 `malloc()` 可能落到 PSRAM，热路径必须用 `heap_caps_malloc(..., MALLOC_CAP_INTERNAL)`；
- 不要在 PSRAM 上放 DMA 描述符/ISO FIFO；
- PSRAM cache 一致性按 ESP-IDF S31 文档处理 **[待实测]**。

### 6.3 时序

| 事件 | 周期/时限 | 说明 |
|---|---|---|
| USB SOF / ISO 包 | 1 ms（`bInterval=4`） | 192 B/ms；`tud_task()` 必须及时排空 |
| `tud_task()` 循环 | ≤1 ms 延迟 | `usb_task` 阻塞等待通知或 1 ms 超时 |
| 音频发送泵 | 5 ms | BTstack timer；实际 elapsed 记账 |
| AAC 帧 | 21.33 ms | 1024 samples；每 tick 最多 1 AU |
| SBC 帧 | 2.667 ms | 128 samples；每 tick 1–N 帧 |
| 设置防抖提交 | 200 ms | 用户命令后合并写入 |
| 状态统计 | 1 s | `stats` 计数器/水位 |
| inquiry | 最长 10 s | 控制台 `scan` |
| 配对确认超时 | 30 s | 数字比较模式 |
| 回连重试 | 1/2/5/10 s，最多 3 次 | 开机/断链后 |
| 任务看门狗 | 5 s | BTstack/USB/monitor 任务 |
| 启动到可播放 | <5 s | 不含主机枚举；HCI up + 回连另算 |

时序原则：

- USB 1 ms 节拍是硬实时的；`usb_task` 不能被日志/编码阻塞；
- BTstack 5 ms 泵是软实时的；编码单帧必须 <16 ms，最好 <12 ms；
- 设置/NVS 是后台的；不能在高优先级任务里 `nvs_commit()`；
- 所有超时用 `esp_timer_get_time()`/`xTaskGetTickCount()` 的单调时间，不用 `time()`。

### 6.4 状态机

#### 6.4.1 USB 设备状态

| 状态 | 进入条件 | 动作 | 退出 |
|---|---|---|---|
| DETACHED | 上电/复位 | 初始化 PHY/TinyUSB | 主机复位 → ATTACHED |
| ATTACHED | 收到总线复位/枚举开始 | 返回设备/配置描述符 | `SET_CONFIGURATION` → CONFIGURED |
| CONFIGURED | 配置已选 | CDC/HID 可用；UAC2 alt 0 | 主机 `SET_INTERFACE alt=1` → STREAMING |
| STREAMING | UAC2 AS alt 1 | 收 PCM、推 slot、启动/保持泵 | alt 0/暂停/断开 → STOPPING |
| STOPPING | EP close 或 100 ms 无 PCM | flush slot、停泵、保留 BT | alt 1 → STREAMING；USB 断开 → DETACHED |
| SUSPENDED | 总线 suspend | 停泵、降低日志、保留状态 | resume → CONFIGURED/STREAMING |
| ERROR | 枚举/端点错误 | 记录、`tud_disconnect/connect` 或复位 | 重新枚举 |

#### 6.4.2 蓝牙链路状态

| 状态 | 进入条件 | 动作 | 退出 |
|---|---|---|---|
| OFF | 上电 | 控制器初始化 | `hci_power_control(ON)` → HCI_UP |
| HCI_UP | BTstack WORKING | 设置本地名/MAC | 初始化完成 → IDLE |
| IDLE | 无目标设备 | 等待用户命令；3 s 后尝试自动回连 | `scan` → SCANNING；`pair` → PAIRING；回连 → CONNECTING |
| SCANNING | `scan` | inquiry；输出 `EVT SCAN` | 找到/超时 → IDLE |
| PAIRING | `pair <mac>` | `gap_connect` + SSP | 成功 → CONNECTING；失败/超时 → IDLE |
| CONNECTING | 有目标 MAC | ACL 连接 | `CONNECTION_COMPLETE` → CONNECTED |
| CONNECTED | ACL 建立 | `avdtp_source_connect` | 信令建立 → DISCOVERING |
| DISCOVERING | AVDTP 信令建立 | 发现 SEP/能力 | 能力扫描完成 → CONFIGURING |
| CONFIGURING | 选定 codec | SET_CONFIGURATION；初始化编码器 | 接受 + media 建立 → OPENING |
| OPENING | media L2CAP 建立 | 注册 flushable CID；START | START accept → STREAMING |
| STREAMING | START accept + 预充完成 | 5 ms 泵；RTP 发送 | SUSPEND/断开 → SUSPENDED/DISCONNECTED |
| SUSPENDED | AVDTP SUSPEND | 停泵；re-START | START accept → STREAMING；重试耗尽 → DISCONNECTED |
| DISCONNECTED | ACL 断开 | 停泵、flush、释放编码器 | 回连 → CONNECTING；用户停止 → IDLE |

#### 6.4.3 Codec 状态

| 状态 | 进入 | 动作 | 退出 |
|---|---|---|---|
| NONE | 初始/断开 | — | 能力扫描找到 codec → SELECTED |
| SELECTED | 注册表选中 | 发 SET_CONFIGURATION | 接受 → CONFIGURED；reject → NONE/下一个 |
| CONFIGURED | 配置接受 | 初始化编码器；配置 slot | OPEN → OPENING |
| OPENING | media 建立 | `on_media_open`；START | START accept → STREAMING |
| STREAMING | 泵运行 | fill/send | SUSPEND/断开 → RELEASED |
| RELEASED | 断开/切换 | 释放 FDK/状态 | 下一次连接 → SELECTED |

#### 6.4.4 Slot 池状态

| 状态 | 说明 | 事件 |
|---|---|---|
| INIT | free_queue 初始化，所有槽 FREE | `audio_slot_queue_init` |
| FILLING | USB 正在写半满槽 | 写满 → READY |
| READY | 等待编码 | pop → ENCODING |
| ENCODING | 编码器读取 | release → FREE |
| FLUSHING | freeze，清 ready/filling | 完成 → INIT/FREE |

#### 6.4.5 控制台/配对状态

| 状态 | 说明 |
|---|---|
| CONSOLE_IDLE | 等待行输入 |
| CONSOLE_LINE | 累积字符到 `\n`/128 B |
| CONSOLE_PARSE | 解析命令/参数，大小写不敏感 |
| CONSOLE_DISPATCH | 同步命令立即执行；BT 操作排入命令队列 |
| CONSOLE_WAIT | 等待 BTstack 结果；超时 5 s |
| PAIR_IDLE | 无配对 |
| PAIR_CONFIRM | 数字比较，等待 `pair confirm <code>` 或 30 s 超时 |

### 6.5 错误恢复矩阵

| 故障 | 检测 | 立即动作 | 恢复 | 用户可见 |
|---|---|---|---|---|
| USB EP close（alt 0） | `tud_audio_set_itf_close_EP_cb` | flush slot；停泵；保留 BT | 主机 alt 1 重开 → 预充 → 泵 | 短暂无声 |
| USB 暂停（无 PCM） | `usb_stop_delay > 100` | `set_usb_streaming(false)`；flush | 主机恢复推流 | 短暂无声 |
| USB 断开/重新枚举 | `tud_umount_cb` | 停 USB 任务；保留/停止 BT | 重新 `tusb_init`；主机重新枚举 | 设备短暂消失 |
| BT ACL 断开 | `HCI_EVENT_DISCONNECTION_COMPLETE` | 停泵；flush；释放编码器 | 回连 1/2/5/10 s，最多 3 次 | `EVT DISC` |
| AVDTP START reject | `SIGNALING_REJECT` | 记录；若 SUSPENDED 则重试 | 3 s 后 re-START，最多 3 次；仍失败断开重连 | `EVT ...` |
| 耳机 SUSPEND | `SIGNALING_ACCEPT SUSPEND` | 停泵；立即 re-START | 3 s 自愈重试 | 短暂停顿 |
| 控制器 flush | `HCI_EVENT_FLUSH_OCCURRED` | 计数；不断链；触发恢复 | 继续发送；耳机掩盖空洞 | 短暂空洞 |
| 发送停滞 3 s | `codec_ready_to_send` 超时 | 丢 staged；`samples_ready=0` | 触发 suspend/re-START | 短暂停顿 |
| AAC 编码错误 | `aacEncEncode != AACENC_OK` | 丢当前 slot；计数 | 连续错误则重开编码器；仍失败回退 SBC | 可能切 SBC |
| AAC 被耳机拒绝 | SET_CONFIGURATION reject | 标记 codec；尝试下一个 | 回退 SBC | `EVT CODEC SBC` |
| NVS 读写失败 | `ESP_ERR_NVS_*` | 用默认值；不阻塞启动 | 下次写入重试；必要时恢复出厂 | `EVT ERR NVS` |
| 任务看门狗 | `esp_task_wdt` 超时 | coredump；复位 | 启动后读 reset reason | 设备重启 |
| 内存不足 | `malloc` NULL | 释放编码器/日志；回退 SBC | 仍失败则重启 | 可能重启 |
| 电源跌落 | brownout reset | 记录 reset reason | 降低峰值/检查供电 | 设备重启 |

恢复原则：

- **先保连接，再保音质**：弱链路 flush 不要升级成断链；
- **先降级，再重启**：AAC 失败回退 SBC；编码器失败重开；内存不足释放缓存；
- **恢复要有上限**：re-START 3 次、回连 3 次、编码器重开 2 次；超过则断开/重启，避免死循环；
- **每次恢复都计数并输出 `EVT`**，现场可追溯。

### 6.6 并发与锁

| 共享对象 | 生产者 | 消费者 | 保护方式 |
|---|---|---|---|
| PCM free/ready 队列 | USB 任务 | BTstack 任务 | FreeRTOS queue；flush 分请求段（临界区置 `flush_pending`/`slot_pool_frozen`）和执行段（BTstack 任务内清队列） |
| `samples_ready` | BTstack 任务（历史上有 USB 上下文） | BTstack 任务 | `_Atomic uint32_t`；只做加减/赋值 |
| `filling_slot_idx/offset` | USB 任务 | flush（USB/BT） | 临界区；flush 时 freeze |
| 设置 RAM 缓存 | 任意任务 | 任意任务 | 短临界区或 mutex；只改字段 + `settings_mark_dirty()` |
| NVS 提交 | settings 任务 | — | 单任务串行；不允许多任务同时 `nvs_commit` |
| CDC TX 环 | 任意任务/日志 | USB 任务 | 短临界区；满则丢，绝不阻塞 |
| CDC RX 行缓冲 | USB 任务 | console 任务 | FreeRTOS stream buffer/queue |
| 命令队列 | console 任务 | BTstack 任务 | FreeRTOS queue；元素为命令 ID + 参数 |
| 事件队列 | BTstack 任务 | console 任务 | FreeRTOS queue；满则丢旧事件 |
| FDK 编码器 | BTstack 任务 | BTstack 任务 | 单任务独占；不在 USB/console 调用 |
| BTstack 协议栈 | BTstack 任务 | BTstack 任务 | 单线程；跨任务用 `btstack_run_loop_execute_on_main_thread()` |

规则：

1. **BTstack 不是线程安全的**：任何 `hci_*`/`l2cap_*`/`avdtp_*`/`a2dp_*`/`avrcp_*` 调用都必须在 `btstack_task` 里；
2. USB 回调只做“拷贝 + 入队”，不做编码、不做 BTstack、不 `printf`；
3. 中断里只置标志/拷 ring；不在中断里 `xQueueSend` 阻塞版本；
4. 临界区要短：只保护索引/标志，不在临界区里做 `memcpy` 大块或 FDK；
5. 不要在 BTstack 回调里打印大量日志；日志走环形缓冲，由低优先级任务输出；
6. `printf` 统一走 CDC 环（4 KB，满则丢），不直接写 UART/USB。

### 6.7 启动顺序

```text
上电/复位
  │
  ├─ 读 reset reason（brownout/panic/watchdog/software）
  ├─ nvs_flash_init()
  ├─ settings_init()：加载应用设置；失败用默认值
  ├─ board_init()：GPIO、LED、VBUS 检测
  ├─ usb_phy_init() + tusb_init()：USB 先可用，便于早期日志
  ├─ esp_bt_controller_init()
  ├─ esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT)
  ├─ btstack_init() + hci_init() + l2cap_init()
  ├─ avdtp_source_init()/a2dp_source_init() + avrcp_init() + sdp_init()
  ├─ 创建 btstack_task / usb_task / console_task / settings_task / monitor_task
  ├─ hci_power_control(HCI_POWER_ON)
  ├─ HCI WORKING：设置本地名/MAC；3 s 后回连
  └─ 进入正常运行
```

顺序约束：

- NVS 必须在 BTstack TLV 之前；
- USB PHY/TinyUSB 要在控制台之前（否则看不到早期日志）；
- BT 控制器要在 BTstack HCI 之前；
- 设置要在 USB 描述符/产品名字符串之前（序列号/名称可能来自设置）；
- 任务创建要在 BTstack/HCI 初始化之后，避免任务调用未初始化 API。

启动失败处理：

- NVS 初始化失败：擦除/重建 NVS，记录 `EVT ERR NVS`；
- BT 控制器初始化失败：USB/CDC 仍可用，控制台报错；不重启循环；
- USB 初始化失败：重试 3 次，仍失败则只跑 BT + 控制台（无 USB 时无法配网，但便于调试）；
- 回连失败：保持 IDLE，等待用户命令。

### 6.8 可观测性

第一版必须有足够的计数器，否则现场无法定位问题。

| 计数器 | 含义 | 正常表现 |
|---|---|---|
| `usb_rx_bytes` | UAC2 收到的字节数 | 播放时持续增长 |
| `usb_slot_push_drops` | USB 入队丢弃 | 偶发；持续增长说明编码/发送跟不上 |
| `usb_slot_ready_full_drops` | ready 满导致丢槽 | 偶发；持续增长说明泵太慢 |
| `usb_slot_scrubs` | 空闲时清理积压 | 空闲/暂停时偶发 |
| `usb_underruns` | 泵取不到数据 | 偶发；持续增长说明 USB 断流/漂移 |
| `src_tx_pkts` | 已发送媒体包 | 串流时持续增长 |
| `src_tx_stall_drops` | 发送停滞丢包 | 偶发；持续增长说明链路差 |
| `src_ts_snaps` | RTP 时间戳跳变 | 暂停/恢复/欠载时偶发 |
| `usbpods_flushable_tx_count` | 被标为可冲刷的媒体包 | 串流时持续增长；为 0 说明 CID 未注册 |
| `usbpods_flush_occurred_count` | 控制器自动冲刷事件 | 弱链路时增长，连接不断 |
| `usbpods_enhanced_flush_done_count` | 手动 Enhanced Flush 完成 | 堵塞时增长 |
| `aac_encode_us_p99` | AAC 单帧编码 P99 | <12 ms |
| `btstack_stack_high_water` | BTstack 任务栈余量 | >4 KB |
| `heap_internal_largest` | 内部 SRAM 最大块 | >80 KB |

控制台：

- `status`：连接状态、耳机名称/地址、当前 codec、采样率、音量、RSSI（可选）；
- `stats`：上述计数器 + 栈/heap 水位；
- `EVT ...`：扫描结果、连接/断开、codec、flush、错误；
- `log` 级别：`error/warn/info/debug`；HCI dump 只在调试构建打开。

日志原则：

- 热路径不打印；错误/状态变化才打印；
- 日志走 4 KB CDC 环，满则丢最旧；
- 不在 BTstack 回调里直接 `printf` 大段 hex；
- coredump 分区保存 panic 现场；启动时打印 reset reason。

---

## 7. 文件级迁移映射

> 本章回答“哪个文件搬、哪个文件改、哪个文件删、各要多少工作量”。架构与数据流见第 3–6 章，本章不重复。  
> 基线：本仓库 2026-12-06 工作副本；行数为 `wc -l` 实测值。目标工程暂名 `s31-usbpods`。  
> 估算口径：1 名熟悉本工程的嵌入式工程师，含编码、联调、自测；不含硬件改板、认证和法务时间。

### 7.1 分类口径

| 分类 | 含义 | 典型工作量 | 验收方式 |
|---|---|---|---|
| **A 直接复用** | 纯 C/接口不变，只改 include 或构建 | 0–0.5 人日/文件 | 编译通过 + 原逻辑不变 |
| **B 适配** | 业务逻辑保留，替换平台/驱动/存储接口 | 0.5–5 人日/文件 | 原行为在 S31 上可复现 |
| **C 重写** | 与 Pico/裸机架构绑定，或协议形态改变 | 3–10 人日/文件 | 新实现通过对应里程碑验收 |
| **D 第一版不适用** | 不在第一版范围，或平台专用 | 0（保留文件/桩） | 不参与构建，扩展点可查 |

补充规则：

1. **“复用”不等于“零风险”**：`codec_sbc.c` 是 A 类，但仍要验证 BTstack SBC encoder 在 RISC-V 上的输出与 RP2350 一致（码流、bitpool、帧数）。
2. **删除平台代码时先找“隐形依赖”**：`pico_w_led.c` 里藏着被全工程调用的 settings shim（`read_uint8_last_flash()`、`read_slot1_mac()`、`read_settings_byte()` 等），LED 可以重写，这些函数必须先迁走。
3. **第一版不编译的 codec 文件仍保留在仓库**：`codec_aaceld.c`、`codec_ldac.c`、`codec_lhdc.c`、`aosp/` 是后续版本的扩展点，不删源码，只从 CMake 源列表移除。
4. **BTstack 上游代码不复制进本仓库**：用 `BTSTACK_ROOT` out-of-tree 引用，补丁放在 `patches/btstack/`，升级时逐条重打。

### 7.2 文件级迁移总表

| 现有文件 | 行数 | 类 | 目标位置（`s31-usbpods/`） | 处理方式与替换点 | 人日 | V1 编译 |
|---|---:|---|---|---|---:|---|
| `src/btstack/btstack_avdtp_source.c` | 4412 | B（大改） | `main/bt/btstack_avdtp_source.c` | 保留 slot 池 push/pop/flush 语义（容量按第 5.2.2 节改 32 KB arena）、pump 节拍、RTP 打包、发送门控、AVDTP 事件骨架；删 Core1/relay/AAP/HFP/LED/console/watchdog；`pico/util/queue`、`pico/multicore`、`hardware/sync` 换 FreeRTOS/自建 SPSC；`dnow()` 换 `esp_timer_get_time()` | 8–12 | 是 |
| `src/btstack/btstack_avdtp_source.h` | 120 | B | `main/bt/` | 公共 API 基本保留；删 `radio_is_absent()`、`bt_link_tx_power()` 等 Pico 语义 | 1 | 是 |
| `src/btstack/a2dp_engine.h` | 118 | A | `main/bt/` | `_Atomic uint32_t samples_ready` 保留；确认 4 字节对齐、RV32 上 lock-free | 0.2 | 是 |
| `src/btstack/btstack_hci.c` | 663 | B | `main/bt/btstack_hci.c` | 保留 HCI 事件状态机、扫描/配对/回连、链路键迭代；删 `watchdog_hw`、LED、settings shim、relay 相关注释/归属判断、HFP SDP hide 调用；链路键 TLV 改 NVS | 3–4 | 是 |
| `src/btstack/btstack_hci.h` | 26 | A | 同上 | 接口不变 | 0.1 | 是 |
| `src/btstack/codec/codec.h` | 101 | A | `main/bt/codec/` | 不变 | 0 | 是 |
| `src/btstack/codec/codec_registry.c` | 32 | B | 同上 | 表裁到 `codec_aac_ops`、`codec_sbc_ops`；保留 `codec_enabled()` 与后续插入点 | 0.2 | 是 |
| `src/btstack/codec/codec_sbc.c` | 298 | A | 同上 | 只改 include/构建；验证 SBC 帧头、bitpool、时间戳 | 0.5 | 是 |
| `src/btstack/codec/codec_aac.c` | 444 | B | 同上 | FDK 头与 `aacenc_lib.h` 保留；重建 RISC-V FDK；LATM 打包保留；AAC-LC 对象类型/码率协商保留 | 2–3 | 是 |
| `src/btstack/codec/codec_fdk.h` | 20 | A | 同上 | 不变 | 0 | 是 |
| `src/btstack/codec/codec_aaceld.c` | 142 | D | 保留源码 | 第一版不编译；Apple AAC-ELD 扩展点 | 0 | 否 |
| `src/btstack/codec/codec_ldac.c` | 339 | D | 保留源码 | 第一版不编译；LDAC 扩展点 | 0 | 否 |
| `src/btstack/codec/codec_lhdc.c` | 350 | D | 保留源码 | 第一版不编译；LHDC 扩展点 | 0 | 否 |
| `src/btstack/aosp/a2dp_vendor_ldac_constants.h` | 61 | D | 保留源码 | LDAC 常量；不编译 | 0 | 否 |
| `src/btstack/btstack_hfp_battery.c/.h` | 411/24 | D | 删除编译 | V1 不做 HFP、不显示耳机电量；如需保留源码可放 `future/` | 0 | 否 |
| `src/btstack/btstack_sink_relay.h` | 43 | D | `main/bt/stubs/` | 保留 Lite 式空实现，避免 transport 大改 | 0.2 | 是（桩） |
| `src/btstack/btstack_aap.h` | 53 | D | 同上 | 保留空实现（AirPods 中继不在 V1） | 0.2 | 是（桩） |
| `src/lite_stubs.c` | 89 | B | `main/bt/stubs/usbpods_stubs.c` | 作为桩模板；新增/调整 AAP、relay、license、HFP 桩；删 WebHID 桩 | 0.5 | 是 |
| `src/console.c/.h` | 445/17 | C | `main/console/` | 改成 CDC 行命令解析器；保留状态字段与按键动作映射思路；删 Pico stdin、AAP/HFP 电量、LDAC/LHDC/ELD 开关、LED/MAC shim | 2–3 | 是 |
| `src/settings.c/.h` | 359/175 | B | `main/settings/` | 保留 RAM 缓存、dirty、200 ms 防抖；后端裸 Flash → NVS；删 `board_type`、`relay_*`、`game_level`、`ldac/lhdc/eld/hfp` 字段 | 2–3 | 是 |
| `src/pico_w_led.c/.h` | 114/35 | C（拆分） | `main/board/board.c`（LED）+ `main/settings/settings_shim.c` | LED 改 ESP-IDF RMT/LEDC；**settings shim 必须迁到 settings/board 层**，不能随 LED 一起丢 | 1–2 | 是 |
| `src/main.c` | 759 | C | `main/app_main.c` | 重写为 `app_main` + FreeRTOS 任务；删 vreg/clock/QMI/XIP/Flash JEDEC/QE/CYW43 引脚探测/MSPLIM/HardFault 取证；保留任务划分思想 | 4–6 | 是 |
| `src/resamp44.c/.h` | 47/34 | D | 保留源码 | 仅 AAC-ELD 44.1→48 用；V1 固定 48 kHz | 0 | 否 |
| `src/memmap_bigstack.ld` | — | D | 删除 | RP2350 链接脚本 | 0 | 否 |
| `pico_sdk_import.cmake` | — | D | 删除 | Pico SDK 构建入口 | 0 | 否 |
| `src/boards/*` | 80+150 | D | 删除 | RP2350 板级定义 | 0 | 否 |
| `src/version.h` | 23 | A | `main/version.h` | 版本号机制保留 | 0 | 是 |
| `src/tinyusb/uac.c` | 1070 | B/C | `main/usb/uac2.c` | 保留 UAC2 clock/FU 回调、音量 LUT、HID 键队列、alt-setting/EP close flush、`audio_control_task` 逻辑；换 `tusb_init/tud_task/tud_audio_*` 绑定；删 WebHID 钩子、connmode 2/3 软重插 | 5–8 | 是 |
| `src/tinyusb/uac.h` | 19 | B | 同上 | 裁剪 Pico 侧原型 | 0.2 | 是 |
| `src/tinyusb/usb_descriptors.c` | 501 | B | `main/usb/usb_descriptors.c` | 保留设备/字符串/PID 逻辑；重写复合配置；删 UAC1、noaudio、BOS/WebUSB、vendor HID 集合；补 Device Qualifier + Other Speed Configuration | 3–5 | 是 |
| `src/tinyusb/usb_descriptors.h` | 117 | B | 同上 | 实体 ID/接口枚举保留；`TUD_AUDIO_*` 宏按 HS 重算 | 1 | 是 |
| `src/tinyusb/usb_serial.c` | 177 | B | `main/usb/usb_serial.c` | 保留环形缓冲与 drop-on-full；换 TinyUSB CDC 回调；删 `pico/stdio`、UART 镜像、1200 bps BOOTSEL | 1–2 | 是 |
| `src/tinyusb/uac1_device.c` / `uac1_descriptors.h` | 343/72 | D | 保留源码 | UAC1 不在 V1；且是 TinyUSB 0.18/rp2040 app driver，不可直接搬 | 0 | 否 |
| `tusb_config.h` | 204 | C | `main/usb/tusb_config.h` | 重写；`CFG_TUD_AUDIO/CDC/HID`、HS、RHPORT0、端点/FIFO；adaptive 基线 feedback=0 | 1–2 | 是 |
| `btstack_config.h` | 103 | B | `components/btstack_config/include/btstack_config.h` | 裁 HFP/SCO/RFCOMM/relay；`MAX_NR_AVDTP_CONNECTIONS=1`、SEP=3；保留 ERTM；NVM → NVS；控制器缓冲数按 S31 重标 | 1 | 是 |
| `CMakeLists.txt` | 319 | C | `CMakeLists.txt` + `main/CMakeLists.txt` | 改 ESP-IDF 组件/CMake；删板卡选择、SDK 补丁检查、`pico_*` 链接、UF2/网页发布；保留 FDK 构建思路 | 3–5 | 是 |
| `sdk-patches/btstack-usbpods.patch` | — | B | `patches/btstack/usbpods-1.8.3.patch` | 重打到 BTstack v1.8.3；保留 4 个行为补丁，删 HFP-AG 补丁；逐条在 S31 重测 | 2–4 | 是 |
| `sdk-patches/tinyusb-usbpods.patch` | — | D | 删除 | rp2040 DCD 专用 | 0 | 否 |
| `3rd-party/fdk-aac` | 2.0.3 | B | `third_party/fdk-aac/` | RISC-V 重建；删 `FDK_ARM_ARCH`；编码器子集 | 2–3 | 是 |
| `3rd-party/ldacBT` | — | D | 保留源码 | V1 不编译 | 0 | 否 |
| `3rd-party/lhdcv5` | — | D | 保留源码 | V1 不编译；Rust target 与 S31 无关 | 0 | 否 |

合计：约 **46–71 人日** 的“文件搬迁 + 适配”工作量；加上跨模块联调、测试、标定与文档，对应第 9 章 58–90 人日的总预算。

### 7.3 平台依赖替换清单

这张表用于回答“编译报错时该找谁”。每一行都必须改，不存在“先留着”的选项。

| Pico 依赖 | 典型位置 | S31 / ESP-IDF 替换 | 注意 |
|---|---|---|---|
| `pico/multicore` + `core1_encoder_active` | `btstack_avdtp_source.c:54,1025-1113` | 删除 Core1 编码循环；第一版编码在 BTstack 任务内，测出 CPU 压力后再拆 `encoder_task` 到 core 1 | 拆任务时 slot 队列改成 SPSC，不能让两个任务同时 push/flush |
| `pico/util/queue` | slot 池 `:764-766`、编码帧队列 | FreeRTOS `QueueHandle_t`；或自建单生产者/单消费者环形队列 | USB 回调不能阻塞；满了丢最旧 slot 并计数 |
| `hardware/sync` 临界区 | `settings.c:122`、transport 的 IRQ-off 窗口 | `portMUX_TYPE` + `taskENTER_CRITICAL` / `portENTER_CRITICAL_SAFE` | 临界区只保护索引，不包 `memcpy`/编码 |
| `watchdog_hw->scratch[]` | `btstack_avdtp_source.c:1868,2190,2472`、`btstack_hci.c:213,587` | 删除；用 `esp_task_wdt` + ESP-IDF coredump + 阶段计数器 | 保留“阶段标记”思路，写到 RTC memory 或日志环形缓冲 |
| `time_us_64()` / `to_ms_since_boot(get_absolute_time())` | `main.c:214`、`uac.c:647,694`、transport 多处 | `esp_timer_get_time()`（µs）/ `xTaskGetTickCount()`（tick） | BTstack 的 `btstack_run_loop_get_time_ms()` 由 port 提供；不要混用 tick 与 ms |
| `repeating_timer` 500 µs / 20 ms | `main.c:508,681` | 删除；TinyUSB 独立任务跑 `tud_task()`；周期任务用 `esp_timer` 或 `vTaskDelayUntil` | 500 µs 软件定时器在 FreeRTOS 下抖动大，不能作为 USB 节拍 |
| `flash_range_erase/program` + XIP 直读 | `settings.c:25-26,97-146`、BTstack TLV 最后 2 扇区 | NVS：应用 namespace + `btstack_tlv_esp32` | NVS 有磨损均衡；不要把 200 ms 防抖直接变成 200 ms NVS 写 |
| `pico/stdio_uart` / `printf` | `usb_serial.c:96-113`、全工程日志 | `esp_log` + 自有 CDC 环形缓冲；UART 只作调试镜像 | BTstack 回调里不要同步 `printf` 大段日志 |
| `cyw43_arch_*` / `bt_link_tx_power()` | `main.c:609,655`、`pico_w_led.c:36,49`、`btstack_avdtp_source.c:1485-1491` | 全部删除；S31 用内置控制器 | 原“BTstack run loop 跑在 CYW43 后台 IRQ”的无锁前提消失，见 7.4.1 |
| `pico/bootrom` reset | `main.c:29,50-53` | `esp_restart()` | 恢复出厂后调用 `settings_flush()` 再重启 |
| PIO WS2812 | `pico_w_led.c:33-53` | RMT TX 或 LEDC + 自带 WS2812 编码 | 第一版 1 颗 RGB；无灯也不影响功能 |
| `__not_in_flash_func` / `__no_inline_not_in_flash_func` | `main.c:48,75` | 删除；必要时 `IRAM_ATTR` | S31 内部 SRAM 与 Flash 访问模型不同，不要机械替换 |
| MSPLIM / naked HardFault / Thumb 位 | `main.c:327-361` | 删除；ESP-IDF panic handler + coredump | 崩溃取证改看 coredump 与 `esp_reset_reason()` |
| `_Atomic uint32_t` | `a2dp_engine.h:40` | 保留 C11 atomic；确认 RV32A 原子指令与 4 字节对齐 | 不要用 `volatile` 替代原子 RMW |

### 7.4 蓝牙与传输核心文件

#### 7.4.1 `btstack_avdtp_source.c`（4412 行，最大单项）

**保留（约 3000 行）**

- slot 池的 push/pop/release/flush 语义：`audio_slot_push_samples()`、`audio_slot_pop()`、`audio_slot_release()`、`audio_slot_flush_exec()`（`:693-1013`）。**容量按第 5.2.2 节改成 32 KB arena**（SBC 64×512 B 或 AAC 8×4096 B），不是保留 RP2350 的 64 KB 固定池。
- 发送节拍与节奏信用：`avdtp_audio_timeout_handler_inner()` `:1866-2274`，包括 `samples_ready` 按墙钟累计、50 ms 封顶、主机空闲 scrub。
- codec 分派、can-send 门控、SBC/AAC 发送路径：`:2276-2546`、`:666-689`。
- RTP 时间戳、hole-snap、恢复逻辑、AVDTP 事件骨架：`:2680-3408`。
- codec 选择梯与 `btstack_main()` 注册顺序：`:4004-4038`、`:4316-4410`。

**删除或 `#if` 裁掉**

- Core1 AAC-ELD 编码循环：`:1025-1113`。
- relay/AAP/HFP/license 分支与 include：`btstack_sink_relay.h`、`btstack_aap.h`、`btstack_hfp_battery.h`。
- LED/console/settings 的直接调用：改为事件/接口调用，不在 transport 里操作 UI。
- CYW43 `bt_link_tx_power()`：`:1485-1491`、`:2810`；relay 归属判断 `:2761`；HFP teardown blame `:3399-3402`。
- LDAC/LHDC/AAC-ELD 的配置、发送、速率分支：用 `#ifdef ENABLE_CODEC_*` 包住，V1 全部关闭。
- `resamp44` 路径：`:1399-1405`。

**替换**

| 原点 | 新实现 |
|---|---|
| `queue_init()` / `queue_add_blocking()` / `queue_try_remove()` | `audio_queue`：单生产者（USB 任务）写、单消费者（BTstack 任务）读；索引用 `_Atomic` 或临界区 |
| `critical_section_t` / `save_and_disable_interrupts()` | `portMUX_TYPE` + `taskENTER_CRITICAL`；只保护 free/ready 索引与 flush 标志 |
| `dnow()` / `time_us_64()` | `esp_timer_get_time()/1000`，统一 ms |
| `watchdog_hw->scratch[7] = stage` | `usbpods_stage_set(stage)`：写 RTC memory + 环形日志，供 panic 后读取 |
| `l2cap_set_flushable_local_cid()` / `gap_enable_link_watchdog(200)` | 保留调用；BTstack 补丁重打后在 S31 重测（见 7.7.3） |
| `printf` 状态日志 | `usbpods_log()` 环形缓冲；BTstack 任务只入队，不直接写 CDC |

**并发模型（必须重做）**

原代码的 `audio_slot_push_samples()` 与 `audio_slot_flush_exec()` 依赖“两者都在 USB 上下文串行执行”这一论证（`:417-427`）。S31 上至少有三个上下文：

1. TinyUSB 任务：UAC2 RX 回调，push PCM；
2. BTstack 任务：pump、pop、发送、flush；
3. 控制台任务：命令触发的 flush/rebuild。

第一版推荐**收敛为两个上下文**：

- TinyUSB 回调只把 PCM 写进一个 1–2 ms 的 SPSC 环形缓冲（`usb_pcm_ring`），不在回调里切 slot；
- 一个 `audio_pipeline_task`（可与 BTstack 同任务）负责从 ring 取 PCM、切 slot、push、flush、pop、编码、送 AVDTP。

这样 slot 池只被一个任务访问，`flush_exec` 与 `push` 的竞态从设计上消失；`samples_ready` 仍保留原子，因为 BTstack 定时器与 pipeline 可能不在同一调用栈。

如果为了 CPU 余量把编码拆到独立任务，则 slot 池必须改为“USB ring → slot 池（编码任务独占）→ frame 队列（BTstack 任务独占）”，并保持单生产者/单消费者。

**估算**：删/改约 600–900 行，新增队列/日志/接口约 200–300 行；8–12 人日（含 SBC 链路联调）。

#### 7.4.2 `btstack_hci.c`（663 行）

| 处理 | 内容 |
|---|---|
| 保留 | HCI 事件状态机、inquiry、remote name、SSP 配对、回连、链路键迭代 `:516-579`、本地名设置 |
| 删除 | `hardware/watchdog.h` `:213,587`、Pico LED `:13`、settings shim `:14` 及 `read_slot*`/`read_uint8_last_flash` 调用点、relay 相关注释/归属判断、`hfp_battery_sdp_hide()` `:139-161` |
| 替换 | 链路键 TLV → `btstack_tlv_esp32`（NVS）；watchdog scratch → 阶段计数器；LED → 事件回调；relay 判断 → 固定“耳机链路” |
| 新增 | `HCI_Read_Local_Supported_Features` 结果解析与日志；`HCI_Read_Automatic_Flush_Timeout` 自定义命令（若 BTstack 无现成命令） |

估算：3–4 人日。

#### 7.4.3 codec 文件

- `codec_sbc.c`（298 行，A）：BTstack 内置 SBC encoder，无平台依赖。只需确认 include 路径与 `ENABLE_A2DP_SOURCE` 宏。SBC 仍是“永远可用”的回退码流。
- `codec_aac.c`（444 行，B）：保留 `aacEncOpen/SetParam/Encode` 调用、LATM `StreamMuxConfig`、对象类型（MPEG-2 LC 0x80 / MPEG-4 LC 0x40）、MTU 预算。改动集中在 FDK 构建与内存配置：
  - `aacEncOpen(&handle, 0, 2)` 的 2 声道配置；
  - `AACENC_MAX_CHANNELS`/动态内存按 2 声道裁剪（实测默认 85,616 B → 2 声道 28,304 B，见 8.6）；
  - `codec_storage[1500]` 对 AAC-LC 足够（单 AU ≤ 656 B）；不要按 AAC-ELD 的三帧假设分配。
- `codec_registry.c`（32 行，B）：V1 表只留 `codec_aac_ops`、`codec_sbc_ops`；`codec_enabled()` 读 NVS `codec_dis`；保留注释标明 LDAC/ELD/LHDC 的插入位置。
- `codec.h` / `a2dp_engine.h`：A 类，不改接口；`codec_storage[1500]` 保留。

估算：SBC 0.5 人日，AAC 2–3 人日，registry 0.2 人日。

#### 7.4.4 功能桩（`lite_stubs.c` 模板）

V1 仍会被 transport/HCI 引用的 Full 功能：

| 符号/模块 | V1 桩行为 | 说明 |
|---|---|---|
| `btstack_aap_*` | 返回“不支持”，不创建 AAP 通道 | AirPods 中继不在 V1 |
| `btstack_sink_relay_*` | 空实现；`bt_sink_relay_mix()` 不混音 | transport 里的调用点可保留 |
| `license_*` / 授权 | 恒 true 或空实现 | V1 不做授权 |
| `btstack_hfp_*` | 不编译；如被引用则返回 0 | V1 不做 HFP 电量 |
| WebHID | 删除，不保留桩 | 描述符和回调都不再存在 |

估算：0.5 人日。

#### 7.4.5 `console.c` 与 `settings.c`

**`console.c`（C 类，2–3 人日）**

- 旧实现是单键菜单（`console_key()` `:303-434`），依赖 `HAVE_BTSTACK_STDIN`、Pico UART、AAP/HFP 电量、LDAC/LHDC/ELD 开关。
- V1 改成 CDC 行命令解析器：
  - 输入：`\n` 结尾的 ASCII 行，最长 128 字节，大小写不敏感；
  - 输出：`OK` / `ERR <code>` / `EVT ...`；
  - 命令表见 8.8.3；
  - 命令解析在控制台任务，BTstack 操作通过 `btstack_run_loop_execute_on_main_thread()` 排队。
- 可复用的是“动作映射”和“状态字段”，不是按键扫描。

**`settings.c`（B 类，2–3 人日）**

- 保留：RAM 缓存、`settings_mark_dirty()`、`settings_tick()` 200 ms 防抖、`settings_flush()`、saved-device 列表的去重/MRU 逻辑。
- 替换：`STORE_BASE`/`flash_range_erase/program`/XIP 直读 → NVS。NVS schema 见 8.5.2。
- 删除字段：`board_type`、`relay_*`、`phone[]`、`game_level`、`eld_rate`、`ldac_quality`、`lhdc_rate`、`hfp_en`、`connmode`、`btn_mode`、`usbset` 里的 UAC1/RATE44/RELAY/GAME 位。
- 保留字段：`cur_slot`（V1 只用 1/2）、音量、`codec_dis`、saved headset 列表（2 个可用，存储 8 个）、`last_dev`、`flush_ms`、本地名。
- 迁移：RP2350 的设置不迁移到 S31；首次启动写默认值，重新配对。

### 7.5 USB 设备文件

#### 7.5.1 `uac.c`（1070 行，B/C）

| 部分 | 处理 |
|---|---|
| UAC2 Clock Source / Feature Unit 请求 `:374-557` | 保留逻辑；请求处理函数签名按 TinyUSB 版本调整 |
| 音量映射 LUT `:945-962` | 保留；确认 0–127 与 dB 曲线不变 |
| HID 媒体键队列 `:156-223` | 保留；改由 AVRCP 事件入队 |
| alt-setting / EP close flush `:561-618` | 保留语义；TinyUSB 回调名/参数按新版本改 |
| `tusb_init()` / `tud_task()` / `tud_audio_*` `:297-337` | 全部替换为 ESP-IDF `usb_new_phy()` + `tusb_init()` + 独立任务；接口按 `espressif/tinyusb` 版本调整 |
| WebHID 钩子 `:123-146,330-338` | 删除 |
| connmode 2/3 运行时软重插 `:247-294` | 删除；V1 固定单配置 |
| `audio_control_task` `:964` | 保留音量/HID 同步逻辑；改成 FreeRTOS 任务或并入控制台任务 |

估算：5–8 人日（含 HS 描述符联调）。

#### 7.5.2 `usb_descriptors.c` / `.h`（B 类）

- 保留：设备描述符框架、字符串、PID/VID 选择逻辑、UAC2 实体链（Clock Source → Input Terminal → Feature Unit → Output Terminal → AS 接口）。
- 删除：UAC1 配置（`:305-329`）、noaudio 配置（`:341-351`）、BOS/WebUSB（`:370-419`）、vendor HID 集合（`:211-278`）。
- 重写：复合配置的接口号/端点号/IAD；HS 的 `wMaxPacketSize`/`bInterval`；Device Qualifier 与 Other Speed Configuration；CDC 的 512 B bulk / 16 B notification；HID 8 B。
- 注意：HS 下 `TUD_AUDIO_EP_SIZE` 的 28 B（bInterval=1）与 FS/other-speed 的 196 B（bInterval=4）不能混用；qualifier 缺失会导致 Windows Code 10/43。
- 估算：3–5 人日。

#### 7.5.3 `usb_serial.c`（B 类）

- 保留：环形缓冲、drop-on-full、按行/按块发送。
- 替换：`pico/stdio` 驱动、UART 镜像、1200 bps BOOTSEL 触发。
- 新增：TinyUSB CDC RX 回调 → 控制台任务队列；CDC TX 由 `tud_cdc_write()`/`tud_cdc_write_flush()` 驱动；用 `tud_cdc_connected()` 判断主机是否打开串口。
- 估算：1–2 人日。

#### 7.5.4 `uac1_device.c` / `uac1_descriptors.h`

D 类，不编译。注意它是 TinyUSB 0.18/rp2040 专用 app driver（`usbd_edpt_iso_alloc/activate`），即使以后做 UAC1，也不能直接搬；要按 S31 的 TinyUSB 版本重写。

### 7.6 启动、板级与存储

#### 7.6.1 `main.c` → `app_main.c`（C 类，4–6 人日）

删除：

- `vreg_set_voltage` / `set_sys_clock_khz` `:389-391`；
- QMI/XIP/Flash JEDEC/QE `:515-563`；
- CYW43 引脚探测 `:380-563,584-652`；
- 500 µs USB 定时器 `:507-508`、20 ms 主循环定时器 `:681`；
- MSPLIM、naked HardFault、scratch 取证 `:272-361`；
- `pico/bootrom`、`pico/flash`、`pico/stdio_uart`。

保留/重写：

- 启动顺序：`nvs_flash_init()` → `esp_bt_controller_init/enable` → `btstack_init()` → `usb_phy_init()`/`tusb_init()` → 启动任务；
- 任务划分：BTstack run loop（core 1）、TinyUSB（core 0）、console（core 0）、LED/状态（任意）、看门狗；
- 看门狗：`esp_task_wdt` 监控 BTstack 任务与 audio pipeline；USB 任务不喂狗但也不能长时间阻塞；
- 崩溃：启用 coredump（UART 或 Flash），记录 `esp_reset_reason()`、阶段计数器、最后 HCI 事件。

#### 7.6.2 `settings.c` → NVS

见 8.5。要点：

- 设置写入只在 `settings_tick()` 的防抖任务里做，NVS 写不放在 USB/BT 回调；
- 音量这种高频变化先写 RAM，静置 1 s 或断开连接时再落 NVS；
- 恢复出厂：`nvs_flash_erase_partition()` 或删除 `usbpods` namespace，再 `esp_restart()`；
- 链路密钥由 BTstack TLV 管理，不与应用设置混在同一 namespace。

#### 7.6.3 `pico_w_led.c` 拆分（C 类，1–2 人日）

必须拆成两部分：

1. **LED 驱动**：WS2812/RGB → ESP-IDF RMT 或 LEDC；保留状态机（未配对/扫描/连接/播放/弱链路/错误）。
2. **settings shim**：`read_uint8_last_flash()`、`read_slot1_mac()`、`read_settings_byte()` 及其 `write_*` 对应函数被 `uac.c`、`btstack_hci.c`、`console.c`、`main.c` 调用。V1 直接改成 `settings_*` 接口：
   - `read_uint8_last_flash()` / `write_uint8_last_flash()` → `settings()->cur_slot`（V1 只用 1/2）；
   - `read_slot1_mac()` / `read_slot2_mac()` 及 `write_*` → `settings()->slot[0/1].mac`；
   - `read_settings_byte()` / `write_settings_byte()` → 显式字段读取（V1 只保留 `codec_dis`、`boot_conn` 等位）；
   - 本地名/`bt_mac` 缓存 → 从 NVS `local_name`/`bt_mac` 读取，不要依赖 Pico 的 `pico_unique_board_id`。

**这是最容易漏的移植点**：如果只重写 LED 而删掉 shim，编译会在 USB/console 处报一堆未定义符号。

#### 7.6.4 `resamp44`、`memmap_bigstack.ld`、`pico_sdk_import.cmake`、`boards/`

D 类，删除/不编译。`resamp44` 只在 AAC-ELD 44.1→48 用；V1 固定 48 kHz。

### 7.7 构建文件与 SDK 补丁

#### 7.7.1 `CMakeLists.txt`

- 顶层改 `include($ENV{IDF_PATH}/tools/cmake/project.cmake)` + `project(usbpods_s31)`。
- 删：Pico 板卡选择、`pico_sdk_init()`、`pico_*` 链接、`pico_btstack_cyw43`、UF2 生成、网页发布、SDK 补丁存在性检查。
- 保留：FDK `add_subdirectory` 思路；改成 IDF 组件或 `ExternalProject`。
- 新增：`EXTRA_COMPONENT_DIRS`、`BTSTACK_ROOT`、`patches/` 应用脚本（或文档化手动步骤）。

#### 7.7.2 `btstack_config.h`

V1 建议：

```c
#define ENABLE_CLASSIC
// #define ENABLE_BLE
#define ENABLE_L2CAP_ENHANCED_RETRANSMISSION_MODE
#define ENABLE_LOG_INFO
#define ENABLE_LOG_ERROR
#define MAX_NR_AVDTP_CONNECTIONS 1
#define MAX_NR_AVDTP_STREAM_ENDPOINTS 3   // SBC、AAC-LC、预留 1
#define MAX_NR_AVRCP_CONNECTIONS 1
#define MAX_NR_L2CAP_CHANNELS 6           // AVDTP sig+media、AVCTP、SDP 瞬态、余量
#define MAX_NR_L2CAP_SERVICES 3           // AVDTP、AVCTP、SDP
#define MAX_NR_HCI_CONNECTIONS 2
#define NVM_NUM_LINK_KEYS 8
#define NVM_NUM_DEVICE_DB_ENTRIES 8
#define HCI_HOST_ACL_PACKET_LEN 1024
#define HCI_HOST_ACL_PACKET_NUM 8
#define MAX_NR_CONTROLLER_ACL_BUFFERS 8
#define ENABLE_HCI_CONTROLLER_TO_HOST_FLOW_CONTROL
```

与现有 `btstack_config.h` 的差异：

- 删 `ENABLE_SCO_OVER_HCI`、`MAX_NR_HFP_CONNECTIONS`、RFCOMM/BNEP 相关；
- 删 `HAVE_BTSTACK_STDIN`（V1 控制台不经过 BTstack stdin）；
- `MAX_NR_AVDTP_CONNECTIONS` 2→1；`MAX_NR_AVDTP_STREAM_ENDPOINTS` 6→3；`MAX_NR_L2CAP_CHANNELS` 9→6；`MAX_NR_L2CAP_SERVICES` 4→3；
- `ENABLE_L2CAP_ENHANCED_RETRANSMISSION_MODE` 保留但待实测；A2DP 媒体使用 basic L2CAP mode，不依赖 ERTM，若 S31 控制器异常可先关；
- `NVM_NUM_LINK_KEYS` 16→8；控制器缓冲数按第 4.3.4 节先用 8/8，P2 读 S31 的 `Read Buffer Size` 后重标。

#### 7.7.3 `sdk-patches/btstack-usbpods.patch`

现有 5 个补丁，V1 只保留 4 个行为补丁：

| 补丁 | 作用 | V1 | S31 重测点 |
|---|---|---|---|
| `avdtp_initiator.c` / `avdtp_source.c` 的 SET_CONFIGURATION reject 日志 | 诊断耳机拒绝配置 | 保留 | 日志能否打出 reject code |
| `avdtp_source.c` RTP SSRC=0 | 兼容部分耳机/抓包工具 | 保留 | 耳机是否接受 SSRC=0；不接受则改随机值 |
| `hci.c` flush 事件不断链 | 弱链路“空洞但不断连”的核心 | 保留 | S31 的 `Flush Occurred` 语义 |
| `l2cap.c` 按 CID 标记 PB=0b10 | 媒体可冲刷、信令不可冲刷 | 保留 | bit 54、Enhanced Flush、按 CID 生效 |
| `hfp_ag.c` / `hfp.h` HFP-AG 补丁 | HFP 电量 | 删除 | 不适用 |

重打步骤：

```bash
cd $BTSTACK_ROOT
git checkout v1.8.3
git apply --check /path/to/s31-usbpods/patches/btstack/usbpods-1.8.3.patch
# 冲突时按上表逐 hunk 合并，不要整文件覆盖
```

补丁的机制回顾（只列与移植相关的结论）：

- `gap_enable_link_watchdog(200)` 用控制器的 automatic flush timeout 实现；单位 0.625 ms，200 ms = 320。
- PB=0b00 表示“上层 PDU 第一段、不可自动冲刷”；PB=0b10 表示“可自动冲刷”。V1 只给 AVDTP 媒体通道标 0b10。
- `HCI_Read_Local_Supported_Features` 的 byte 6 bit 6（bit 54）表示控制器是否支持 non-flushable PB；不支持时 fallback 见第 11 章 R03。
- `HCI_Enhanced_Flush`（0x0C5F）只丢可冲刷包；`HCI_Flush`（0x0C03）会丢信令，只作最后手段。

**失败项与 fallback 矩阵**（P2 初测、M6 标定共用）：

| 失败项 | 影响 | Fallback |
|---|---|---|
| `HCI_Write_Automatic_Flush_Timeout` 不支持/回读 0 | 无法用 200 ms 自动丢包 | timeout=0，所有包 PB=0b00；靠队列丢弃 + AVDTP 恢复；手动 Enhanced Flush 兜底 |
| bit 54（non-flushable PB）不支持 | PB=0b00 可能被控制器当作 0b10，信令也可能被冲刷 | 关闭自动冲刷；只用 Enhanced Flush（若支持）；否则接受链路级 flush + AVDTP 重建 |
| Enhanced Flush（0x0C5F）不支持 | 手动兜底只能 HCI_Flush，会丢信令 | 尽量不手动 flush；加大队列、降低码率、提前丢帧；弱链路接受短断连/重建 |
| 200 ms 太激进，正常突发被误 flush | 近距离也出现空洞 | 提高到 300–500 ms，或按队列深度阈值启用；NVS 可调 |
| VHCI 同步发送在 ACL 满时阻塞/丢包 | 卡顿/丢包 | 改 H4 UART 传输（S31 支持 HCI UART），或给 BTstack 加发送队列/流控 |

#### 7.7.4 `sdk-patches/tinyusb-usbpods.patch`

D 类，删除。它是 rp2040 DCD 的 buffer_control panic 补丁，S31 的 DWC2 端口不同。但要在 S31 上观察**同类问题**：ISO 端点重开、`tud_audio_rx_done_pre_read_cb` 重入、EP close 时 FIFO 未清空。若出现，按 DWC2 驱动修，不要照搬 rp2040 patch。

### 7.8 第三方库

#### 7.8.1 FDK-AAC（B 类，2–3 人日）

- 版本 2.0.3；源码在 `3rd-party/fdk-aac`。
- **删除 `FDK_ARM_ARCH` 定义**。它是死定义：FDK 2.0.3 源码没有引用；真正生效的是 `libFDK/include/FDK_archdef.h:225` 的 `__riscv` 分支。S31 构建不要定义 `__arm__`。
- 用 ESP-IDF 的 `riscv32-esp-elf` 工具链交叉编译；实测可通过，且无 libgcc 64 位乘除辅助调用（`mulh` 内联）。
- 全量静态库 `.text` 约 1.13 MB；AAC-LC 编码器子集约 412 KB。V1 先链全量 + `--gc-sections`，确认尺寸后再裁源列表。
- 内存实测（32 位）：`aacEncOpen` 119 KB、初始化 123 KB、首帧峰值 131 KB；默认动态 RAM 85,616 B（按 8 声道最坏情况），改 2 声道专用后 28,304 B，省约 57 KB。V1 必须做 2 声道专用配置。
- 不要开 FDK 的 ARM 汇编优化；RISC-V 走通用 C。P4 阶段实测 CPU 与栈，目标 AAC 192 kbps P99 编码时间 < 12 ms（1024 帧 = 21.3 ms）。

#### 7.8.2 ldacBT / lhdcv5

D 类，V1 不编译。保留源码与许可证文件；后续 LDAC 需要 Sony 许可与 RISC-V 重编，LHDC 需要 Savitech 许可与 Rust `riscv32` 目标重建。两者都不影响 V1 的构建。

### 7.9 删除清单与保留扩展点

**删除（不进入新工程）**

- `src/boards/`、`src/memmap_bigstack.ld`、`pico_sdk_import.cmake`；
- `src/tinyusb/uac1_device.c`、`uac1_descriptors.h`；
- `src/resamp44.c/.h`；
- `src/btstack/btstack_hfp_battery.c/.h`；
- `sdk-patches/tinyusb-usbpods.patch`；
- `3rd-party/ldacBT`、`3rd-party/lhdcv5` 的构建参与（源码可留）。

**保留为扩展点（不编译或空实现）**

- `codec_aaceld.c`、`codec_ldac.c`、`codec_lhdc.c`、`aosp/`；
- `btstack_aap.h`、`btstack_sink_relay.h` 的空实现；
- `codec_registry.c` 的插入位；
- `settings.h` 的 `reserved` 字节（NVS schema 版本迁移用）；
- 控制台 `codec` 命令的枚举值（V1 只有 sbc/aac）。

### 7.10 改动量汇总与迁移顺序

| 模块 | 人日 | 依赖 |
|---|---:|---|
| 构建骨架 + sdkconfig + 分区 | 3–5 | IDF 环境 |
| BTstack 配置/补丁/VHCI | 3–5 | 构建骨架 |
| `btstack_avdtp_source.c` + HCI | 11–16 | BTstack 配置 |
| codec（SBC/AAC/registry） | 3–4 | FDK 构建 |
| USB（uac/descriptors/serial/tusb_config） | 10–16 | 构建骨架 |
| console + settings + LED | 5–8 | NVS/USB |
| FDK RISC-V 构建 | 2–3 | 工具链 |
| 跨模块联调/回归 | 9–14 | 以上全部 |
| **合计** | **46–71** | |

推荐迁移顺序（每步都可编译、可回退）：

1. **空工程 + 组件骨架**：IDF hello world、PSRAM/Flash、LED、NVS。
2. **BTstack 编译通过**：out-of-tree、CMake 补丁、`btstack_init()`、HCI Reset。
3. **USB 复合描述符**：先枚举，不接音频；再 UAC2 播放；再 CDC/HID。
4. **transport + SBC**：slot 队列 → 编码 → AVDTP → 耳机。
5. **AAC-LC**：FDK 构建、SEP、LATM、回退。
6. **console/settings/AVRCP**：产品化。
7. **flush/PB 标定**：最后做，因为它依赖真实控制器和耳机。

原则：**先让新平台“空跑”原逻辑，再逐项替换平台接口**。不要一开始把 `btstack_avdtp_source.c` 大卸八块；先用桩函数让它编译，再按上表逐项替换，每替换一项跑一次回归。

---

## 8. 新工程目录与构建

> 本章只回答“工程怎么搭、怎么编、产物放哪、尺寸/内存怎么核对”。目录采用第 2.7 节的 `s31-usbpods/` 骨架；USB 描述符见第 3 章，BTstack 端口见第 4 章，音频管线见第 5 章，内存布局见第 6.2 节。  
> 构建基线：ESP-IDF v6.1.x（优先 v6.1.1）、BTstack v1.8.3、FDK-AAC 2.0.3、TinyUSB 以 IDF v6.1.1 锁定的 `espressif/tinyusb` 版本为准。  
> 目标：`idf.py --preview set-target esp32s31 && idf.py build` 一次通过；构建可复现、尺寸可预算、故障可定位。

### 8.1 仓库与目录

```text
s31-usbpods/
├── CMakeLists.txt                     # 顶层，只做 IDF project 引导
├── sdkconfig.defaults                 # 公共默认值
├── sdkconfig.defaults.esp32s31        # S31 专项
├── partitions.csv                     # 16 MB Flash：factory + nvs + coredump + storage
├── components/
│   ├── btstack/                       # out-of-tree CMake 入口/占位；源码在 BTSTACK_ROOT
│   ├── btstack_config/                # 只放 btstack_config.h（覆盖 BTstack port 默认）
│   │   ├── CMakeLists.txt
│   │   └── include/btstack_config.h
│   └── fdk-aac/                       # 包装 third_party/fdk-aac 的 IDF 组件
│       ├── CMakeLists.txt
│       └── fdk_aac_component.c        # 空翻译单元，仅用于生成组件库
├── main/
│   ├── CMakeLists.txt
│   ├── app_main.c                     # 启动顺序、任务创建
│   ├── version.h                      # 版本号机制（从 src/version.h 迁入）
│   ├── board/
│   │   ├── board.c/.h                 # GPIO、LED、VBUS 检测
│   │   └── usb_phy.c                  # S31 USB PHY 初始化
│   ├── usb/
│   │   ├── uac2.c                     # 从 src/tinyusb/uac.c 移植
│   │   ├── usb_descriptors.c/.h       # 复合描述符（第 3 章）
│   │   ├── usb_serial.c               # CDC 环形缓冲
│   │   └── tusb_config.h
│   ├── bt/
│   │   ├── btstack_hci.c              # 从 src/btstack/btstack_hci.c 移植
│   │   ├── btstack_avdtp_source.c     # 从 src/btstack/btstack_avdtp_source.c 裁剪
│   │   ├── a2dp_engine.h
│   │   ├── codec/
│   │   │   ├── codec.h
│   │   │   ├── codec_registry.c
│   │   │   ├── codec_sbc.c
│   │   │   └── codec_aac.c
│   │   └── stubs/                     # AAP/relay/license/HFP 空实现
│   ├── console/
│   │   └── console.c                  # 第 2.5.1 节的行命令解析
│   ├── settings/
│   │   ├── settings.c/.h              # NVS 后端（第 2.5.2 节 schema）
│   │   └── settings_shim.c            # 从 pico_w_led.c 迁出的历史读写接口
│   └── diag/
│       └── stats.c                    # 计数器、栈水位、heap 水位
├── patches/
│   └── btstack/
│       └── usbpods-1.8.3.patch
├── third_party/
│   └── fdk-aac/                       # 2.0.3 源码
├── tools/
│   ├── console_test.py                # CDC 行命令回归
│   ├── usbdesc_dump.sh                # lsusb -v 摘要
│   └── size_report.sh                 # idf.py size-components 归档
└── docs/
```

说明：

- **BTstack 不放进 `components/`**：`components/btstack` 只是 out-of-tree 的 CMake 入口/占位，源码仍在 `BTSTACK_ROOT`；升级只切 tag + 重打 patch。
- **第一版不把 `main/` 拆成多个 IDF 组件**：`main/usb`、`main/bt`、`main/console` 等是源文件目录，统一在 `main/CMakeLists.txt` 注册。好处是初始化顺序、全局配置、链接顺序直观；坏处是编译粒度粗，V1 可接受。
- 只有 `btstack_config` 和 `fdk-aac` 是独立组件，因为它们有独立的 include/编译选项，且不属于应用逻辑。

### 8.2 模块边界与依赖

```text
main/app_main.c
 ├─ board/        板级、LED、USB PHY
 ├─ usb/          TinyUSB 回调、UAC2、CDC、HID
 ├─ bt/           BTstack 适配、AVDTP 引擎、codec
 ├─ console/      CDC 行命令解析
 ├─ settings/     NVS 设置
 └─ diag/         计数器/水位
```

强制规则：

1. **只有 `main/bt/` 可以 include BTstack 头文件并调用 BTstack API**。`usb/`、`console/`、`settings/` 不允许直接调用 `hci_*`、`l2cap_*`、`a2dp_*`、`avrcp_*`。
2. **只有 `main/usb/` 可以 include TinyUSB 头文件**。其他模块通过 `usb_*` 公共接口或队列交互。
3. **`console/` 不直接操作 NVS**，通过 `settings_*` API。
4. **`board/` 不反向依赖 `bt/`**；LED 状态由 `bt/` 发事件，board 只做显示。
5. 公共头文件不暴露 `QueueHandle_t`、TinyUSB 句柄等平台类型；跨模块用不透明句柄或简单结构体。

### 8.3 CMake

**顶层 `CMakeLists.txt`：**

```cmake
cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/components")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(s31_usbpods)
```

**`main/CMakeLists.txt`：**

```cmake
idf_component_register(
    SRCS
        "app_main.c"
        "board/board.c"
        "board/usb_phy.c"
        "usb/uac2.c"
        "usb/usb_descriptors.c"
        "usb/usb_serial.c"
        "bt/btstack_hci.c"
        "bt/btstack_avdtp_source.c"
        "bt/codec/codec_registry.c"
        "bt/codec/codec_sbc.c"
        "bt/codec/codec_aac.c"
        "bt/stubs/btstack_aap_stub.c"
        "bt/stubs/btstack_sink_relay_stub.c"
        "bt/stubs/usbpods_stubs.c"
        "console/console.c"
        "settings/settings.c"
        "settings/settings_shim.c"
        "diag/stats.c"
    INCLUDE_DIRS
        "."
        "board"
        "usb"
        "bt"
        "bt/codec"
        "console"
        "settings"
        "diag"
    REQUIRES
        btstack
        btstack_config
    PRIV_REQUIRES
        fdk-aac
        nvs_flash
        esp_timer
        driver
)
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    HAVE_AAC_FDK
    USBPODS_S31_V1
)
```

> `main/` 的源列表要和实际目录一致；不要用 `GLOB`，新增文件时手工加入，避免“本地能编、CI 漏文件”。`REQUIRES btstack` 的组件名以 `BTstack_project.cmake` 实际注册的目标名为准；若它只提供 include 路径而没有组件目标，把 BTstack 头文件路径直接加到 `INCLUDE_DIRS`。

**BTstack out-of-tree 接入**（放在顶层 `CMakeLists.txt`，以 v1.8.3 的 `port/esp32/project-skeleton/CMakeLists.txt` 为准）：

```cmake
set(BTSTACK_ROOT $ENV{BTSTACK_ROOT} CACHE PATH "BTstack v1.8.3 root")
if(NOT EXISTS "${BTSTACK_ROOT}/src/btstack.h")
    message(FATAL_ERROR "BTSTACK_ROOT is not set to a BTstack checkout")
endif()
include(${BTSTACK_ROOT}/port/esp32/components/btstack/BTstack_project.cmake)
```

> 不同 BTstack 版本的 `BTstack_project.cmake` 路径可能不同；以 v1.8.3 的 `port/esp32/project-skeleton/CMakeLists.txt` 实际内容为准。若它与 IDF v6.1 的组件系统冲突，退化为“把 `port/esp32/components/btstack` 复制为 `components/btstack/`，源码仍指向 `BTSTACK_ROOT/src`”，不要复制上游全部源码。

**FDK-AAC 包装组件 `components/fdk-aac/CMakeLists.txt`：**

```cmake
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(FDK_AAC_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(FDK_AAC_INSTALL_PKGCONFIG_MODULE OFF CACHE BOOL "" FORCE)

add_subdirectory(
    "${CMAKE_CURRENT_LIST_DIR}/../../third_party/fdk-aac"
    "${CMAKE_CURRENT_BINARY_DIR}/fdk-aac")

idf_component_register(SRCS "fdk_aac_component.c" INCLUDE_DIRS "")
target_link_libraries(${COMPONENT_LIB} PUBLIC fdk-aac)
target_include_directories(${COMPONENT_LIB} PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}/../../third_party/fdk-aac/libAACenc/include"
    "${CMAKE_CURRENT_LIST_DIR}/../../third_party/fdk-aac/libSYS/include")
```

注意：

- `fdk_aac_component.c` 是空翻译单元（只放一行注释），仅用于满足 IDF 组件注册；真正的 FDK 源码由 `add_subdirectory` 编译。
- 不要在 `target_compile_definitions` 里加 `FDK_ARM_ARCH`（见 8.6）。
- FDK 是 C++ 源码；若链接报 `__cxa_*`/`operator new` 未定义，确认 `CONFIG_COMPILER_CXX_EXCEPTIONS=n`、`CONFIG_COMPILER_CXX_RTTI=n`，并把 `-fno-exceptions -fno-rtti` 传给 FDK。
- `add_subdirectory` 使用 IDF 的 toolchain 文件交叉编译；不要在 FDK 里写死 `CMAKE_C_COMPILER`。

### 8.4 `sdkconfig.defaults`

第 4.3.3 节已给出蓝牙相关项；这里补全构建、分区、PSRAM、看门狗。IDF v6.1 的 S31 Kconfig 仍在变动，名字以 `idf.py menuconfig` 实际显示为准；标 **[待核对]** 的项在 P0 确认。

```text
# ---- 目标与主频 ----
CONFIG_IDF_TARGET="esp32s31"
CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ=320
CONFIG_FREERTOS_HZ=1000

# ---- Flash / PSRAM ----
CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y
CONFIG_SPIRAM=y
CONFIG_SPIRAM_MODE_OCT=y
CONFIG_SPIRAM_SPEED_80M=y                 # [待核对] S31 PSRAM 允许的档位
CONFIG_SPIRAM_USE_MALLOC=y
CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=32768
CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=65536

# ---- 蓝牙：只要控制器，不要 Bluedroid/NimBLE 主机 ----
CONFIG_BT_ENABLED=y
CONFIG_BT_CONTROLLER_ONLY=y
CONFIG_BT_CONTROLLER_ENABLED=y
CONFIG_BT_BLUEDROID_ENABLED=n
CONFIG_BT_NIMBLE_ENABLED=n
CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY=y
CONFIG_BTDM_CTRL_MODE_BTDM=n
CONFIG_BT_CTRL_PINNED_TO_CORE_CHOICE_0=y

# ---- BTstack ----
CONFIG_BTSTACK_INTERNAL_BT=y
CONFIG_BTSTACK_AUDIO=n
CONFIG_BTSTACK_HCI_DUMP_STDOUT=n          # 调试构建再开

# ---- 分区 ----
CONFIG_PARTITION_TABLE_CUSTOM=y
CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.csv"

# ---- 编译与运行时 ----
CONFIG_COMPILER_OPTIMIZATION_PERF=y       # -O2
CONFIG_COMPILER_CXX_EXCEPTIONS=n
CONFIG_COMPILER_CXX_RTTI=n
CONFIG_LOG_DEFAULT_LEVEL_INFO=y
CONFIG_ESP_MAIN_TASK_STACK_SIZE=16384
CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH=4096
CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE=4096

# ---- 看门狗与崩溃取证 ----
CONFIG_ESP_TASK_WDT_EN=y
CONFIG_ESP_TASK_WDT_TIMEOUT_S=5
CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH=y
CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF=y

# ---- 关掉第一版不用的无线 ----
# CONFIG_ESP_WIFI_ENABLED is not set     # [待核对] IDF 6.1 的实际符号
# CONFIG_IEEE802154_ENABLED is not set
```

补充：

- **`CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY` 是用户入口**；`CONFIG_BT_CTRL_BREDR_ENABLE`/`CONFIG_BT_CTRL_BLE_ENABLE` 是由它推导的、无 prompt 的符号。手写派生符号会被 menuconfig 覆盖，甚至导致控制器模式与 BTstack 判断不一致。P2 第一项检查就是在 menuconfig 里确认 “BR/EDR Controller Options” 可见、`BT_CTRL_BREDR_ENABLE=y`。
- **`CONFIG_BT_CONTROLLER_ONLY=y` 不等于“不链接主机库”**：IDF 仍会链接 `libbredr_app.a`、`libbtdm_common.a` 等控制器库；不要用 `CONFIG_BT_BLUEDROID_ENABLED` 推断链接结果。
- **`CONFIG_ESP_MAIN_TASK_STACK_SIZE=16384`**：如果 BTstack run loop 就跑在 `app_main` 任务里，按 5.7.3 的 16 KB 给；如果另建 `btstack_task`，`app_main` 可以降到 8 KB。
- **TinyUSB 没有 `esp_tinyusb` 的 Kconfig**：本方案直接用 `espressif/tinyusb`，端点/FIFO 由 `tusb_config.h` 控制；不要同时引入 `esp_tinyusb`，否则两份 TinyUSB 会冲突（见 8.8.1）。

### 8.5 分区表与 NVS

#### 8.5.1 `partitions.csv`

与第 6.2.1 节一致（16 MB Flash，单 factory，64 KB NVS，64 KB coredump）：

```csv
# Name,   Type, SubType, Offset,   Size,     Flags
nvs,      data, nvs,     0x9000,   0x10000,
phy_init, data, phy,     0x19000,  0x1000,
factory,  app,  factory, 0x20000,  0x400000,
coredump, data, coredump,0x420000, 0x10000,
storage,  data, spiffs,  0x430000, 0xB00000,
```

| 分区 | 大小 | 用途 |
|---|---:|---|
| `nvs` | 64 KB | 应用设置（`usbpods` namespace）+ BTstack TLV 链路密钥（`btstack`） |
| `factory` | 4 MB | 固件；预算 2.1–3.2 MB，留调试/后续 OTA 余量 |
| `coredump` | 64 KB | panic coredump |
| `storage` | 11 MB | 预留日志/未来 OTA/认证测试；V1 可空 |

- 不建 `otadata`：V1 不做 OTA；后续加 OTA 时改成 `factory + ota_0 + ota_1`，重新核算 app 分区。
- app 起始 0x20000 是 128 KB 对齐；`gen_esp32part.py` 会校验偏移/重叠。
- NVS 64 KB 对 8 条链路密钥 + `cfg`/`devs` blob 足够；NVS 自带磨损均衡。

#### 8.5.2 NVS schema

严格按第 2.5.2 节，**不要**把每个字段拆成独立 key：

| namespace | key | 类型 | 内容 |
|---|---|---|---|
| `usbpods` | `cfg` | blob | `{magic, version, flags, volume, last_dev[6], flush_ms, reserved}` |
| `usbpods` | `devs` | blob | 8 × `{mac[6], name[24], flags}`，MRU 顺序 |
| `btstack` | BTstack TLV | blob | 链路密钥、设备 DB；由 `btstack_tlv_esp32` 管理 |

`cfg.flags` 至少包含：`AAC_EN`、`RECONNECT_EN`、`SWVOL_EN`、`CONSOLE_ECHO`、`LED_EN`（定义见 2.5.2）。

写入策略：

1. 设置变更只改 RAM 缓存并 `settings_mark_dirty()`；
2. 设置任务 200 ms 防抖后写 NVS；
3. 音量变化先不写，静置 1 s 或断开连接时写，避免频繁擦写；
4. `reboot`/`factory` 前调用 `settings_flush()`；
5. NVS 写失败（`ESP_ERR_NVS_NOT_ENOUGH_SPACE`）只打日志并继续运行，不能阻塞音频；
6. `factory` 清空 `usbpods` namespace，并删除 BTstack TLV 中的链路密钥；不做 RP2350 设置迁移。

容量核算：`cfg` 约 32 B、`devs` 约 8×32 B；BTstack 8 条链路密钥约 1–2 KB。NVS 64 KB 足够，不需要为设置单独分区。

### 8.6 FDK-AAC 的 RISC-V 构建

#### 8.6.1 版本与关键事实

- 版本：2.0.3，源码 `third_party/fdk-aac`。
- **`FDK_ARM_ARCH` 是死定义**：FDK 2.0.3 源码没有任何引用；现有 `CMakeLists.txt:103` 的 `target_compile_definitions(fdk-aac PUBLIC FDK_ARM_ARCH)` 可以删掉。真正生效的是 `libFDK/include/FDK_archdef.h:225` 的 `__riscv` 分支。
- S31 构建不要定义 `__arm__`；否则 FDK 会走 ARM 分支，链接失败或行为异常。
- 已用 ESP-IDF 15.2 RISC-V 工具链交叉编译通过：无 libgcc 64 位乘除辅助调用，`mulh` 内联。
- 全量静态库 `.text` 约 1.13 MB；AAC-LC 编码器子集约 412 KB（实测归档尺寸，链接时还会被 `--gc-sections` 再裁）。

#### 8.6.2 编译参数

不要手写 `-march`/`-mabi`；使用 IDF 的 S31 默认值（实测为 `-march=rv32imafcb_zicsr_zifencei_zaamo_zalrsc -mabi=ilp32f`）。FDK 自身只加：

```cmake
target_compile_options(fdk-aac PRIVATE
    -O2
    -ffunction-sections
    -fdata-sections
    -fno-exceptions
    -fno-rtti)
```

- `-O2` 优先于 `-Os`：AAC 编码是实时路径，代码尺寸让位于速度；如果 app 分区吃紧，再对非热路径单独 `-Os`。
- 不开 LTO：FDK 是 C++、BTstack 是 C，LTO 在 IDF v6.1 上容易出符号/段错误；等 M6 稳定后再评估。
- 不开 FDK 的 ARM 汇编优化；RISC-V 走通用 C。

#### 8.6.3 编码器内存配置

实测（32 位、AAC-LC、48 kHz、立体声）：

| 项目 | 默认 | 2 声道专用 | 说明 |
|---|---:|---:|---|
| `aacEncOpen` 后 | 119 KB | 119 KB | 句柄/基础结构 |
| 初始化后 | 123 KB | 123 KB | 含编码器核心 |
| 首帧峰值 | 131 KB | 131 KB | 瞬时峰值 |
| 动态 RAM 预算 | 85,616 B | 28,304 B | 默认按 8 声道最坏情况分配；2 声道专用省约 57 KB |

做法：

```c
HANDLE_AACENCODER h;
aacEncOpen(&h, 0, 2);                    // maxChannels = 2，不是 8
aacEncoder_SetParam(h, AACENC_AOT, AOT_AAC_LC);
aacEncoder_SetParam(h, AACENC_SAMPLERATE, 48000);
aacEncoder_SetParam(h, AACENC_CHANNELMODE, MODE_2);
aacEncoder_SetParam(h, AACENC_BITRATE, 192000);
aacEncoder_SetParam(h, AACENC_TRANSMUX, TT_MP4_LATM_MCP1);
```

> 注意：`aacEncOpen(..., 0, 2)` 只是运行时把最大声道数限制为 2；85,616 B → 28,304 B 的下降来自“2 声道专用构建”（按 2 声道裁剪 FDK 的通道数组/内存池）。仅改第三个参数不保证自动降到 28 KB，P4 要用 `heap_caps_get_free_size()` 与 FDK 内部统计复测。第 5.7 节给的 “2 声道优化后可能 ~74 KB” 是目标值，不是默认值。

- 现有 `codec_aac.c` 已经在用 LATM；如果 FDK 直接输出 LATM，确认与 `codec_aac.c` 的 LATM 头不重复（现有代码是自己拼 LATM 还是 FDK 输出，按实际实现二选一）。
- 第一版码率默认 192 kbps；上限由 A2DP MTU 与 LATM 头决定（48 kHz/656 B 约 234 kbps）。控制台只显示协商结果，不做码率档位切换。
- 编码器堆放内部 SRAM；不要放 PSRAM（FDK 热路径的随机访问会拖慢实时性）。

#### 8.6.4 尺寸裁剪

V1 先链全量 + `--gc-sections`，用 `idf.py size-components` 看实际贡献。如果 app 超过 4 MB 或想缩短启动时间，再做源列表裁剪：

- 只保留 `libAACenc`、`libFDK`、`libSYS`、`libMpegTPEnc`、`libSBRenc`（AAC-LC 不需要 SBR 时也可裁）；
- 去掉 `libAACdec`、`libSBRdec`、`libPCMutils`、`libDRCdec` 等解码/后处理目录；
- 每次裁剪跑一遍 AAC 编码回归（输出帧数、LATM 头、码率）。

### 8.7 BTstack 集成

#### 8.7.1 版本与目录

- 固定 `v1.8.3` tag（2026-10-23）。该版本才有 S31 配置；v1.8.2 没有。
- `BTSTACK_ROOT` 指向独立 checkout；`patches/btstack/usbpods-1.8.3.patch` 是本工程唯一补丁。
- 不在 `components/` 里复制 BTstack 源码；只复制/覆盖 `btstack_config.h`。
- 把 8.3 的 `BTstack_project.cmake` 接进顶层；`main/CMakeLists.txt` 通过 `btstack_config` 组件拿到头文件。

#### 8.7.2 CMake 补丁

BTstack v1.8.3 的 `port/esp32/components/btstack/CMakeLists.txt` 只在 `CONFIG_BTDM_CTRL_MODE_BTDM` 时加入 `src/classic`。S31 若配成 BR/EDR only，Classic 源码不会编译，链接会缺 `avdtp_*`、`a2dp_*`、`avrcp_*` 符号。

补丁（一行）：

```cmake
# 原：
# if(CONFIG_BTDM_CTRL_MODE_BTDM)
#     list(APPEND src_dirs ${BTSTACK_ROOT}/src/classic)
# endif()
#
# 改为：
if(CONFIG_BTDM_CTRL_MODE_BTDM OR CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY)
    list(APPEND src_dirs ${BTSTACK_ROOT}/src/classic)
endif()
```

#### 8.7.3 控制器初始化与 VHCI

详细顺序和 VHCI 注意点见第 4.3.5 节；构建侧只确认三件事：

1. `esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT)` 被编译进 S31 分支；
2. `esp_vhci_host_register_callback()` 在 `btstack_init()` 之前注册；
3. `BTSTACK_ROOT/port/esp32/components/btstack/hci_transport_esp32_vhci.c` 的 synchronous 分支不会在 ACL 满时阻塞 run loop（第 4.3.2 节第 3 项）。

#### 8.7.4 `btstack_config.h`

复制 BTstack port 的默认配置到 `components/btstack_config/include/btstack_config.h`，按第 4.3.4 节裁剪。第一版关键值：

```c
#define ENABLE_CLASSIC
/* #define ENABLE_BLE */
#define ENABLE_L2CAP_ENHANCED_RETRANSMISSION_MODE   /* 待实测；A2DP 不依赖，可关 */
#define ENABLE_HCI_CONTROLLER_TO_HOST_FLOW_CONTROL

#define HCI_HOST_ACL_PACKET_LEN 1024
#define HCI_HOST_ACL_PACKET_NUM 8
#define HCI_ACL_PAYLOAD_SIZE (1024 + 4)
#define HCI_ACL_CHUNK_SIZE_ALIGNMENT 4
#define MAX_NR_CONTROLLER_ACL_BUFFERS 8

#define MAX_NR_HCI_CONNECTIONS 2
#define MAX_NR_AVDTP_CONNECTIONS 1
#define MAX_NR_AVDTP_STREAM_ENDPOINTS 3
#define MAX_NR_AVRCP_CONNECTIONS 1
#define MAX_NR_L2CAP_CHANNELS 6
#define MAX_NR_L2CAP_SERVICES 3
#define MAX_NR_SERVICE_RECORD_ITEMS 4

#define NVM_NUM_LINK_KEYS 8
#define MAX_NR_BTSTACK_LINK_KEY_DB_MEMORY_ENTRIES 8
#define NVM_NUM_DEVICE_DB_ENTRIES 8

#define HAVE_EMBEDDED_TIME_MS
```

与第 4.3.4 节保持一致；不要沿用现有工程的 9 个 L2CAP 通道、16 个链路密钥、6 个 ACL 缓冲——那是双链路/relay 的配置。`MAX_NR_CONTROLLER_ACL_BUFFERS 8` 是初始值，P2 读 `HCI_Read_Buffer_Size` 后按控制器实际能力调整。

#### 8.7.5 S31 端口缺口检查表

BTstack v1.8.3 源码已包含 `CONFIG_IDF_TARGET_ESP32S31`，但公开资料没有 S31 实测。P2 按第 4.3.2 节的 4 项逐条核对，每项记录“已含/需补丁”：

| # | 检查点 | 预期 | 若不满足 |
|---|---|---|---|
| 1 | `port/esp32/components/btstack/CMakeLists.txt` 的 Classic 源 gate | `BTDM` 或 `BR_EDR_ONLY` 都加入 `src/classic` | 打 8.7.2 的一行补丁 |
| 2 | `btstack_config.h` 的 `ENABLE_CLASSIC` | S31 分支已定义 | 项目配置显式定义；不要改上游仓库 |
| 3 | `hci_transport_esp32_vhci.c` 的控制器模式/VHCI | S31 能选 `ESP_BT_MODE_CLASSIC_BT`，同步发送不阻塞 | 加 S31 分支；发送队列/`can_send` |
| 4 | `btstack_tlv_esp32.c` + NVS 分区 | NVS 名/namespace 与项目一致，链路密钥可读写 | 统一 `nvs` 分区；启动先 `nvs_flash_init()` |

### 8.8 USB / TinyUSB 构建

#### 8.8.1 选择哪个 TinyUSB

| 方案 | 版本/来源 | 音频类 | 复合设备 | 结论 |
|---|---|---|---|---|
| `espressif/esp_tinyusb` | IDF 组件管理器（v3.0.1 量级） | **无 UAC Kconfig** | CDC/HID/MSC 有 | 不用 |
| `espressif/tinyusb` | 原生 TinyUSB ESP32-S31 端口 | 有 `audio_device.c` | 自己拼描述符 | **V1 主路线** |
| `espressif/usb_device_uac` | v1.3.2 | 有 UAC2 + feedback | `AS_PART` 仍需自己拼 | 只作金丝雀/兜底，不作为依赖 |

**不要同时引入 `usb_device_uac` 与 `esp_tinyusb`**：`usb_device_uac` v1.3.2 依赖 TinyUSB 0.19，而 `esp_tinyusb` 3.0.1 自带一份 TinyUSB，两份 `tusb.h`/`usbd.h` 会冲突。要用 `usb_device_uac` 做金丝雀时，单独建一个 canary 工程，不和产品工程混编。

#### 8.8.2 `tusb_config.h` 关键项

以下是示意值，最终以所选 TinyUSB 版本的 `audio_device.h` 宏名为准：

```c
#define CFG_TUSB_MCU                OPT_MCU_ESP32S31
#define CFG_TUSB_OS                 OPT_OS_FREERTOS
#define CFG_TUSB_RHPORT0_MODE       (OPT_MODE_DEVICE | OPT_MODE_HIGH_SPEED)
#define CFG_TUD_MAX_SPEED           OPT_MODE_HIGH_SPEED

#define CFG_TUD_AUDIO               1
// CFG_TUD_AUDIO_FUNC_1_DESC_LEN 由 usb_descriptors.h 的 TUD_AUDIO_DESC_* 宏计算；
// 不要手写 0。完全自定义描述符时，按所选 TinyUSB 版本的 audio_device.h 要求给出长度。
#define CFG_TUD_AUDIO_FUNC_1_N_AS_INT            1
#define CFG_TUD_AUDIO_FUNC_1_CTRL_BUF_SZ         64
#define CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_MAX       196  // bInterval=4（1 ms 一包）；bInterval=1 时改 28
#define CFG_TUD_AUDIO_FUNC_1_N_BYTES_PER_SAMPLE_RX 2
#define CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX       2
#define CFG_TUD_AUDIO_FUNC_1_SAMPLE_RATE         48000
#define CFG_TUD_AUDIO_ENABLE_EP_OUT              1
#define CFG_TUD_AUDIO_ENABLE_EP_IN               0
#define CFG_TUD_AUDIO_ENABLE_FEEDBACK_EP         0   // V1 adaptive，无反馈端点

#define CFG_TUD_CDC                 1
#define CFG_TUD_CDC_RX_BUFSIZE      512
#define CFG_TUD_CDC_TX_BUFSIZE      512
#define CFG_TUD_CDC_EP_BUFSIZE      512

#define CFG_TUD_HID                 1
#define CFG_TUD_HID_EP_BUFSIZE      8
```

包长/端点号**以第 3.3 节为准**：UAC2 OUT 0x01（196 B，`bInterval=4`）、feedback 0x82（4 B，V1 不声明）、UAC2 INT 0x83、CDC CMD 0x84、CDC DATA IN 0x85 / OUT 0x04、HID 0x86。`tusb_config.h`、`usb_descriptors.c/.h`、TinyUSB 的 `TUD_AUDIO_EP_SIZE` 三处必须一致。

#### 8.8.3 描述符与 CDC 控制台

- 复合配置、IAD、Device Qualifier + Other Speed Configuration：见第 3.2–3.4 节，本章不重复。
- CDC 行命令/事件：见第 2.5.1 节；`main/console/console.c` 只实现解析和命令队列，不直接调用 BTstack。
- HID 消费类报告：report ID 1，8 B；按第 3.4 节的 HID 描述符实现。
- 描述符生成后跑 `tools/usbdesc_dump.sh`，核对接口号、端点号、包长、IAD、`bcdUSB=0x0200`、qualifier 存在。

#### 8.8.4 TinyUSB 任务与 PHY

- `usb_phy_init()`（`main/board/usb_phy.c`）参考 `usb_device_uac` 的 `usb_new_phy()`：`USB_PHY_CTRL_OTG`、`USB_OTG_MODE_DEVICE`、`USB_PHY_TARGET_INT`、`USB_PHY_SPEED_HIGH`；RHPORT0。
- `tusb_init()` 之后创建 `usb_task`：循环 `tud_task()`；用 1 ms 超时/通知，不用 500 µs 定时器。
- UAC2 RX 回调只把 PCM 推进 `main/bt` 的 SPSC ring 或 slot 队列；不编码、不打印、不调 BTstack。
- CDC TX 走 `tud_cdc_write()` + `tud_cdc_write_flush()`；主机未打开串口时丢弃事件，不阻塞。
- 缓冲放内部 SRAM、DMA 对齐；具体分配顺序见第 6.2.2 节。

### 8.9 内存、PSRAM 与栈

第 5.7 节和 6.2 节已给出总预算；本章只给构建时需要核对的数字，避免重复。

| 项目 | 预算 | 放置 | 构建检查 |
|---|---:|---|---|
| BTstack + HCI + VHCI ring | 40–60 KB | 内部 SRAM | `heap_caps_get_free_size(MALLOC_CAP_INTERNAL)` |
| FDK AAC 编码器 | 100–131 KB 峰值 | 内部 SRAM / `heap_caps` | configure 后打印 heap 差 |
| PCM arena | 32 KB | 静态 `uint8_t pcm_arena[32768]` | `sizeof`/map 文件 |
| USB FIFO/描述符 | 16–24 KB | 内部 SRAM + DMA | `MALLOC_CAP_DMA` 分配成功 |
| 任务栈 | 30–36 KB | 内部 SRAM | 高水位 >30% |
| 系统/日志/NVS/驱动 | 40–60 KB | 内部 SRAM | 最大空闲块 >80 KB |

任务栈（与 5.7.3 一致）：

| 任务 | 栈 | 核心 | 说明 |
|---|---:|---|---|
| `btstack_task` / run loop | 16 KB | 1 | BTstack API、5 ms 泵、FDK 编码在任务内 |
| `usb_task` | 8 KB | 0 | `tud_task()`；不调用 BTstack |
| `console_task` | 4 KB | 0 | 行解析、事件输出 |
| `settings_task` | 4 KB | 0 | 200 ms 防抖、NVS 提交 |
| `monitor_task` | 4 KB | 0 | 看门狗、统计、coredump 前记录 |

- PCM arena 用第 5.2.2 节的 32 KB 方案（SBC 64×512 B 或 AAC 8×4096 B），不要保留 RP2350 的 64 KB 固定池。
- FDK 的堆默认用 `heap_caps_malloc(..., MALLOC_CAP_INTERNAL)`；只有在第 5.7.2 节的 PSRAM 实测通过后才考虑放 PSRAM，否则会拖慢编码。
- 日志/CDC 历史可放 PSRAM；USB/BT DMA、slot 元数据、任务栈不放 PSRAM。
- 分配顺序：USB DMA → BTstack VHCI ring → FDK（SET_CONFIGURATION 时）→ 任务/日志。

### 8.10 编译选项与尺寸预算

- `CONFIG_COMPILER_OPTIMIZATION_PERF=y`（-O2）。
- 保持 `-ffunction-sections -fdata-sections` 与 `--gc-sections`（IDF 默认）。
- V1 不开 LTO；不开 `CONFIG_COMPILER_STACK_CHECK_MODE_ALL`（用高水位统计代替）。
- FDK 单独 `-O2`、`-fno-exceptions -fno-rtti`。

尺寸预算（factory 4 MB）：

| 组成 | 估算 | 说明 |
|---|---:|---|
| ESP-IDF + FreeRTOS + NVS + drivers | 1.0–1.3 MB | 含 USB PHY/DWC2、BT 控制器库 |
| BTstack Classic + AVDTP/AVRCP/SBC | 0.35–0.5 MB | 裁掉 BLE/HFP/RFCOMM 后 |
| FDK-AAC 全量 | 1.13 MB | `--gc-sections` 后实际链接可能 0.5–0.8 MB |
| 应用代码 | 0.2–0.3 MB | transport/USB/console/settings |
| **合计** | **2.1–3.2 MB** | 4 MB app 分区足够；超过 3.5 MB 先裁 FDK |

每次里程碑结束跑：

```bash
idf.py size
idf.py size-components
idf.py size-files
```

把输出存档到 `docs/size/`，对比上一里程碑；单次增长 >100 KB 要说明原因。

### 8.11 版本锁定与可重复构建

| 组件 | 锁定方式 | 记录位置 |
|---|---|---|
| ESP-IDF | v6.1.x tag + `git describe --tags` | `docs/build-env.md` |
| RISC-V 工具链 | `esp-15.2.0_20251204`（或 IDF 自带版本） | 同上 |
| BTstack | `v1.8.3` tag + patch SHA256 | `patches/btstack/README.md` |
| FDK-AAC | 2.0.3 + 源码目录 SHA256 | `third_party/fdk-aac/VERSION` |
| TinyUSB | `idf_component.yml` 精确版本 + `dependencies.lock` | 提交 `dependencies.lock` |
| Python/CMake/Ninja | IDF requirements + 版本记录 | `docs/build-env.md` |

规则：

- 不在 `sdkconfig.defaults` 里写环境相关路径。
- `dependencies.lock` 必须进版本库；升级组件要单独提交并跑回归。
- 每个 RC 固件记录：IDF commit、BTstack commit、FDK commit、patch hash、编译器版本、`sdkconfig` diff。
- 不用增量产物做发布；发布前 `idf.py fullclean && idf.py build`。

### 8.12 构建检查清单与常见故障

**首次构建顺序：**

```bash
. $HOME/esp/esp-idf/export.sh
idf.py --version
idf.py --preview set-target esp32s31
idf.py menuconfig      # 核对 BR/EDR only、PSRAM、分区、任务栈
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

**常见故障：**

| 症状 | 可能原因 | 处理 |
|---|---|---|
| `undefined reference to avdtp_* / a2dp_*` | Classic 源未编译 | 打 8.7.2 的 CMake 补丁；确认 `CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY=y` |
| `esp_bt_controller_init` 返回错误 | 控制器模式与链接库不匹配 | 确认 `BT_CTRL_BREDR_ENABLE=y`；不要手写派生符号；clean build |
| `tusb_init()` 失败 / 只有 12M | RHPORT0/PHY 配置错 | 对照 `usb_device_uac` 的 `usb_new_phy()`；检查 `CFG_TUD_MAX_SPEED` |
| Windows Code 10/43 | 缺 Device Qualifier/Other Speed，或 EP 包长不一致 | 按第 3.3/3.4 节核对 28/196/512/64；`lsusb -v` 对比 |
| UAC2 枚举但无声 | AS alt setting 或 EP 未激活 | 检查 `SET_INTERFACE`、`tud_audio_rx_done_pre_read_cb`、slot 队列 |
| FDK 链接报 `__cxa_*`/`operator new` | C++ 运行时/异常设置 | 确认 `-fno-exceptions -fno-rtti`；不要链接异常版 libstdc++ |
| FDK 报 `aacEncOpen` 未定义 | 归档顺序/组件依赖 | `fdk-aac` 放在 `main` 的 `PRIV_REQUIRES`；检查 `libfdk-aac.a` 链接 |
| app 分区不够 | FDK 全量 + 调试符号 | 裁 FDK 源列表；核对 factory 4 MB；不要先砍 BTstack |
| PSRAM 识别不到 | Flash/PSRAM 型号或速度配置错 | 核对 N16R16V、`CONFIG_SPIRAM_MODE_OCT`、80M；P0 用 `esp_psram_get_size()` |
| NVS 初始化失败 | 分区表没有 nvs 或大小不足 | 检查 `partitions.csv` 与 `CONFIG_PARTITION_TABLE_CUSTOM_FILENAME` |
| 运行中 BTstack assert | 在 USB/console 任务调了 BTstack API | 所有 BTstack 调用集中到 run loop 任务；用 `btstack_run_loop_execute_on_main_thread()` |
| 看门狗复位 | BTstack 任务阻塞/栈溢出 | 查高水位；把 `printf`/NVS 写移出 BTstack 回调；确认没有在回调里等 USB |

---

## 9. 里程碑 M0–M6

> 本章把第 7 章的迁移工作和第 8 章的工程骨架排成可验收的 7 个里程碑。每个里程碑都必须“有交付物、有可测量的退出条件、有失败回退”，不能以“代码写完”作为完成标准。  
> 估算口径：1 名熟悉本工程的嵌入式工程师，含编码、联调、自测；不含硬件改板、认证、法务。总工作量 58–90 人日，约 12–18 周。

### 9.1 里程碑总览

| 里程碑 | 主题 | 人日 | 累计周（约） | 决策门 | 核心交付 |
|---|---|---:|---:|---|---|
| M0 | 环境与硬件 bring-up | 3–5 | 1 | G0 | 可复现构建 + USB HS 金丝雀 |
| M1 | USB 复合设备 | 10–15 | 3–4 | G1 | UAC2+CDC+HID 同时枚举、30 min 播放 |
| M2 | BTstack Classic 基线 | 5–10 | 5–6 | G2 | HCI up、inquiry、配对、回连 |
| M3 | A2DP SBC 端到端 | 12–18 | 8–9 | G3 | USB PCM → SBC → 耳机出声 30 min |
| M4 | AAC-LC 与回退 | 6–12 | 10–11 | G4 | AAC 播放 + 性能报告 + SBC 回退 |
| M5 | 产品化功能 | 6–8 | 12–13 | G5 | CDC 控制台、NVS、AVRCP/HID、LED |
| M6 | 稳定性与发布候选 | 16–22 | 16–18 | G6 | flush 标定、8 h soak、RC 固件 |

```text
M0 ──► M1 ──► M2 ──► M3 ──► M4 ──► M5 ──► M6
      G1      G2      G3      G4      G5      G6
```

依赖关系：

- M1 只依赖 M0；不依赖蓝牙。USB 和蓝牙可以两人并行，但第一版建议一人串行，减少上下文切换。
- M2 依赖 M0；与 M1 可并行（不同硬件资源：USB 与 BT 控制器可同时工作，但调试时建议分开）。
- M3 依赖 M1 + M2；是第一个端到端里程碑。
- M4 依赖 M3；AAC 不改变 USB/BT 主链路，只换 codec。
- M5 依赖 M3；控制台/NVS/AVRCP 可与 M4 并行。
- M6 依赖 M1–M5 全部。

### 9.2 M0：环境与硬件 bring-up（3–5 人日）

**目标**：证明“工具链能复现、板子能跑、USB HS 能枚举”，把硬件/环境问题挡在移植之前。

**任务**

1. 安装 ESP-IDF v6.1.x（优先 v6.1.1）与 RISC-V 工具链；记录 `idf.py --version`、`git describe`、Python/CMake/Ninja 版本。
2. `idf.py --preview set-target esp32s31`；跑 hello world + UART 日志 + `esp_chip_info()`。
3. 核对硬件：CPU 320 MHz、Flash 16 MB、PSRAM 16 MB；记录 `esp_flash_get_size()`、`esp_psram_get_size()`、`esp_cpu_get_frequency()`。
4. 点亮 1 颗 RGB（RMT/LEDC 任一），确认 GPIO 与颜色顺序。
5. 跑 `usb_device_uac` 的 `usb_uac` 示例：Windows 10/11 与 Linux 识别为 UAC2 声卡，`lsusb -t` 显示 480M，播放 10 min 无爆音。
6. 跑 ESP-IDF 的 CDC 示例：`/dev/ttyACM*` 可收发；Windows 识别 COM 口。
7. 测量 USB 母线电流：idle、Wi-Fi 关闭、蓝牙未启、USB HS 枚举；记录峰值与纹波。
8. 评审原理图：USB_DP/DM 引脚（模组 40/41）、ESD、VBUS 保险、3.3 V 供电、天线净空；确认 USB-Serial-JTAG（IO33/34）测试点。

**交付物**

- `docs/bringup/M0.md`：环境版本、板子照片/引脚表、测量数据、已知问题。
- 可复现的 `sdkconfig.defaults` 与构建命令。
- `usb_uac` 金丝雀的 `lsusb -v`/`dmesg`/Windows 设备管理器截图。

**验收标准**

- 从干净环境按文档 30 min 内完成构建/烧录。
- USB 枚举为 480 Mbit/s High-Speed，不是 12 Mbit/s。
- PSRAM 识别为 16 MB；CPU 320 MHz。
- UAC2 金丝雀在 Windows 10/11 与 Ubuntu 24.04 上播放 10 min 无爆音、无掉设备。
- 无 brownout/欠压复位；峰值电流记录完整。

**退出条件（G0）**

- 全部通过 → 进入 M1。
- USB 金丝雀失败 → 停止 M1，先解决 PHY/走线/供电/模组问题；不要用“产品固件可能不一样”来绕过。
- PSRAM/Flash 容量不符 → 锁定正确模组型号（N16R16V），否则后续内存预算全部作废。

### 9.3 M1：USB 复合设备（10–15 人日）

**目标**：把现有 UAC2 类移植到 S31，并与 CDC、HID 组成一个复合设备；48 kHz/16 bit/2ch 连续播放 30 min。

**任务**

1. 建 `main/usb/` 模块；`tusb_config.h` 按 HS/复合配置；`CFG_TUD_AUDIO/CDC/HID=1`。
2. 移植 `uac.c` 的 UAC2 类逻辑：Clock Source、Feature Unit、alt setting、RX 回调、音量/静音。
3. 重写 `usb_descriptors.c`：一个 configuration、UAC2 AC+AS、CDC 2 接口、HID 1 接口、IAD、端点分配。
4. 补 Device Qualifier + Other Speed Configuration；FS 用 196 B/64 B，HS 用 28 B（bInterval=1）或 196 B（bInterval=4）。
5. 建 TinyUSB 任务：`usb_new_phy()` + `tusb_init()` + `tud_task()`；不放在 500 µs 定时器里。
6. `usb_serial.c` 接 CDC：环形缓冲、drop-on-full、`tud_cdc_connected()`；控制台先做回环。
7. HID 消费类报告：play/pause/next/prev/vol±；先用固定测试序列验证主机能收到。
8. 播放测试：Windows WASAPI shared/exclusive、Linux ALSA `hw`/PulseAudio/PipeWire；1 kHz 正弦 + 音乐各 30 min。
9. 插拔/挂起：播放中拔插 10 次、主机 S3/S0ix 睡眠唤醒 5 次、主机重启 3 次。
10. 用 `usbmon` 记录每 1 ms 音频包数；确认与所选 `bInterval` 一致，无 7/8 交替（若用 bInterval=1）。

**交付物**

- `main/usb/` 模块与 `tusb_config.h`。
- 描述符 dump（`lsusb -v` 摘要）与端点/接口对照表。
- M1 测试报告：Windows 10/11、Ubuntu/Fedora 枚举与 30 min 播放记录。
- 已知问题清单（例如某主机必须选 exclusive、某 hub 降速）。

**验收标准**

- Windows 设备管理器出现“音频输入和输出”“端口”“人体学输入设备”，无黄色感叹号；Linux `aplay -l`、`/dev/ttyACM*`、`/dev/input/event*` 同时存在。
- 48 kHz/16 bit/2ch 连续 30 min：无爆音、无 xrun、无重新枚举。
- 拔插 10 次、睡眠唤醒 5 次、主机重启 3 次，设备均能恢复。
- CDC 回环 10 KB 无丢字符；HID 报告被 Windows/Linux 播放器接收。
- HS 枚举 480M；音频包节拍稳定（bInterval=4 时 1 包/ms、192 B；bInterval=1 时 8 包/ms、24 B）。

**退出条件（G1）**

- 通过 → 继续路线 B（移植现有 UAC2 类）。
- 复合描述符/枚举失败，且 15 人日内无法定位 → 切路线 A：用 `usb_device_uac` 的 `AS_PART` 模式，复用其 UAC2 回调/FIFO/反馈，自己拼 CDC/HID 描述符；预计 +1–2 周。
- 只能 FS 枚举 → 先以 FS 12M 打通音频（48k/16/2ch 仍够），HS 作为并行问题；但产品验收仍要求 HS，不能把 FS 当最终状态。

### 9.4 M2：BTstack Classic 基线（5–10 人日）

**目标**：BTstack v1.8.3 在 S31 上跑通 HCI、inquiry、SSP 配对、链路密钥保存与回连；不要求出声。

**任务**

1. BTstack v1.8.3 out-of-tree 接入；项目自己的 `btstack_config.h`；CMake Classic gate 补丁。
2. `esp_bt_controller_init/enable`（BR/EDR only）+ VHCI 回调；确认 synchronous VHCI 分支。
3. HCI Reset、Read Local Version、Read Local Supported Features、Read Buffer Size；保存原始返回。
4. 解析 bit 54（non-flushable PB）与控制器 ACL 缓冲数；记录 `HCI_Read_Buffer_Size` 的 ACL MTU/包数。
5. `gap_enable_link_watchdog(200)` 后回读 `HCI_Read_Automatic_Flush_Timeout`（自定义命令），确认 320 slots。
6. inquiry + remote name + SDP（A2DP/AVRCP 服务）；SSP Just Works 和数字比较两种。
7. 链路密钥写 NVS（`btstack_tlv_esp32`）；重启后回连；`forget` 清除。
8. 1 h 空载/扫描/配对循环，确认无死机、无看门狗、无内存下降。

**交付物**

- BTstack 配置、补丁清单、HCI feature/buffer 日志。
- 配对/回连测试记录（≥10 次）。
- 控制器能力结论：bit 54、0x0C27、0x0C5F、ACL 缓冲数。

**验收标准**

- HCI up 100%；inquiry 能发现目标耳机（名称/RSSI/CoD 正确）。
- 配对成功率 ≥90%（10 次）；重启回连 ≥95%；`forget` 后不再回连。
- 1 h 循环无死机、无看门狗复位、无持续内存下降。
- 控制器能力日志完整，能回答“bit 54 是否为 1、0x0C27 是否成功”。

**退出条件（G2）**

- 通过 → 进入 M3。
- 10 个工作日内 HCI/配对仍不通，或控制器返回异常 → 切 Bluedroid/`esp_bt_audio`；第一版工期 +2–3 周，失去 per-CID flush/PB 精细控制；此决策由项目负责人签字，不在 M3 再反复。
- bit 54=0 或 0x0C27 不支持 → 不阻塞 M3，但记录到风险 R03，M6 用 fallback 矩阵处理。

### 9.5 M3：A2DP SBC 端到端（12–18 人日）

**目标**：USB PCM → slot 队列 → SBC 编码 → AVDTP/RTP → 耳机出声，连续 30 min 稳定。

**任务**

1. 移植 `btstack_avdtp_source.c` 的 slot 池、pump、RTP 时间戳、发送门控、AVDTP 事件骨架。
2. 建 `audio_pipeline`：USB ring → slot → SBC 编码 → can-send；第一版不建独立 frame 队列，编码在 BTstack 任务内直接发送。
3. 5 ms 发送泵/节拍信用（按第 5.5 节）；`samples_ready` 按墙钟累计；50 ms 封顶；欠载暂停发送、恢复 hole-snap。
4. AVDTP 发现 SEP、SET_CONFIGURATION、OPEN、START；SBC 能力模板（48 kHz、16 bit、Stereo/Joint Stereo、16 blocks、8 subbands、bitpool 由耳机/MTU 决定）。
5. 发送路径：`a2dp_source_stream_send_media_payload_rtp()`；RTP 时间戳按 `num_frames × 128` 递增；SSRC 按补丁。
6. 计数器：`src_tx_pkts`、`src_tx_stall_drops`、`usb_slot_push_drops`、underrun、flush；控制台 `status` 可读。
7. 连接/断开/重连、暂停/恢复、耳机开关机；播放中拔插 USB；记录恢复时间。
8. CPU/内存基线：SBC 播放时单核占用、内部最大空闲块、任务栈高水位。

**交付物**

- 第一版“能出声”的固件。
- SBC 测试报告：30 min 播放、重连、暂停/恢复、计数器。
- CPU/内存基线报告。
- transport 移植的 diff 说明（保留/删除/替换清单）。

**验收标准**

- 30 min 连续 SBC 播放：无持续卡顿、无断流、无死机；主观无明显爆音。
- 断开/重连 10 次成功；暂停/恢复 20 次无异常；播放中拔插 USB 5 次能恢复。
- SBC 单核 CPU <30%；内部最大空闲块 >100 KB（M3 阶段尚未加 AAC，应更宽裕）。
- `src_tx_pkts` 持续增长；`src_tx_stall_drops` 偶发但在弱链路外不持续增长。
- 延迟粗测（USB 到 HCI）<100 ms（详细测量在 M6）。

**退出条件（G3）**

- 通过 → 进入 M4。
- SBC 30 min 不稳定 → 不进入 AAC；先定位是控制器/VHCI、slot 队列、还是 AVDTP 配置；必要时切 Bluedroid。
- 若切换 Bluedroid → M3 的 transport 工作部分作废，M4 改为适配 `esp_a2d_source_audio_data_send()`；整体 +2–3 周。

### 9.6 M4：AAC-LC 与码流回退（6–12 人日）

**目标**：FDK-AAC 在 RISC-V 上实时编码 AAC-LC，耳机协商成功并出声；AAC 不可用时自动回退 SBC。

**任务**

1. FDK-AAC 2.0.3 RISC-V 构建：删 `FDK_ARM_ARCH`、2 声道配置、`-O2`、编码器子集。
2. 移植 `codec_aac.c`：`aacEncOpen/SetParam/Encode`、LATM `StreamMuxConfig`、对象类型、MTU 预算。
3. AAC SEP 注册、能力匹配、SET_CONFIGURATION；码率默认 192 kbps，上限按 MTU。
4. 编码任务/调用栈：先并入 BTstack 任务（基线 16 KB，按第 5.7.3 节；AAC 实测高水位不足时增到 24–32 KB），测 CPU 后再决定是否拆任务。
5. 回退：耳机不支持 AAC、SET_CONFIGURATION 被拒、编码失败、CPU 过载 → 自动回退 SBC 48/16；控制台 `codec sbc` 强制。
6. 计数器：AAC 帧数、编码耗时 P50/P99、平均码率、LATM 头错误。
7. 30 min AAC 播放 + 30 min SBC 对照；内存泄漏/栈高水位。

**交付物**

- AAC-LC 播放固件 + 性能报告（CPU、内存、P99 编码时间、实际码率）。
- 回退路径测试记录（禁用 AAC、耳机拒绝、模拟编码失败）。
- FDK 构建脚本/组件与尺寸报告。

**验收标准**

- AAC 192 kbps 连续 30 min：无持续卡顿、无断流；单核 CPU <60%；P99 编码时间 <12 ms。
- 内部最大空闲块 >80 KB；无内存泄漏（1 h 内堆下降 <2 KB）。
- AAC 被拒/禁用时，2 s 内回退 SBC 并出声；控制台状态显示当前码流。
- SBC 回退路径回归通过（M3 验收项不退化）。

**退出条件（G4）**

- 通过 → 进入 M5。
- CPU >60% 或持续 underrun → 依次尝试：降到 128 kbps、优化 FDK 编译/内存、改用 `esp_audio_codec` AAC-LC；仍不达标则第一版只发 SBC，AAC 作为后续版本。
- AAC 配置/ LATM 与耳机不兼容 → 记录耳机型号与拒绝码；优先修 LATM/对象类型，不要用“所有耳机都这样”下结论。

### 9.7 M5：产品化功能（6–8 人日）

**目标**：无上位机可用：CDC 文本控制台完成扫描/配对/连接/断开/遗忘/状态/设置；NVS 保存；AVRCP/HID 双向；LED 状态。

**任务**

1. CDC 行命令解析器：`help/status/scan/list/pair/connect/disconnect/forget/codec/vol/flush/reboot/factory`；`OK/ERR/EVT` 输出。
2. 事件队列：扫描结果、连接/断开、码流、AVRCP 按键、错误；主机未开串口时丢弃，不阻塞。
3. NVS schema：`codec_dis`、`volume`、`flush_ms`、`last_dev`、2 个槽位（存储预留 8）、`local_name`、`boot_conn`；`factory` 清除。
4. 回连：上电读 `last_dev`，超时回退扫描；配对成功写槽位；`forget` 清链路密钥 + 槽位。
5. AVRCP Target：耳机 play/pause/next/prev/vol → USB HID 消费类报告；AVRCP Controller：UAC2 音量/静音 → 耳机绝对音量。
6. LED 状态机：未配对/扫描/连接/播放/弱链路/错误；不阻塞音频。
7. 设置持久化：重启 10 次、断电 10 次，设置与配对不丢；NVS 写失败不阻塞音频。

**交付物**

- 可用 dongle 固件 + 命令参考（`docs/console.md`）。
- NVS schema 文档与恢复出厂说明。
- M5 功能测试记录。

**验收标准**

- 所有命令可用，响应正确，不丢字符；非法参数返回 `ERR`。
- 扫描/配对/连接/断开/遗忘全流程通过；重启后设置与配对保留。
- 耳机按键能控制 Windows/Linux 播放器；电脑音量滑块能改耳机音量；静音同步。
- `factory` 后恢复默认、清除配对；再次配对正常。
- M1–M4 的音频验收项不退化。

**退出条件（G5）**

- 通过 → 功能冻结，进入 M6；此后只修 bug，不加功能。
- 控制台/ NVS 有阻塞音频的缺陷 → 必须修完再进 M6；不能在 M6 用“稳定性测试”掩盖功能缺陷。

### 9.8 M6：稳定性、性能与发布候选（16–22 人日）

**目标**：把“能工作”变成“可发布”：flush/PB 标定、弱链路、长跑、主机/耳机矩阵、功耗/热、异常路径、文档与生产测试。

**任务**

1. **flush/PB 标定**：按 10.8 节，bit 54 检查、0x0C27 回读、PB 标记抓包、弱链路触发、Enhanced Flush、200/300/500/800 ms 扫参。
2. **弱链路**：衰减 0/10/20/30/40 dB、距离 1/5/10/15 m、人体遮挡、2.4 GHz 干扰；记录 flush、断连、恢复时间、空洞长度。
3. **长跑**：2 h 与 8 h soak；播放/暂停/切歌/耳机开关/ USB 插拔；堆/栈/计数器趋势。
4. **主机矩阵**：Windows 10 22H2、Windows 11 23H2/24H2、Ubuntu 22.04/24.04、Fedora 40；USB-A/USB-C、直插/Hub/扩展坞。
5. **耳机矩阵**：≥5 款，覆盖 SBC-only、AAC-LC、AirPods（AAC）、Sony（强制 SBC）、Bose/Sennheiser；记录协商码流/码率/延迟。
6. **功耗/热**：idle、播放、配对峰值；4.75 V 低压；外壳温度；USB 母线峰值 <500 mA。
7. **异常路径**：AAC 被拒、配对失败/超时、耳机断电、USB 拔插、主机重启、NVS 损坏、栈溢出/看门狗、描述符异常。
8. **启动时间**：上电到 USB 枚举、到可播放；优化 NVS/控制器初始化顺序。
9. **文档/生产**：更新本方案、测试报告、known issues、生产测试步骤（USB 枚举 + 播放 + 配对 + 版本读取）。
10. **发布评审**：风险登记表逐项签字；许可证/认证状态确认；RC 固件打 tag。

**交付物**

- flush/PB 标定报告 + 量产默认参数。
- 完整测试报告（主机/耳机/弱链路/长跑/功耗/异常）。
- RC 固件 + release notes + known issues。
- 生产测试说明与通过/失败判据。

**验收标准**

- 第 1 章的范围与验收要求全部通过。
- 8 h soak 无死机、无看门狗、无内存泄漏（堆下降 <2 KB/h）。
- 弱链路 -80 dBm 下 2 min 内不断连；空洞 <500 ms 且自动恢复；正常距离无误 flush。
- 5 款耳机、Windows/Linux 主机矩阵全部能播放；SBC 回退可靠。
- 内部最大空闲块 >80 KB；AAC 单核 <60%；峰值电流 <500 mA；外壳温度 <70°C。
- 无未关闭的 P1 风险；许可证/认证项有明确状态（已签/待签/不适用）。

**退出条件（G6）**

- 通过 → 发布候选/量产。
- 未通过 → 按风险登记表决定：延期、降级（只发 SBC）、或回退 RP2350 双芯片路线；不允许带 P1 缺陷发布。

### 9.9 决策门汇总

| 门 | 时点 | 决策 | 触发条件 | 动作 |
|---|---|---|---|---|
| G0 | M0 结束 | 硬件/工具链是否可用 | USB HS 金丝雀失败、PSRAM/Flash 不符 | 停止，修硬件/换模组 |
| G1 | M1 结束 | USB 路线 B 还是 A | 复合枚举/30 min 播放失败，15 人日未解决 | 切 `usb_device_uac` AS_PART；或先 FS |
| G2 | M2 结束 | BTstack 还是 Bluedroid | HCI/配对 10 人日未通 | 切 Bluedroid/`esp_bt_audio`，+2–3 周 |
| G3 | M3 结束 | A2DP SBC 是否稳定 | 30 min 持续卡顿/断流 | 先定位；必要时切 Bluedroid |
| G4 | M4 结束 | AAC 是否达标 | CPU >60%、P99 >12 ms、持续 underrun | 降码率/换 `esp_audio_codec`/只发 SBC |
| G5 | M5 结束 | 功能是否冻结 | 命令/NVS/AVRCP 有阻塞缺陷 | 修完再进 M6 |
| G6 | M6 结束 | 是否发布 | 验收/长跑/风险/许可未过 | 延期/降级/回退 |

### 9.10 工作量与关键路径

| 里程碑 | 人日 | 可并行工作 |
|---|---:|---|
| M0 | 3–5 | 硬件评审、认证询价 |
| M1 | 10–15 | M2 的 BTstack 编译/HCI 预研 |
| M2 | 5–10 | M1 的 USB 长跑 |
| M3 | 12–18 | M4 的 FDK 构建、M5 的控制台解析器 |
| M4 | 6–12 | M5 的 NVS/AVRCP |
| M5 | 6–8 | M6 的测试用例/工具 |
| M6 | 16–22 | 文档、生产测试、认证 |
| **合计** | **58–90** | 约 12–18 周（1 人） |

关键路径：**M1（USB 复合）→ M2（BTstack Classic）→ M3（SBC 端到端）→ M6（flush 标定/长跑）**。

- M1 和 M2 可以两人并行，把日历时间压到 10–12 周；但接口（USB 回调 vs BTstack 任务）要提前定好。
- M4 的 FDK 构建可以在 M3 期间并行做，不占关键路径。
- M6 的弱链路/长跑必须等 M5 功能冻结，不能提前“边加功能边 soak”。

### 9.11 延期与切换预案

| 情形 | 影响 | 预案 |
|---|---|---|
| USB 复合枚举卡住 | M1 延期，M3 无法开始 | G1 切 `usb_device_uac` AS_PART；或先 FS 12M 打通音频，HS 并行 |
| BTstack S31 Classic 不通 | M2/M3 延期 | G2 切 Bluedroid；现有 transport 暂停，codec 复用；+2–3 周 |
| S31 preview 出现阻塞 bug | 全项目延期 | 锁 IDF 版本、报 Espressif；同时用 RP2350 + CYW43439 做技术兜底（不作为产品路线） |
| AAC 实时性不达标 | M4 延期 | 降 128 kbps、换 `esp_audio_codec`、只发 SBC；AAC 后置 |
| 模组/芯片供货 | M0/M6 延期 | 小批样机、锁料号、WROOM-3U 备选；认证用同芯片 |
| 认证/许可未就绪 | 发布延期 | 先做技术样机/自用；销售前完成 BT SIG、AAC、USB-IF、FCC/CE |

排期缓冲：总工期预留 **20%**（约 2–4 周），只用于已知风险的应对，不用于加功能。每个里程碑结束做一次“实际 vs 估算”复盘，偏差 >30% 时重排后续里程碑。

---

## 10. 测试计划

> 本章给出第一版从 M0 到 M6 的测试环境、用例、判定标准和记录方式。测试不是“最后跑一遍”，每个里程碑都有对应的测试门槛；未通过不得进入下一里程碑。  
> 用例编号规则：`USB-*` 枚举/接口，`AUD-*` 音频，`BT-*` 蓝牙，`CODEC-*` 码流/AVRCP，`LAT-*` 延迟，`STR-*` 压力/弱链路，`RES-*` 资源/功耗，`HOST-*` 主机矩阵，`FLT-*` 异常注入。

### 10.1 测试环境与样机

#### 10.1.1 样机

| 项目 | 要求 | 用途 |
|---|---|---|
| DUT | ≥3 台 S31 样机（同版本固件） | 排除个体差异 |
| 调试板 | 1 台带 USB-Serial-JTAG 测试点、UART 日志、电流测量点 | bring-up/抓日志 |
| 固件 | 每个里程碑打 tag；记录 git hash、IDF/BTstack/FDK 版本 | 可追溯 |
| 供电 | USB 口 ≥500 mA；可调电源 4.75–5.25 V | 低压/峰值测试 |
| 外壳 | 最终外壳或等效屏蔽/天线环境 | RF/温升 |

#### 10.1.2 主机

- Windows 10 22H2（19045）与 Windows 11 23H2/24H2，各至少 1 台 Intel 与 1 台 AMD 平台。
- Ubuntu 22.04 LTS、Ubuntu 24.04 LTS、Fedora 40；PipeWire 与 PulseAudio 各测一轮。
- USB 端口：直插 USB-A、直插 USB-C、外接供电 Hub、无源 Hub、扩展坞。
- 不在虚拟机/远程桌面下做音频验收；VM 只用于构建。

#### 10.1.3 耳机

至少 5 款，覆盖：

| 类型 | 示例 | 关注点 |
|---|---|---|
| SBC-only | 老款头戴/车载 | 强制 SBC 回退、bitpool |
| AAC-LC | AirPods Pro / 主流安卓耳机 | AAC 协商、LATM、延迟 |
| 双模但强制 SBC | Sony WH-1000XM 系列（关闭 LDAC） | 不支持 LDAC 时的 SBC 行为 |
| 高延迟/低延迟型号 | 游戏耳机、降噪耳机 | A2DP 自身延迟、flush 恢复 |
| 劣质/兼容性差型号 | 白牌耳机 | 配对失败、配置拒绝、异常断开 |

每款耳机记录：型号、固件、支持的编解码器、是否支持绝对音量、实测延迟。

#### 10.1.4 工具

| 工具 | 用途 |
|---|---|
| `lsusb -t/-v`、`usbmon`、Wireshark | USB 枚举、描述符、ISO 包节拍 |
| BTstack HCI dump / `btsnoop` / Wireshark | HCI 命令/事件、PB 标志、flush |
| `aplay`、`pw-play`、`ffplay`、Audacity/REAPER | 播放与录音 |
| `socat`、`picocom`、Python `pyserial` | CDC 命令与自动化 |
| `idf.py monitor`、coredump | 固件日志/崩溃 |
| FreeRTOS runtime stats、`heap_caps_*`、`uxTaskGetStackHighWaterMark` | CPU/内存/栈 |
| USB 功率计、可调电源、热像仪/热电偶 | 功耗/温升 |
| RF 衰减器、屏蔽箱、2.4 GHz 干扰源 | 弱链路/干扰 |
| 逻辑分析仪/示波器 | GPIO 打点、USB/HCI 时序 |
| 声学记录设备（麦克风+声卡） | 端到端延迟 |

#### 10.1.5 测试信号

- 1 kHz 正弦，-20 dBFS，30 min 循环；
- 20 Hz–20 kHz 扫频；
- 粉红噪声；
- 左/右声道分离测试音；
- 静音；
- 真实音乐（多首，覆盖人声/低频/大动态）；
- 切换/暂停/恢复序列。

### 10.2 测试分层与准入

| 层级 | 内容 | 执行时点 | 通过标准 |
|---|---|---|---|
| L1 单元 | codec 头解析、环形缓冲、NVS schema、命令解析（可在主机编译） | 每次提交/CI | 全部断言通过 |
| L2 组件 | USB 描述符解析、CDC 回环、HID 报告、NVS 读写 | 每个里程碑 | 组件接口正确 |
| L3 系统 | 主机 + DUT + 耳机，端到端 | M3 起 | 用例通过 |
| L4 验收 | 长跑、弱链路、主机/耳机矩阵、异常 | M6 | 第 1 章的范围与验收要求全部通过 |

准入规则：

- M0 未通过，不跑 M1 用例；
- M1 未通过，不跑 M2 的 A2DP 用例（HCI 用例可单独跑）；
- M3 未通过，不跑 AAC 验收（AAC 构建可并行）；
- M5 功能未冻结，不跑 8 h soak（避免把功能 bug 当成稳定性问题）。

### 10.3 USB 枚举测试

| ID | 用例 | 方法 | 通过标准 |
|---|---|---|---|
| USB-01 | Windows 10 枚举 | 设备管理器 + `usbview` | UAC2/CDC/HID 三类都有，无黄色感叹号/Code 10/43 |
| USB-02 | Windows 11 枚举 | 同上 | 同上 |
| USB-03 | Ubuntu 枚举 | `lsusb -t`、`aplay -l`、`dmesg` | 480M；声卡/`ttyACM`/`input` 都在 |
| USB-04 | Fedora 枚举 | 同上 | 同上 |
| USB-05 | HS 速率 | `lsusb -t` 显示 480M；Windows 设备属性 | 不是 12M FS |
| USB-06 | 描述符完整性 | `lsusb -v` + 脚本核对 | `bcdUSB=0x0200`、`bMaxPacketSize0=64`、Device Qualifier、Other Speed Configuration 存在 |
| USB-07 | 接口/端点 | 描述符 dump | IAD 正确；UAC2 OUT 0x01、INT IN 0x83、CDC CMD 0x84、DATA OUT 0x04、DATA IN 0x85、HID 0x86；包长 28/196/512/64/8 与 `tusb_config.h` 一致 |
| USB-08 | 音频包节拍 | `usbmon` 抓 10 s | bInterval=4：1 包/ms、192 B；bInterval=1：8 包/ms、24 B；无 7/8 交替 |
| USB-09 | 插拔 | 播放中拔插 50 次 | 每次重新枚举；不死机；无 Code 10 |
| USB-10 | 睡眠/唤醒 | Windows S3/S0ix、Linux suspend 5 次 | 能恢复播放；不能恢复时能重新枚举；不死机 |
| USB-11 | 主机重启 | 播放中重启 3 次 | DUT 重新枚举；设置/配对保留 |
| USB-12 | Hub/扩展坞 | 供电 Hub、无源 Hub、USB-C 扩展坞 | 枚举成功；音频无持续 xrun；记录降速/失败组合 |
| USB-13 | 劣质线材 | 2 根非认证线、1 根延长线 | 允许枚举失败，但不能损坏设备/死机；失败可恢复 |
| USB-14 | CDC | `picocom`/`socat` 逐条命令 | 响应正确、不丢字符；命令表全覆盖 |
| USB-15 | HID | 耳机按键/固定测试序列 | Windows/Linux 播放器响应；报告值正确 |
| USB-16 | 选择性挂起 | Windows USB 选择性挂起开/关 | 开：能唤醒；关：不消失；两种都不影响音频恢复 |
| USB-17 | 冷启动 | 断电 10 s 后上电 20 次 | 每次枚举成功；无 boot loop |
| USB-18 | 双主机 | 同一 DUT 在 Win/Linux 间轮换 10 次 | 每次重新枚举；无残留配置/驱动问题 |

判定：USB-01–08、14–18 必须全部通过；USB-09–13 允许记录“特定 Hub/线材失败”，但必须给出规避说明。

### 10.4 UAC2 音频测试

| ID | 用例 | 方法 | 通过标准 |
|---|---|---|---|
| AUD-01 | 格式/时钟 | `aplay -v`、UAC2 请求抓包 | 只声明 48 kHz/16 bit/2ch；Clock Source 返回 48000；无录音接口 |
| AUD-02 | 30 min 正弦 | 1 kHz -20 dBFS 循环 30 min | 无爆音、无断流、无 xrun；计数器不增长 |
| AUD-03 | 扫频 | 20 Hz–20 kHz，10 次 | 无异常噪声/断续；左右声道正确 |
| AUD-04 | 音乐 | 3 首不同风格，各 15 min | 主观无明显失真/卡顿；无 xrun |
| AUD-05 | 声道 | 左/右分离测试音 | 声道不互换、不混单 |
| AUD-06 | 音量/静音 | 主机滑块 0–100、静音切换 20 次 | 音量单调；无 zipper noise；静音立即生效 |
| AUD-07 | WASAPI | Windows shared/exclusive 各 30 min | 两种模式都能播放；切换不爆音 |
| AUD-08 | Linux 音频栈 | ALSA `hw`、PulseAudio、PipeWire 各 30 min | 都能播放；`xrun` 计数为 0 或可解释 |
| AUD-09 | 无录音 | 主机录音列表/`arecord -l` | 不出现 capture 设备；不会误录 |
| AUD-10 | 欠载/溢出 | 人为暂停主机播放、快速恢复 50 次 | 不出现持续静音；恢复后时间戳/音频正常 |
| AUD-11 | 采样率切换 | 主机尝试 44.1/96 kHz | 主机应拒绝或重采样到 48 kHz；DUT 不崩溃 |
| AUD-12 | 长跑漂移 | 2 h 连续播放，记录 slot 深度/underrun | 无周期性 underrun/overrun；音调不漂；必要时评估 async feedback |

说明：V1 是 adaptive、无反馈端点。AUD-12 出现周期性 underrun 时，先调 slot 深度/节拍，再评估升级 async；不要在 V1 验收前强行加 feedback。

### 10.5 蓝牙扫描、配对与连接测试

| ID | 用例 | 方法 | 通过标准 |
|---|---|---|---|
| BT-01 | inquiry | `scan` 10 s | 发现目标耳机；名称/RSSI/CoD 正确 |
| BT-02 | 扫描边界 | 耳机不可发现/已连接其他主机 | 扫描结束有 `EVT SCAN_END`；不崩溃 |
| BT-03 | Just Works 配对 | 10 次 | ≥9 次成功；失败可重试 |
| BT-04 | 数字比较 | 支持 SSP 数字比较的耳机 5 次 | CDC 显示验证码；确认后成功；拒绝后不配对 |
| BT-05 | 配对超时/错误码 | 不确认/输错 | 超时返回 `ERR`；不残留半配对状态 |
| BT-06 | 回连 | 重启 DUT、耳机开关机各 10 次 | ≥95% 自动回连；超时后回退扫描 |
| BT-07 | forget | `forget <mac>` 后重启 | 不再回连；链路密钥删除；可重新配对 |
| BT-08 | 双槽位 | 配对 2 台耳机，切换 | 两个槽位独立；切换不串音；V1 不要求同时连接 |
| BT-09 | 距离/遮挡 | 1/5/10/15 m、人体遮挡 | 记录断连阈值；不断连的距离内音频稳定 |
| BT-10 | 配对压力 | 连续配对/断开 50 次 | 无死机、无内存泄漏、无残留连接 |
| BT-11 | 耳机异常 | 配对中关耳机、播放中关耳机 | 返回 `EVT DISC`；可重连；不死机 |
| BT-12 | 本机名 | 修改 `local_name` 后重启 | 主机扫描显示新名称；长度/UTF-8 正确 |

### 10.6 码流、音质与 AVRCP 测试

| ID | 用例 | 方法 | 通过标准 |
|---|---|---|---|
| CODEC-01 | SBC 配置 | HCI/AVDTP 抓包 | 48 kHz/16 bit/2ch；16 blocks、8 subbands；bitpool 在耳机能力范围内 |
| CODEC-02 | SBC 30 min | 播放音乐/正弦 | 无持续卡顿；`src_tx_pkts` 增长；无 decoder error |
| CODEC-03 | AAC 配置 | 抓包 | AAC-LC、48 kHz/2ch、LATM；码率 192 kbps（或协商值）；对象类型正确 |
| CODEC-04 | AAC 30 min | 播放音乐/正弦 | 无持续卡顿；CPU/内存达标；无 LATM 头错误 |
| CODEC-05 | AAC 回退 | `codec sbc` 强制、耳机拒绝 AAC、模拟编码失败 | 2 s 内回退 SBC；出声；状态显示 SBC |
| CODEC-06 | 码率/MTU | 抓包统计 | 实际码率与协商一致；单包 ≤ MTU；无分片异常 |
| CODEC-07 | 时间戳 | 抓 RTP 头 | 时间戳按 128/1024 样本递增；无大跳变；SSRC 符合补丁 |
| CODEC-08 | AVRCP 按键 | 耳机 play/pause/next/prev/vol± | HID 报告正确；主机播放器响应；无重复/丢失 |
| CODEC-09 | 绝对音量 | 主机滑块 ↔ 耳机音量 | 双向同步；步进合理；静音一致 |
| CODEC-10 | 播放状态 | 主机播放/暂停/切歌 | `EVT AVRCP ...` 状态正确；可选元数据不阻塞 |
| CODEC-11 | 码流切换 | 断开→改 `codec`→重连 | 下一次连接使用新码流；失败回退 SBC |

音质判定以“无爆音、无持续卡顿、无失真、声道正确”为主；V1 不做实验室 THD+N 验收，但保留录音样本供对比。

### 10.7 延迟测试

#### 10.7.1 端到端声学延迟

方法：

1. 主机同时播放同一段 click 到 DUT（USB 声卡）和参考声卡（有线）。
2. 参考声卡输出接耳机/扬声器作为电参考；麦克风录 DUT 耳机扬声器。
3. 双通道录音，测两个 click 的到达时间差。
4. 重复 10 次，取均值/P95/最大值；扣除参考链路已知延迟。

判定：

- 典型耳机端到端 ≤250 ms；
- 同一耳机重复测量抖动 ≤20 ms；
- 无 underrun 导致的额外空洞。

#### 10.7.2 DUT 内部延迟

用 GPIO 打点：

- UAC2 RX 回调进入 → GPIO 拉高；
- `a2dp_source_stream_send_media_payload_rtp()` 返回 → GPIO 拉低/翻转；
- 逻辑分析仪测 USB 包到 HCI 发送的间隔。

判定：

- SBC：USB 帧到 HCI 发送均值 ≤60 ms，P95 ≤80 ms，P99 ≤100 ms；
- AAC：均值 ≤80 ms，P95 ≤110 ms，P99 ≤130 ms（含 1024 帧缓冲）；
- 打点不能改变实时性；测试固件单独编译。

#### 10.7.3 延迟矩阵

| 码流 | 耳机 | 5 次均值 | P95 | 最大 | 备注 |
|---|---|---:|---:|---:|---|
| SBC | A/B/C | | | | |
| AAC | A/B/C | | | | |

延迟目标不是“越低越好”：V1 以稳定为先，slot 深度/编码节拍可调；M6 再决定量产参数。

### 10.8 压力、弱链路与恢复测试

#### 10.8.1 弱链路

| ID | 用例 | 方法 | 通过标准 |
|---|---|---|---|
| STR-01 | 衰减扫参 | 0/10/20/30/40 dB，各 5 min | 记录 RSSI、flush、断连、空洞；-80 dBm 内 2 min 不断连 |
| STR-02 | 距离 | 1/5/10/15 m，室内 | 记录稳定/断连距离；不断连距离内无持续卡顿 |
| STR-03 | 人体遮挡 | 手持/转身/走远 | 允许短暂空洞；<500 ms 恢复；不断连 |
| STR-04 | 2.4 GHz 干扰 | Wi-Fi AP 满速、微波炉、蓝牙鼠标 | 记录 flush/重传；音频可恢复；不死机 |
| STR-05 | 边界移动 | 走出/走回范围 10 次 | 每次能回连/恢复；无 boot loop |
| STR-06 | 长时间弱链路 | -80 dBm 30 min | 不 accumulating 延迟；内存/计数稳定 |

#### 10.8.2 flush/PB 专项

| ID | 用例 | 方法 | 通过标准 |
|---|---|---|---|
| STR-07 | bit 54 | HCI Read Local Supported Features | 记录是否为 1；为 0 时触发 R03 fallback |
| STR-08 | 自动冲刷回读 | 连接后 `HCI_Read_Automatic_Flush_Timeout` | 回读 320 slots（200 ms）或记录实际值 |
| STR-09 | PB 标记 | HCI 抓 ACL 包头 | 信令/AACP PB=0b00；AVDTP 媒体 PB=0b10；计数增长 |
| STR-10 | 触发自动冲刷 | 弱链路/堵塞 | `Flush Occurred` 增长；连接不断；空洞可恢复 |
| STR-11 | Enhanced Flush | 人为堵塞后触发 0x0C5F | `Enhanced Flush Complete` 上报；信令不丢 |
| STR-12 | 阈值扫参 | 200/300/500/800 ms | 记录 flush 频率、空洞、延迟；选定量产默认 |
| STR-13 | fallback | 模拟 bit54=0/命令失败 | 按第 11 章 R03 的 fallback 运行，不死机 |

#### 10.8.3 长跑

| ID | 用例 | 方法 | 通过标准 |
|---|---|---|---|
| STR-14 | 2 h soak | 播放/暂停/切歌循环 | 无死机、无看门狗、无持续内存下降 |
| STR-15 | 8 h soak | 连续播放 + 每小时暂停/恢复 | 堆下降 <2 KB/h；栈高水位 >30%；计数器稳定 |
| STR-16 | 插拔循环 | USB 拔插 100 次（含播放中） | 无死机；枚举成功；设置保留 |
| STR-17 | 耳机循环 | 耳机开关机 100 次 | 回连/重连成功；无残留连接 |
| STR-18 | 主机循环 | 重启/睡眠 50 次 | 每次恢复；无 boot loop |

### 10.9 CPU、内存、功耗与热测试

| ID | 用例 | 方法 | 通过标准 |
|---|---|---|---|
| RES-01 | CPU 基线 | `vTaskGetRunTimeStats`，idle/SBC/AAC | SBC 单核 <30%；AAC <60%；控制台/led 不抢占音频 |
| RES-02 | 编码 P99 | GPIO/时间戳统计 10 min | SBC <3 ms；AAC <12 ms（1024 帧） |
| RES-03 | 内部 SRAM | `heap_caps_get_largest_free_block` | 最大空闲块 >80 KB |
| RES-04 | 栈 | `uxTaskGetStackHighWaterMark` | 所有任务余量 >30% |
| RES-05 | PSRAM | `heap_caps_get_free_size(MALLOC_CAP_SPIRAM)` | 空闲 >8 MB；无分配失败 |
| RES-06 | 泄漏 | 1 h/8 h 堆曲线 | 下降 <2 KB/h；无单调下降 |
| RES-07 | 功耗 idle | USB 功率计 | 记录值；无异常峰值 |
| RES-08 | 功耗播放 | SBC/AAC 各 10 min | 峰值 <500 mA；平均记录 |
| RES-09 | 低压 | 4.75 V 播放/配对 | 无 brownout/复位 |
| RES-10 | 温升 | 热电偶/热像仪，25°C 环境 1 h | 外壳 <70°C；芯片 <85°C（按规格） |
| RES-11 | 启动时间 | 上电到枚举/到可播放 | 枚举 <2 s；可播放 <5 s |
| RES-12 | NVS 寿命 | 反复写设置 10,000 次（加速） | 无写失败；NVS 统计正常 |

### 10.10 Windows/Linux 主机矩阵

| 主机 | 版本 | 枚举 | 播放 | CDC | HID | 音量 | 睡眠/唤醒 | 结论 |
|---|---|---|---|---|---|---|---|---|
| Windows 10 | 22H2 | | | | | | | |
| Windows 11 | 23H2 | | | | | | | |
| Windows 11 | 24H2 | | | | | | | |
| Ubuntu | 22.04 | | | | | | | |
| Ubuntu | 24.04 | | | | | | | |
| Fedora | 40 | | | | | | | |

每个单元格记录：通过/失败/有条件通过（说明）。失败必须附 `lsusb -v`、`dmesg`、固件日志。

### 10.11 异常与故障注入

| ID | 场景 | 注入方法 | 期望 |
|---|---|---|---|
| FLT-01 | AAC 被拒 | 耳机不支持/强制拒绝 | 回退 SBC；`EVT` 说明原因；不崩溃 |
| FLT-02 | 配对失败 | 错误验证码/超时 | 返回 `ERR`；可重试；无半配对残留 |
| FLT-03 | 耳机断电 | 播放中关耳机 | `EVT DISC`；停止发送；可重连 |
| FLT-04 | USB 拔插 | 播放中拔/插 | 停止音频；重新枚举；slot 清空；不爆音 |
| FLT-05 | 主机重启 | 播放中重启 | DUT 回连；USB 重新枚举 |
| FLT-06 | NVS 损坏 | 擦除/写坏 NVS 分区 | 恢复默认；不 boot loop；提示 `EVT NVS_RESET` |
| FLT-07 | 栈溢出 | 人为缩小栈/深调用 | 看门狗/panic 可定位；重启后恢复 |
| FLT-08 | 内存耗尽 | 人为占满内部 SRAM | 编码/发送降级；不崩溃；日志可读 |
| FLT-09 | CDC 关闭 | 关闭串口/拔掉主机 | 音频继续；事件丢弃；不阻塞 |
| FLT-10 | 描述符异常 | 错误 EP 包长/缺 qualifier | 主机拒绝枚举；DUT 不死机；日志可定位 |
| FLT-11 | 看门狗 | 人为阻塞 BTstack 任务 | 复位；coredump/阶段计数可读 |
| FLT-12 | 恢复出厂 | `factory` 后断电/重启 | 设置清除；重新配对正常 |

### 10.12 自动化、回归与记录

#### 10.12.1 自动化

- **CDC 命令回归**：`tools/console_test.py` 用 `pyserial` 发送命令、断言 `OK/ERR/EVT`；覆盖命令表、非法参数、`status` 字段。
- **USB 描述符检查**：`tools/usbdesc_dump.sh` 保存 `lsusb -v`，用 Python 解析接口/端点/包长，和期望表对比。
- **音频播放**：Linux 用 `aplay`/`pw-play` 循环播放测试音；Windows 用 PowerShell/REAPER 脚本；记录 xrun。
- **构建回归**：每次提交跑 `idf.py build` + `idf.py size`；尺寸增长 >100 KB 报警。
- **硬件在环（可选）**：CI runner + USB 继电器 + 耳机电源控制，跑枚举/播放/重连冒烟。

#### 10.12.2 测试记录模板

| 字段 | 内容 |
|---|---|
| 用例 ID | USB-01 / AUD-02 / ... |
| 日期 | |
| 固件 | git hash + 构建号 |
| 主机 | 型号/OS/驱动 |
| 耳机 | 型号/固件/码流 |
| 结果 | PASS/FAIL/BLOCKED |
| 证据 | 日志路径、`lsusb -v`、抓包、录音 |
| 备注 | 复现步骤、已知问题编号 |

#### 10.12.3 回归集

- 每次提交：L1 单元 + 构建 + 尺寸。
- 每个里程碑：对应章节的全部用例 + 上一里程碑的冒烟。
- 每个 RC：完整 L3/L4 矩阵 + 8 h soak + 弱链路。

### 10.13 验收判定与放行

第一版放行必须同时满足：

1. 第 1 章的范围与验收要求全部通过。
2. USB-01–18 全部通过（USB-13 允许记录特定线材失败并给出规避）；AUD-01–12 全部通过；BT-01–12 全部通过；CODEC-01–11 全部通过；STR-01–18 全部通过。
3. 8 h soak 无死机、无看门狗、无内存泄漏；弱链路 -80 dBm 2 min 不断连。
4. 5 款耳机、Windows/Linux 主机矩阵通过；SBC 回退可靠。
5. CPU/内存/功耗/温升达标：AAC 单核 <60%、内部最大空闲块 >80 KB、峰值 <500 mA、外壳 <70°C。
6. 风险登记表无未关闭的 P1；许可证/认证项有明确状态。
7. 文档齐全：本方案、命令参考、NVS schema、测试报告、known issues、生产测试说明。

不满足任一项 → 不放行。允许“有条件放行”的只有 P2 级问题，且必须有书面规避和下一版本修复计划；P1 不允许带病发布。

---

## 11. 风险登记表

> 本章是第一版的风险台账，不是“风险清单作文”。每条风险都有概率、影响、触发条件、缓解动作、应急方案和责任人；每周复查，触发条件一旦出现就执行预案，不等到里程碑结束。  
> 评分：概率 P（1–5）× 影响 I（1–5）。P1 ≥16，P2 9–15，P3 ≤8。P1 风险未关闭不得发布。

### 11.1 评分口径

| 分值 | 概率 P | 影响 I |
|---:|---|---|
| 1 | <10% | 可忽略，不影响里程碑 |
| 2 | 10–30% | 轻微，局部返工 |
| 3 | 30–60% | 中等，里程碑延期 1–2 周或功能降级 |
| 4 | 60–85% | 严重，里程碑延期 >2 周或核心功能不可用 |
| 5 | >85% | 致命，产品不可行/无法发布/法律风险 |

### 11.2 风险总表（按优先级排序）

| ID | 风险 | P | I | 分数 | 优先级 | 触发条件 | 首要缓解 | 里程碑 |
|---|---|---:|---:|---:|---|---|---|---|
| R01 | USB HS 复合描述符/枚举失败 | 4 | 5 | 20 | P1 | Code 10/43、三接口缺一、只枚举 12M、播放中重新枚举 | 金丝雀 + 描述符评审 + Win/Linux 双测 + qualifier | M1 |
| R02 | BTstack S31 Classic 端口不成熟 | 4 | 5 | 20 | P1 | HCI 超时、inquiry 无结果、A2DP 打不开 | v1.8.3 固定 + 10 天门禁 + HCI dump + 最小示例 | M2/M3 |
| R03 | 控制器 flush/PB/200 ms 行为不符 | 4 | 4 | 16 | P1 | bit 54=0、0x0C27 失败、flush 后断链、PB 不生效 | 先读 feature、NVS 可调阈值、fallback 矩阵 | M2/M6 |
| R05 | S31 preview 生态/IDF 缺陷 | 4 | 4 | 16 | P1 | 构建失败、外设异常、USB/BT 驱动 bug、工具链问题 | 锁 IDF 版本、最小补丁、Espressif 支持、RP2350 兜底 | M0–M6 |
| R08 | BTstack 商业许可未安排 | 3 | 5 | 15 | P2 | 对外销售/分发前仍未签约 | 尽早联系 BlueKitchen；预算；Bluedroid 备选 | M2/M6 |
| R09 | AAC 专利许可未安排 | 3 | 5 | 15 | P2 | 对外销售前未签 Via LA/许可 | 法务评估；AAC 可后置/只发 SBC；预算 | M6 |
| R04 | AAC-LC RISC-V 实时性不足 | 3 | 4 | 12 | P2 | CPU >60%、P99 >12 ms、持续 underrun | 2 声道内存、-O2、降码率、esp_audio_codec 备选 | M4 |
| R06 | USB/BT 时钟漂移/缓冲欠载 | 3 | 4 | 12 | P2 | 周期性 xrun、音调漂移、slot 深度见底 | adaptive + slot 调参；async feedback 升级项 | M3/M6 |
| R11 | 模组预发布/供货 | 3 | 4 | 12 | P2 | 交期延长、参数变化、样机不足 | 小批样机、锁料号、WROOM-3U 备选 | M0/M6 |
| R16 | 工期延期 | 4 | 3 | 12 | P2 | 里程碑偏差 >30% | 20% buffer、并行 M1/M2、功能裁剪 | 全程 |
| R07 | PSRAM/DMA/缓存约束 | 3 | 3 | 9 | P2 | DMA 错误、枚举失败、PSRAM 分配失败 | DMA 只放内部 SRAM；slot 动态分配；heap_caps | M1/M3 |
| R10 | 电源/EMC/RF 干扰 | 3 | 3 | 9 | P2 | 峰值 >500 mA、brownout、RSSI 异常、距离不达标 | 供电余量、天线净空、屏蔽、实测 | M0/M6 |
| R12 | Windows UAC2 兼容性 | 3 | 3 | 9 | P2 | 无声、爆音、设备消失、Code 10 | 现有 RP2350 基线 + S31 重测 + qualifier | M1 |
| R14 | FDK 内存/栈溢出 | 3 | 3 | 9 | P2 | `aacEncOpen` 失败、栈高水位 <20%、OOM | 2 声道配置、按高水位把 BTstack 栈增至 24–32 KB、内部 SRAM | M4 |
| R18 | 耳机兼容性差异 | 3 | 3 | 9 | P2 | 某耳机不配对/不出声/回退失败 | 5 款矩阵、拒绝码日志、能力模板 | M6 |
| R20 | 迁移引入回归 | 3 | 3 | 9 | P2 | SBC/AAC 行为与 RP2350 不一致、计数器异常 | 逐文件迁移 + 回归集 + 对照测试 | M3–M6 |
| R17 | 认证延期（SIG/USB-IF/CE） | 2 | 4 | 8 | P3 | 测试排期长、整改 | 提前询价、模块认证复用、预留 6–8 周 | M6 |
| R13 | DWC2 ISO 调度/PTI 7-of-8 | 2 | 3 | 6 | P3 | 每 ms 包数 7/8 交替、周期性 underrun | bInterval=4 优先；PTI 开关对比；USB 分析仪 | M1 |
| R15 | NVS 磨损/掉电损坏 | 2 | 3 | 6 | P3 | 写失败、设置丢失、启动异常 | 防抖、双份/CRC、恢复出厂、寿命测试 | M5/M6 |
| R19 | 控制台/NVS 状态机缺陷 | 3 | 2 | 6 | P3 | 命令卡死、事件丢失、状态不一致 | 命令回归、队列化、主机未开串口丢弃 | M5 |

### 11.3 P1 风险详述

#### R01：USB HS 复合描述符/枚举失败

- **为什么是 P1**：USB 是产品唯一入口；三功能复合 + HS + Windows 枚举是第一版最大工作量。失败意味着产品不可用，且没有“软件绕过”的简单办法。
- **触发条件**：
  - Windows 设备管理器 Code 10/43/28；
  - `lsusb -t` 只看到 12M，或只看到部分接口；
  - 播放中设备消失/重新枚举；
  - `usbmon` 显示 7/8 交替、iso 包丢失。
- **缓解**：
  1. M0 先用 `usb_device_uac` 金丝雀证明 S31 HS/PHY/TinyUSB 通路；
  2. M1 用现有 UAC2 类 + 自拼复合描述符，描述符逐字段评审；
  3. 提供 Device Qualifier + Other Speed Configuration；
  4. Win10/11 + Ubuntu/Fedora 双测；
  5. 保留 USB 分析仪/`usbmon` 证据。
- **应急**：
  - 15 人日未解决 → G1 切 `usb_device_uac` 的 `AS_PART`（复用其 UAC2 回调/FIFO，自己拼 CDC/HID），预计 +1–2 周；
  - 仍不行 → 先 FS 12M 打通音频（48k/16/2ch 带宽够），HS 作为并行问题；但产品验收不能停在 FS；
  - 最后手段：缩减复合功能（先 UAC2+CDC，HID 后置），但不建议，因为 HID 是产品需求。
- **责任人/里程碑**：USB 负责人，M1；G1 决策。

#### R02：BTstack S31 Classic 端口不成熟

- **为什么是 P1**：BTstack v1.8.3 源码有 S31 分支，但没有公开实测；Classic 源码 gate、VHCI 同步发送、控制器模式都可能踩坑。失败会导致 A2DP 无法工作，且切换 Bluedroid 会丢失现有引擎。
- **触发条件**：
  - HCI Reset 超时/控制器初始化失败；
  - inquiry 无结果、配对失败；
  - AVDTP 信令打不开、SET_CONFIGURATION 失败；
  - VHCI 在 ACL 满时阻塞/丢包。
- **缓解**：
  1. 固定 v1.8.3，逐项检查 8.7.5 的 4 个端口缺口；
  2. 先跑最小 BTstack 示例（HCI + inquiry），再接 transport；
  3. HCI dump 全程可开；保存控制器返回的 feature/buffer；
  4. P2 设 10 个工作日门禁，不无限期投入。
- **应急**：
  - G2 切 Bluedroid/`esp_bt_audio`：A2DP/AVDTP 由 Bluedroid 接管，现有 `btstack_avdtp_source.c` 暂停；codec 复用但发送改 `esp_a2d_source_audio_data_send()`；flush/PB 只能用链路级 `L2CA_SetFlushTimeout()`；工期 +2–3 周，弱链路表现下降；
  - 若只是 VHCI 同步发送问题，可改 H4 UART 传输（S31 支持 HCI UART），但增加引脚/波特率/流控工作；
  - 最后手段：RP2350 + CYW43439 双芯片兜底（不作为产品路线）。
- **责任人/里程碑**：蓝牙负责人，M2；G2 决策。

#### R03：控制器 flush/PB/200 ms 行为不符

- **为什么是 P1**：现有产品的核心 QoS 是“弱链路短暂空洞但不断连”，依赖 bit 54、PB=0b10、自动冲刷、Enhanced Flush。S31 控制器行为未知；如果不支持，弱链路体验会明显下降。
- **触发条件**：
  - `HCI_Read_Local_Supported_Features` bit 54=0；
  - `HCI_Read_Automatic_Flush_Timeout` 失败/回读 0；
  - flush 事件后 ACL 断开；
  - PB 标记不生效或信令被误冲刷。
- **缓解**：
  1. M2 先读 feature/buffer，不假设；
  2. 200 ms 放 NVS，可调；
  3. 按 10.8.2 做专项测试；
  4. 保留 HCI dump 与计数器。
- **应急**（按第 7.7.3 的 fallback 矩阵）：
  - 自动冲刷命令不支持 → timeout=0，所有包 PB=0b00，靠队列丢弃 + AVDTP 恢复；
  - bit 54 不支持 → 关闭自动冲刷，只用 Enhanced Flush（若支持）；
  - Enhanced Flush 不支持 → 尽量不手动 flush，加大队列/降码率/提前丢帧；
  - 200 ms 太激进 → 300–500 ms，或按队列深度动态启用；
  - VHCI 同步丢包 → H4 UART 或发送队列/流控。
- **责任人/里程碑**：蓝牙/固件负责人，M2 初测，M6 标定。

#### R05：S31 preview 生态/IDF 缺陷

- **为什么是 P1**：S31 数据手册仍是 Pre-release，IDF v6.1 是 preview target；USB/BT 驱动、Kconfig、工具链都可能变。一个底层 bug 就能阻塞全项目。
- **触发条件**：
  - `set-target`/构建失败且无 workaround；
  - USB HS/PSRAM/BT 控制器行为与文档不符；
  - IDF 升级引入回归；
  - 工具链/调试器不支持。
- **缓解**：
  1. 锁定 IDF v6.1.x 具体 tag + 工具链版本；
  2. 最小补丁，不深度改 IDF；
  3. 记录每个 workaround 与上游 issue；
  4. 保留 RP2350 技术兜底（不作为产品路线）；
  5. 认证/供货前确认芯片正式状态。
- **应急**：
  - 回退 IDF 小版本/commit；
  - 用 Espressif 官方示例绕过问题模块；
  - 关键阻塞无法解决 → 项目延期到 S31 正式支持，或切 RP2350 双芯片方案（产品定义需重谈）。
- **责任人/里程碑**：项目负责人，全程。

### 11.4 P2 风险详述（重点）

#### R08：BTstack 商业许可

- **触发**：对外销售/分发前未与 BlueKitchen 签约。
- **缓解**：M2 前联系 `contact@bluekitchen-gmbh.com`，确认许可范围、版本、binary 分发、支持条款；预算单列。
- **应急**：切 Bluedroid/`esp_bt_audio`（Apache 系许可），代价见 R02；或第一版只做自用/开源非商业。
- **注意**：BTstack LICENSE 第 4 条明确“不得用于商业目的或金钱收益”；开源仓库的 GPL 链接例外不能替代商业许可。

#### R09：AAC 专利许可

- **触发**：对外销售含 AAC-LC 编码功能的产品。
- **缓解**：法务在 M4 前评估 Via LA AAC 专利池/单独许可；预算按出货量；产品页不虚假宣传“免专利”。
- **应急**：第一版只发 SBC（SBC 专利已过期，但 A2DP profile 仍需蓝牙认证）；AAC 作为后续版本/可选固件，但不能靠“可选”规避专利。
- **注意**：FDK 许可证与 `esp_audio_codec` 都不授予 AAC 专利许可；换编码器不解决专利。

#### R04：AAC-LC RISC-V 实时性

- **触发**：AAC 192 kbps 单核 >60%、P99 >12 ms、持续 underrun。
- **缓解**：2 声道内存配置、`-O2`、FDK 编码器子集、slot 深度调参、必要时拆编码任务到另一核。
- **应急**：降 128 kbps；换 `esp_audio_codec`；只发 SBC，AAC 后置。不要为了 AAC 牺牲 SBC 稳定性。

#### R06：USB/BT 时钟漂移/缓冲欠载

- **触发**：周期性 xrun、音调漂移、slot 深度周期性见底/溢出。
- **缓解**：adaptive 基线 + slot 深度调参；主机侧固定 48 kHz；记录 2 h 漂移；必要时升级 async feedback（4 B 反馈端点，FIFO count 方法）。
- **应急**：增大 slot 缓冲（增加延迟）；主机侧用独占模式；最后才考虑重采样/丢插样本。

#### R11：模组预发布/供货

- **触发**：交期 >8 周、参数变更、样机不足。
- **缓解**：M0 锁定 N16R16V 料号；小批样机；WROOM-3U（外置天线）备选；关键认证用同芯片。
- **应急**：调整硬件版本；天线/外壳重做；项目排期顺延。

#### R16：工期延期

- **触发**：任一里程碑实际 >估算 30%。
- **缓解**：20% buffer；M1/M2 可并行；M4 的 FDK 构建提前；M5 控制台可与 M4 并行。
- **应急**：裁功能（HID 后置、LED 后置、控制台命令缩减）；不裁 USB/蓝牙/音频主链路。

#### 其余 P2（简表）

| ID | 缓解 | 应急 |
|---|---|---|
| R07 PSRAM/DMA | DMA/热数据内部 SRAM；slot 动态分配；heap_caps 检查 | 减 slot/日志；PSRAM 只放非实时数据 |
| R10 电源/EMC/RF | 500 mA 余量、天线净空、ESD、屏蔽、实测 | 改板/加屏蔽/降发射功率（需重测距离） |
| R12 Windows UAC2 | 现有基线 + qualifier + 双测 | 换 bInterval/端点布局；必要时 UAC1 后置方案 |
| R14 FDK 内存/栈 | 2 声道、按高水位把 BTstack 栈增至 24–32 KB、内部 SRAM、峰值监控 | 降码率/裁 FDK/换 esp_audio_codec |
| R18 耳机兼容 | 5 款矩阵、拒绝码日志、能力模板 | 记录不支持型号；SBC 回退；固件规避 |
| R20 迁移回归 | 逐文件迁移、回归集、RP2350 对照 | 回滚单个文件；以 RP2350 行为为基准 |

### 11.5 P3 风险

| ID | 风险 | 缓解 | 应急 |
|---|---|---|---|
| R13 | DWC2 ISO 调度 7/8 交替 | 优先 bInterval=4；PTI 开关对比；USB 分析仪 | 改 bInterval/端点；查 TinyUSB DWC2 issue |
| R15 | NVS 磨损/掉电 | 防抖、CRC/双份、寿命测试 | 恢复默认；换 NVS 分区大小；只读降级 |
| R17 | 认证延期 | 提前询价、模块认证复用、预留 6–8 周 | 先自用/技术样机；销售前补认证 |
| R19 | 控制台/NVS 状态机 | 命令回归、队列化、超时 | 重启恢复；最小命令集 |

### 11.6 风险触发与应对流程

1. **每周复查**：更新 P/I/分数；新增风险；关闭已缓解项。
2. **触发即记录**：谁在什么测试/日志中看到什么现象；附证据（日志、抓包、`lsusb`）。
3. **P1 触发**：24 h 内开短会，决定“继续/绕行/切换”；记录决策与截止时间。
4. **P2 触发**：里程碑内处理；影响里程碑则升级 P1。
5. **决策门联动**：G1/G2/G3/G4 的切换条件与本章 R01/R02/R03/R04 一致；不允许“再试一周”无限循环。
6. **关闭标准**：触发条件不再出现，且有回归用例覆盖；仅“感觉好了”不算关闭。

### 11.7 已移出第一版的风险

以下风险因范围裁剪不再跟踪（保留在后续版本清单）：

- 96 kHz/24 bit/32 bit 高采样率通路、192 kHz；
- 采样率/位深握手与重新枚举 UX；
- LDAC 990 kbps 编码余量与 Sony 认证；
- AAC-ELD、LHDC V5、aptX 的编码器/许可；
- Wi-Fi 与经典蓝牙共存、Wi-Fi/AI 负载；
- 双芯片（P4+S31）时钟/缓冲、P4 网络开销、SDIO 槽位；
- 屏幕/触摸/LVGL、SD 卡/文件系统、本地音乐解码；
- I2S 输入/DAC/耳放、纯 UART 形态、手机中继、AACP、WebHID/WebUSB、授权/license；
- HFP 通话音频、多点连接、8 台同时连接。

这些不是“没有风险”，而是“第一版不承诺”；如果后续版本恢复，需要重新评估并加入本表。

### 11.8 风险与里程碑映射

| 里程碑 | 重点关闭/降级 | 必须回答的问题 |
|---|---|---|
| M0 | R05、R11、R10（初测） | 板子/USB HS/PSRAM 是否可用？ |
| M1 | R01、R12、R13、R07 | 三功能复合是否枚举？30 min 是否稳定？ |
| M2 | R02、R03（初测）、R08 | HCI/配对是否通？bit 54/0x0C27 是什么？ |
| M3 | R02（A2DP）、R06、R20 | SBC 30 min 是否稳定？重连是否正常？ |
| M4 | R04、R14、R09（评估） | AAC 是否实时？回退是否可靠？ |
| M5 | R19、R15 | 控制台/NVS 是否完整？掉电是否丢设置？ |
| M6 | R03（标定）、R06、R10、R18、R17 | 弱链路/长跑/矩阵/认证是否过？ |

发布前必须满足：P1 全部关闭或有书面降级决策；P2 有明确状态（已关闭/已接受/已排期）；P3 记录在 known issues。

---

## 12. 许可证与认证

> 本章不是法律意见，而是工程侧的合规清单。所有条款以许可证原文、合同和官方报价为准；对外销售前必须由法务/合规确认。  
> 第一版同时涉及四类义务：**开源许可证（GPL/ MIT/ Apache）**、**商业软件许可（BTstack）**、**专利许可（AAC 等）**、**行业认证（Bluetooth SIG / USB-IF / FCC / CE）**。四类互相独立，签了其中一类不等于覆盖另一类。

### 12.1 许可证基线

本工程沿用上游 USBPods 的许可证：

- **GPL-3.0-only**，附 **GNU GPL v3 第 7 条链接例外**；
- 链接例外允许把本程序与若干 GPL 不兼容的第三方组件组合分发，前提是遵守这些组件自身的许可；
- 例外目前列出的组件（见 `docs/09-贡献与许可证.md`）：
  - Raspberry Pi Pico SDK（BSD-3-Clause）；
  - BlueKitchen BTstack；
  - Fraunhofer FDK AAC Codec Library for Android；
  - Sony libldac（Apache-2.0）；
  - LHDC V5 编码器 crate（Apache-2.0）；
  - TinyUSB（MIT）及 Rust `core`/`compiler-builtins`。

S31 第一版的变化：

1. **不再链接 Pico SDK**，改为 ESP-IDF（Apache-2.0）与 `espressif/tinyusb`；
2. 新增 **ESP-IDF、FreeRTOS、NVS、esp_timer、ESP USB/DWC2 驱动**等 Espressif 组件；
3. 可能新增 **`esp_audio_codec`**（如果 FDK 不达标）；
4. 仍链接 **BTstack、FDK-AAC、TinyUSB**。

需要法务确认的两点：

- 现有链接例外文本是否覆盖“ESP-IDF 及其二进制控制器库”（Apache-2.0 与 GPLv3 兼容，通常不是问题，但例外文本最好更新）；
- 若引入 `esp_audio_codec`，其许可证（以组件 `LICENSE`/`NOTICE` 为准）是否与 GPLv3 兼容；不兼容则要加入例外清单，或改用兼容组件。

> 当前工作副本根目录的 `LICENSE.txt`、`LICENSE-EXCEPTIONS.md`、`CONTRIBUTING.md` 已按整理要求删除。**分发源码或二进制前必须先从上游恢复这三个文件**，或随分发物提供完整许可证文本；删除不影响许可证效力，但会让合规材料不完整。

### 12.2 第三方组件清单

| 组件 | 版本 | 许可证 | V1 | 主要义务/风险 |
|---|---|---|---|---|
| USBPods 固件（本仓库） | — | GPL-3.0-only + §7 链接例外 | 是 | 提供完整对应源码、构建脚本、许可证文本；不得加额外限制 |
| BlueKitchen BTstack | v1.8.3 | BlueKitchen 自定义许可（BSD 式 + 第 4 条非商业限制） | 是 | 商业用途需单独许可；保留版权/免责声明；GPL 兼容性由链接例外覆盖 |
| Fraunhofer FDK AAC | 2.0.3 | FDK AAC Codec Library 许可 | 是 | 保留完整许可文本；二进制分发需提供源码；修改版必须改名；**不授予专利许可** |
| ESP-IDF | v6.1.x | Apache-2.0（部分组件另有许可） | 是 | 保留 NOTICE/LICENSE；二进制控制器库按 Espressif 条款 |
| FreeRTOS | IDF 内置 | MIT | 是 | 保留版权声明 |
| `espressif/tinyusb` | 与 IDF 锁定 | MIT（TinyUSB） | 是 | 保留版权/许可 |
| `usb_device_uac` | v1.3.2 | Apache-2.0 | 仅参考/金丝雀 | 若复制代码/描述符，保留 NOTICE；不作为产品依赖 |
| `esp_audio_codec` | 待定 | 以组件 LICENSE 为准（含 VisualOn AAC 等条款） | 备选 | 需法务确认 GPL 兼容性与 AAC 专利；不豁免专利 |
| SBC 编码器 | BTstack 内置 | BTstack 许可 | 是 | SBC 核心专利普遍认为已过期，但需法务确认；A2DP profile 仍需蓝牙认证 |
| Sony libldac / ldacBT | — | Apache-2.0 | 否 | 后续 LDAC 需 Sony 许可/认证，Apache 许可不等于 LDAC 授权 |
| LHDC V5 crate | — | Apache-2.0 | 否 | 后续 LHDC 需 Savitech 许可/认证 |
| Rust `core`/`compiler-builtins` | — | Apache-2.0/MIT | 否（V1 无 Rust） | 后续 LHDC 时保留声明 |
| CMake/Ninja/Python 工具 | 构建期 | 各自开源许可 | 构建期 | 不随固件分发，通常无额外义务 |

**Espressif SDK/控制器库的补充说明：**

- ESP-IDF 主体是 Apache-2.0；`components/bt` 里的 `libbredr_app.a`、`libbtdm_common.a` 等控制器库是 Espressif 以二进制形式提供的，随 IDF 分发。
- 义务：保留 `LICENSE`/`NOTICE`；不要把控制器库单独拆出来再分发；不要 reverse engineering（除非当地法律允许）；固件中作为整体使用通常没有问题。
- `espressif/tinyusb`、`esp_audio_codec`、`usb_device_uac` 等组件各自有 `LICENSE`/`NOTICE`，以组件包为准；不要用“ESP-IDF 是 Apache-2.0”推断所有 Espressif 组件都是同一许可。

### 12.3 GPL-3.0 与链接例外的合规

#### 12.3.1 分发源码时

必须提供：

1. 完整的对应源码（本工程 + 修改过的第三方源码，如 FDK 修改版）；
2. 构建/安装脚本（`CMakeLists.txt`、`sdkconfig.defaults`、`partitions.csv`、BTstack patch、工具链版本）；
3. `LICENSE.txt`（GPLv3 正文）与 `LICENSE-EXCEPTIONS.md`（第 7 条附加许可）；
4. 第三方许可/NOTICE（BTstack、FDK、TinyUSB、ESP-IDF 等）；
5. 修改说明（哪些文件被改、日期）。

#### 12.3.2 分发二进制时

GPLv3 §6 的三种方式任选其一：

- 随二进制附带完整源码；
- 附带书面报价，承诺 3 年内提供源码（成本不超过实际分发成本）；
- 通过同一服务器提供对应源码（仅适用于从该服务器下载的情形）。

**不要**只给一个 GitHub 链接就认为合规；如果二进制是从其他渠道分发（展会、电商、客户），要确保源码获取方式随附。

#### 12.3.3 安装信息（Anti-Tivoization）

GPLv3 对“User Product”要求提供安装信息，使用户能安装修改后的 GPL 代码。对 USB dongle：

- 如果产品是面向消费者的“User Product”，需要提供固件烧录/恢复方法（USB DFU、esptool、调试口），不能只允许签名固件；
- 如果产品是开发板/工程样机，按合同/评估协议处理；
- 第一版建议：保留 USB-Serial-JTAG 测试点 + 文档化 `idf.py flash`/esptool 流程，作为安装信息的一部分。

#### 12.3.4 链接例外的边界

- 例外只覆盖列出的组件；**新增第三方组件不会自动被覆盖**。
- 如果 S31 版本新增 `esp_audio_codec` 或其他 GPL 不兼容库，需要：
  1. 确认其许可证与 GPLv3 兼容；或
  2. 更新 `LICENSE-EXCEPTIONS.md`，把该组件加入清单（只有著作权人有权这样做）；或
  3. 改用兼容组件/隔离进程（对单芯片固件通常不可行）。
- 例外不改变第三方组件自身的义务：BTstack 商业许可、FDK 许可、AAC 专利仍然独立。

### 12.4 BTstack 许可

BTstack LICENSE 的关键条款：

- 允许源码/二进制再分发，保留版权、免责声明；
- **第 4 条：任何再分发、使用或修改必须仅出于个人利益，不得用于商业目的或金钱收益**；
- 商业许可联系 `contact@bluekitchen-gmbh.com`。

对第一版的影响：

1. **自用/开源非商业**：可按 BTstack 许可使用，保留 `LICENSE.txt`；但不能销售硬件/固件或从中获利。
2. **对外销售**（包括卖 dongle、卖固件、付费支持）：必须购买 BlueKitchen 商业许可；许可范围要覆盖：
   - 产品数量/版本；
   - 二进制分发；
   - 是否允许修改；
   - 支持/升级期限；
   - 是否包含 source code escrow（可选）。
3. **GPL 兼容性**：BTstack 许可与 GPLv3 不兼容；现有链接例外是分发的前提。商业许可协议可能改变这一点，需法务确认。
4. **替代路线**：Bluedroid/`esp_bt_audio` 是 Apache 系许可，无 BTstack 商业许可问题；但会失去现有 A2DP 引擎与 per-CID flush/PB，代价见第 11 章 R02。

建议：**M2 前**联系 BlueKitchen，拿到报价与协议模板；不要等到 M6 才发现许可没安排。若第一版只做内部验证，可在 M6 前完成签约即可，但要在风险表里保持 P2。

### 12.5 AAC-LC 专利与 FDK / esp_audio_codec

#### 12.5.1 两个独立的许可

| 许可 | 覆盖 | 获取方式 | 是否由 FDK/ esp_audio_codec 覆盖 |
|---|---|---|---|
| 著作权许可（FDK License） | 复制、修改、分发 FDK 源码/二进制 | 随源码，保留 NOTICE | 是（仅著作权） |
| 专利许可（AAC Patent Pool） | 实施 AAC 编码/解码专利 | Via LA（原 MPEG LA）或专利持有人 | **否** |

FDK NOTICE 原文明确：

- “NO EXPRESS OR IMPLIED LICENSES TO ANY PATENT CLAIMS... ARE GRANTED BY THIS SOFTWARE LICENSE”；
- 专利许可可通过 Via Licensing 或各专利持有人获取；
- 只能用于“有相应专利许可授权”的用途。

`esp_audio_codec` 同理：组件许可证（Apache/VisualOn 等）是著作权许可，**不包含 AAC 专利许可**。换编码器不解决专利问题。

#### 12.5.2 第一版的选择

- 如果第一版**只自用/开源非商业**：仍需注意专利法；实际执法风险低，但不应在宣传中声称“免专利”。
- 如果**对外销售**：在出货前签 AAC 专利许可；按产品数量/地区/是否编码/解码计费；可能有年度最低许可费。
- 如果**不想签 AAC**：第一版只发 SBC（SBC 核心专利过期，但 A2DP/AVRCP 仍需蓝牙认证）；AAC 作为后续版本，不能通过“固件可选”规避专利。
- AAC-LC 以外（HE-AAC、AAC-ELD）有额外专利/许可；V1 不做。

#### 12.5.3 FDK 的额外义务

- 保留完整 FDK 许可文本（源码/二进制文档）；
- 二进制分发时提供 FDK 源码（含修改）；
- 修改版必须显著标注，并把名称改为 “Third-Party Modified Version of the Fraunhofer FDK AAC Codec Library for Android”；
- 不得对 FDK 收取著作权许可费；
- 不得用 Fraunhofer 名义背书。

### 12.6 蓝牙 SIG 认证

#### 12.6.1 是否需要

只要产品使用 Bluetooth 技术并对外销售/宣传，就需要 Bluetooth SIG 的 End Product Qualification 与 Declaration ID（DID）。使用 Espressif 已认证的控制器/模组可以**减少**测试，但不能替代 End Product Listing。

#### 12.6.2 第一版涉及的范围

- Controller：S31 内置 BR/EDR（Espressif 模组/芯片认证可复用）；
- Host stack：BTstack（或 Bluedroid）；
- Profiles：A2DP Source、AVRCP Target/Controller；
- 可能还有 SDP、L2CAP、GAP 等基础协议。

#### 12.6.3 流程与时间

1. 成为 Bluetooth SIG Adopter/Associate 会员（年费按公司规模）；
2. 选择已认证的 Controller/Profile 子系统，做 End Product 组合测试；
3. 在 SIG 测试实验室（或认可实验室）跑 profile 测试用例；
4. 提交 Declaration，获得 DID；
5. 使用 Bluetooth 商标/Logo（需符合品牌指南）。

时间：材料齐全后约 **4–8 周**；如果 profile 测试失败/整改，可能 8–12 周。

费用（量级，需询价）：

- SIG 会员年费：按公司营收档位；
- DID：每个产品型号；
- 测试费：按 profile/实验室；
- 合计通常**数千到数万美元**，不含整改。

#### 12.6.4 常见坑

- 用开发板/模组认证不等于 End Product 认证；
- 产品名/型号与 DID 必须一致；
- 固件升级改变蓝牙行为（新增 codec/profile）可能需要重新声明；
- 不能只测“能连耳机”，要按 SIG 测试计划覆盖 A2DP/AVRCP 用例。

### 12.7 USB-IF 与 VID/PID

#### 12.7.1 VID/PID

- **原型**：可使用 Espressif 的 VID/PID 做开发验证，但需遵守 Espressif 的使用条款；不能用于量产销售。
- **量产**：向 USB-IF 申请自有 VID（一次性费用，量级约 6,000 美元，以官网为准），或使用有授权的方案商 VID/PID。
- PID 由 VID 持有人分配；同一 VID 下不同产品用不同 PID。
- 产品描述符中的 `idVendor/idProduct`、字符串、`bcdDevice` 要与申请一致。

#### 12.7.2 USB 合规

- USB 2.0 High-Speed 设备；如果使用 USB Logo/声称合规，需通过 USB-IF 合规测试（电气、互操作、描述符）。
- UAC2 是标准类，不需要自定义驱动；但要验证 Windows/Linux 的类驱动兼容性。
- CDC ACM 使用系统 `usbser.sys`/`cdc_acm`；HID 使用系统类驱动。
- USB-C 版本还要考虑 CC 电阻、电流能力、USB PD（V1 不做 PD）。
- ESD/浪涌：USB 接口按 IEC 61000-4-2 做接触/空气放电；VBUS 加保险/TVS。

费用/时间：

- VID：约 6,000 美元（一次性，以 USB-IF 为准）；
- 合规测试：约 3,000–10,000 美元/次；
- 时间：2–6 周，整改另计。

#### 12.7.3 与 UAC1 的关系

V1 只做 UAC2，目标 Windows 10 1703+/11 与 Linux；不需要 UAC1 的 USB-IF 声明。若后续加 UAC1，描述符/测试矩阵要扩展。

### 12.8 无线电、EMC 与安全认证

#### 12.8.1 模块认证复用

ESP32-S31-WROOM-3 是模组形态，Espressif 通常提供 FCC/CE/SRRC 等模组认证。复用条件：

- 使用模组原厂天线/匹配电路，或按 Espressif 的布局指南做外置天线；
- 不改 RF 部分（PA/LNA/滤波器/天线）；
- 产品标签/说明书按模组认证要求标注；
- 整机仍可能需要 EMC/安全测试。

#### 12.8.2 地区

| 地区 | 认证 | 说明 |
|---|---|---|
| 美国 | FCC Part 15C（Bluetooth）、Part 15B（无意辐射） | 模组认证可复用；整机做验证/DoC |
| 欧盟 | CE RED（2014/53/EU）、EMC、安全 | 需要 EU 代表、技术文件、DoC |
| 中国 | SRRC（无线电型号核准）、CCC（视产品类别） | 蓝牙模块通常需 SRRC；整机按海关/电商要求 |
| 日本 | TELEC/MIC | 若销售 |
| 其他 | 按当地法规 | 加拿大 ISED、澳洲 RCM 等 |

费用（量级）：

- FCC：3,000–10,000 美元；
- CE RED：5,000–15,000 欧元；
- SRRC：数万元人民币；
- 合计常见 **1–3 万美元/地区**，模块认证可降低。

#### 12.8.3 EMC/射频设计检查

- USB 480 MHz 谐波落在 2.4 GHz 附近，可能干扰蓝牙接收；
- PSRAM 250 MHz DDR 也有谐波；
- 天线远离 USB 走线、PSRAM、电源电感；
- USB 差分对 90 Ω、ESD、共模扼流（必要时）；
- 外壳金属/屏蔽会影响天线；先做 RF 测试再定外壳。

#### 12.8.4 安全与其它

- USB 5V 输入：过流/短路/ESD 保护；避免外壳可触及带电部分；
- 电池：V1 无电池；
- 隐私：无麦克风/无 Wi-Fi/无云，不收集用户数据；
- 出口管制：蓝牙加密属于大众市场豁免的常见情形，但出货国家/地区需按公司合规流程确认。

### 12.9 后续 codec 的许可（不在 V1）

| Codec | 许可/认证 | 说明 |
|---|---|---|
| LDAC | Sony 许可 + LDAC 认证 | Apache-2.0 的 libldac 只是实现，不授予 LDAC 商标/认证；需 Sony 协议、测试、Logo |
| LHDC V5 | Savitech 许可 + 认证 | 同上；Rust 实现是 Apache-2.0，不等于 LHDC 授权 |
| AAC-ELD | AAC 专利池 + Apple 相关协议 | Apple 的 A2DP vendor codec 需要按 Apple 规范实现；专利许可独立 |
| aptX / aptX HD | Qualcomm 许可 | 需 Qualcomm 协议/芯片/认证；V1 不做 |
| LE Audio/LC3 | Bluetooth SIG 规范 + 专利池 | 与 Classic 不同，V1 不做 |

结论：**codec 注册表留扩展点，不等于许可证就绪**。每加一个 codec，都要单独走“实现许可 + 专利许可 + 蓝牙认证 + 商标”四件事。

### 12.10 认证预算与时间表（量级）

| 项目 | 时间 | 预算（量级） | 备注 |
|---|---|---|---|
| BTstack 商业许可 | 2–6 周 | 询价/NDA | 按产品/数量/支持范围 |
| AAC 专利许可 | 4–8 周 | 按出货量 + 年度最低 | Via LA/专利持有人 |
| Bluetooth SIG 会员 + DID + 测试 | 4–8 周 | 数千–数万美元 | End Product，非模组认证 |
| USB-IF VID | 1–2 周 | 约 6,000 美元 | 一次性 |
| USB 合规测试 | 2–6 周 | 3,000–10,000 美元 | 含整改另计 |
| FCC | 2–4 周 | 3,000–10,000 美元 | 模块认证可复用 |
| CE RED | 4–8 周 | 5,000–15,000 欧元 | 需 EU 代表/技术文件 |
| SRRC（中国） | 4–8 周 | 数万元人民币 | 按当地要求 |
| 法务/合规评审 | 2–4 周 | 5,000–15,000 美元 | GPL/例外/商业许可 |

总计：**约 2–6 万美元 + 按出货量的专利/许可费**（不含 BTstack 商业许可的具体报价）。认证工作应在 M5 启动，M6 完成；不要等 RC 固件才询价。

### 12.11 发布前检查清单

**许可证/开源**

- [ ] 根目录恢复 `LICENSE.txt`、`LICENSE-EXCEPTIONS.md`、`CONTRIBUTING.md`；
- [ ] 源码包包含：本工程源码、FDK 源码/修改、BTstack patch、构建脚本、`sdkconfig.defaults`、分区表；
- [ ] 二进制随附源码或 3 年书面报价；
- [ ] 第三方 NOTICE/LICENSE 全部打包（BTstack、FDK、TinyUSB、ESP-IDF、FreeRTOS）；
- [ ] 修改过的 FDK 已改名并标注修改日期；
- [ ] 链接例外清单与实际链接组件一致（新增组件已评估/加入）；
- [ ] 提供安装信息（烧录/恢复方法），满足 GPLv3 对 User Product 的要求；
- [ ] SBOM（组件/版本/许可证）归档。

**商业许可/专利**

- [ ] BTstack 商业许可已签（若对外销售）；
- [ ] AAC-LC 专利许可已签（若包含 AAC）；
- [ ] 若只发 SBC，确认 SBC 专利状态与 A2DP 认证；
- [ ] LDAC/LHDC/AAC-ELD/aptX 未包含在 V1（或已单独许可）。

**行业认证**

- [ ] Bluetooth SIG End Product Declaration/DID；
- [ ] A2DP/AVRCP profile 测试通过；
- [ ] USB-IF VID/PID 分配；USB 2.0/UAC2 合规测试；
- [ ] FCC/CE/SRRC 等目标地区认证；
- [ ] 标签/说明书/Logo 使用符合规范；
- [ ] 模块认证复用条件满足（天线/布局/标签）。

**产品/文档**

- [ ] 用户手册说明：无麦克风、无 Wi-Fi、USB 声卡用途、配对步骤；
- [ ] 固件版本/恢复出厂/升级说明；
- [ ] 隐私说明（不收集数据）；
- [ ] 保修/免责声明（与第三方许可的免责一致）。

> 最后提醒：**技术方案通过 ≠ 可以销售**。第一版最容易漏的是 BTstack 商业许可和 AAC 专利；这两项都在 M6 之前启动，不要等到量产才发现。

---

## 附录 A：参考资料

### Espressif 官方

1. ESP32-S31 Series Datasheet（Pre-release v0.6）  
   <https://documentation.espressif.com/esp32-s31_datasheet_en.pdf>
2. ESP32-S31-WROOM-3 / WROOM-3U Datasheet（Pre-release v0.7）  
   <https://espressif.com/documentation/esp32-s31-wroom-3_wroom-3u_datasheet_en.pdf>
3. ESP32-S31 产品页  
   <https://www.espressif.com/en/products/socs/esp32-s31>
4. ESP32-S31 status（preview / Classic 限制）  
   <https://developer.espressif.com/hardware/esp32s31/>
5. ESP-IDF v6.1.1 ESP32-S31 文档  
   <https://docs.espressif.com/projects/esp-idf/zh_CN/v6.1.1/esp32s31/>
6. ESP-IDF 提交：Add initial support of Bluetooth Classic on ESP32-S31  
   <https://github.com/espressif/esp-idf/commit/11268d8bfb9d3bc1af0ce90623715e1424049898>
7. ESP-IDF A2DP Source 示例（S31 支持）  
   <https://github.com/espressif/esp-idf/blob/master/examples/bluetooth/bluedroid/classic_bt/a2dp_source/README.md>
8. ESP-IDF A2DP Source AAC 示例（S31 支持）  
   <https://github.com/espressif/esp-idf/blob/master/examples/bluetooth/bluedroid/classic_bt/a2dp_source_aac/README.md>
9. ESP-IDF HFP AG 示例（S31 只支持 HCI 音频路径）  
   <https://github.com/espressif/esp-idf/blob/master/examples/bluetooth/bluedroid/classic_bt/hfp_ag/README.md>
10. ESP-IDF `esp_a2dp_api.h`（encoded source / vendor codec ops）  
    <https://github.com/espressif/esp-idf/blob/master/components/bt/host/bluedroid/api/include/api/esp_a2dp_api.h>
11. ESP-IDF Bluedroid `l2c_api.h`（`L2CA_SetFlushTimeout`）  
    <https://github.com/espressif/esp-idf/blob/master/components/bt/host/bluedroid/stack/include/stack/l2c_api.h>
12. ESP-USB ESP32-S31 USB Device 文档  
    <https://docs.espressif.com/projects/esp-usb/en/latest/esp32s31/usb_device.html>
13. ESP-IDF `porting_btdm/Kconfig.in`（`BT_CTRL_*` 派生关系）  
    <https://github.com/espressif/esp-idf/blob/master/components/bt/porting_btdm/Kconfig.in>
14. ESP-IDF `btdm_common/Kconfig.in`（`BTDM_CTRL_MODE_*` 用户选择）  
    <https://github.com/espressif/esp-idf/blob/master/components/bt/porting_btdm/controller/btdm_common/Kconfig.in>

### Espressif 组件

15. `esp_bt_audio` 组件（v1.2.0）  
    <https://components.espressif.com/components/espressif/esp_bt_audio>
16. `esp_bt_audio` S31 Classic sdkconfig  
    <https://github.com/espressif/esp-gmf/blob/master/packages/esp_bt_audio/examples/bt_audio/sdkconfig.defaults.esp32s31.classic>
17. `esp_bt_audio` A2DP Source 实现  
    <https://github.com/espressif/esp-gmf/blob/master/packages/esp_bt_audio/src/classic/profiles/bt_audio_a2dp_src.c>
18. `usb_device_uac` 组件（v1.3.2）  
    <https://components.espressif.com/components/espressif/usb_device_uac>
19. `usb_device_uac` 源码  
    <https://github.com/espressif/esp-iot-solution/tree/master/components/usb/usb_device_uac>
20. `esp_audio_codec` 组件（AAC-LC 编码、S31 支持、性能数据）  
    <https://components.espressif.com/components/espressif/esp_audio_codec>
21. `esp_tinyusb` `tusb_config.h`（无 audio class 映射）  
    <https://github.com/espressif/esp-usb/blob/master/device/esp_tinyusb/include/tusb_config.h>

### BlueKitchen BTstack

22. BTstack README（Supported Chipsets：ESP32/ESP32-S31）  
    <https://github.com/bluekitchen/btstack/blob/master/README.md>
23. BTstack CHANGELOG（v1.8.3 / S31 / IDF v6）  
    <https://github.com/bluekitchen/btstack/blob/master/CHANGELOG.md>
24. BTstack ESP32 port  
    <https://github.com/bluekitchen/btstack/tree/master/port/esp32>
25. BTstack ESP32 port `btstack_config.h`（S31 双模）  
    <https://github.com/bluekitchen/btstack/blob/master/port/esp32/components/btstack_config/include/btstack_config.h>
26. BTstack ESP32 VHCI 传输  
    <https://github.com/bluekitchen/btstack/blob/master/port/esp32/components/btstack/hci_transport_esp32_vhci.c>
27. BTstack ESP32 port CMakeLists（Classic gate）  
    <https://github.com/bluekitchen/btstack/blob/master/port/esp32/components/btstack/CMakeLists.txt>
28. BTstack `gap.h`（`gap_enable_link_watchdog`）  
    <https://github.com/bluekitchen/btstack/blob/master/src/gap.h>
29. BTstack `hci.c`（flush 事件断链）  
    <https://github.com/bluekitchen/btstack/blob/master/src/hci.c>
30. BTstack `l2cap.c`（PB 标志逻辑）  
    <https://github.com/bluekitchen/btstack/blob/master/src/l2cap.c>
31. BTstack LICENSE（非商业免费，商业需许可）  
    <https://github.com/bluekitchen/btstack/blob/master/LICENSE>

### TinyUSB

32. TinyUSB 提交：Add ESP32-S31 as a supported MCU  
    <https://github.com/hathach/tinyusb/commit/776f613dbf9ebb14e7dab6529db96a273157a943>
33. TinyUSB 仓库  
    <https://github.com/hathach/tinyusb>

### 本仓库文档与代码

34. [04 源码分层与数据流](04-源码分层与数据流.md)
35. [05 SDK 补丁详解](05-SDK补丁详解.md)
36. [07 Apple AAC-ELD 协议](07-Apple-AAC-ELD协议.md)
37. [09 贡献与许可证](09-贡献与许可证.md)
38. `src/btstack/btstack_avdtp_source.c`、`src/btstack/btstack_hci.c`
39. `src/btstack/codec/codec_sbc.c`、`codec_aac.c`、`codec_registry.c`
40. `src/tinyusb/uac.c`、`usb_descriptors.c/.h`、`tusb_config.h`
41. `src/settings.c/.h`、`src/console.c`、`src/tinyusb/usb_serial.c`
42. `sdk-patches/btstack-usbpods.patch`

---

## 附录 B：HCI opcode 与计数器速查

> `sdkconfig`、CMake、分区表的完整片段见第 8 章；本附录只保留调试时最常查的 HCI 命令/事件与计数器。

### B.1 HCI 命令/事件

| 名称 | Opcode/Event | 用途 |
|---|---|---|
| HCI_Read_Local_Supported_Features | 0x1003 | 查 bit 54（Non-flushable Packet Boundary Flag） |
| HCI_Read_Buffer_Size | 0x1005 | 控制器 ACL MTU/包数，重标 `HCI_HOST_ACL_PACKET_*` |
| HCI_Write_Automatic_Flush_Timeout | 0x0C28 | 设置自动冲刷超时，单位 0.625 ms；200 ms = 320 |
| HCI_Read_Automatic_Flush_Timeout | 0x0C27 | 回读验证；BTstack 命令表可能没有，需自定义 |
| HCI_Flush | 0x0C03 | 丢弃该 handle 的所有 ACL 包（含信令），最后手段 |
| HCI_Enhanced_Flush | 0x0C5F | 只丢可自动冲刷的包，保留信令/AACP |
| HCI_EVENT_FLUSH_OCCURRED | 0x11 | 自动冲刷发生；补丁要求不断链 |
| HCI_EVENT_ENHANCED_FLUSH_COMPLETE | 0x39 | 手动 Enhanced Flush 完成 |

### B.2 PB 标志

| PB | 含义 | 本工程用途 |
|---|---|---|
| `0b00` | 上层 PDU 第一段，不可自动冲刷 | AVDTP 信令、AVRCP、L2CAP 控制 |
| `0b01` | 续段 | 分段 ACL 的后续片段 |
| `0b10` | 上层 PDU 第一段，可自动冲刷 | AVDTP 媒体（RTP）通道 |
| `0b11` | 保留 | 不使用 |

### B.3 关键计数器

| 计数器 | 含义 | 正常表现 |
|---|---|---|
| `usbpods_flushable_tx_count` | 被标为可冲刷的媒体包数 | 串流时持续增长 |
| `usbpods_flush_occurred_count` | 控制器自动冲刷事件数 | 弱链路时增长，连接不断 |
| `usbpods_enhanced_flush_done_count` | 手动 Enhanced Flush 完成数 | 堵塞时增长 |
| `src_tx_pkts` | 已发送媒体包数 | 串流时持续增长 |
| `src_tx_stall_drops` | 发送停滞丢包 | 偶发；持续增长说明链路/编码跟不上 |
| `usb_slot_push_drops` | USB 入队丢弃 | 偶发；持续增长说明编码/发送跟不上 |
| `usb_underruns` | 编码侧取不到 PCM | 启动/暂停时偶发；持续增长说明主机断流 |
| `src_ts_snaps` | RTP 时间戳 hole-snap 次数 | 弱链路/恢复时增长 |
| `aac_enc_p99_us` | AAC 编码 P99 耗时 | 目标 <12,000 µs（1024 帧） |

### B.4 关键日志点

| 阶段 | 日志/打点 | 用途 |
|---|---|---|
| HCI up | Local Version/Features/Buffer | 确认控制器能力 |
| 连接建立 | handle、peer address、flush timeout 回读 | 确认 200 ms/320 slots |
| AVDTP 配置 | local/remote SEID、codec、capabilities | 确认 SBC/AAC 协商 |
| 流启动 | RTP SSRC、timestamp、payload size | 确认打包 |
| flush | count、handle、时间 | 弱链路分析 |
| 编码 | P50/P99、帧数、码率 | 性能分析 |
| USB | alt setting、EP open/close、每 ms 包数 | 枚举/节拍分析 |

---

## 附录 C：术语表

| 术语 | 含义 |
|---|---|
| UAC2 | USB Audio Class 2.0；本方案只做播放方向 |
| CDC ACM | USB 通信设备类抽象控制模型；对主机表现为串口 |
| HID | USB 人机接口设备；本方案用消费类（Consumer Control）媒体键 |
| IAD | Interface Association Descriptor；把多个接口关联成一个功能 |
| A2DP | Advanced Audio Distribution Profile；蓝牙音频分发 |
| AVDTP | Audio/Video Distribution Transport Protocol；A2DP 的传输协议 |
| AVRCP | Audio/Video Remote Control Profile；蓝牙遥控/音量 |
| SEP | Stream Endpoint；AVDTP 的码流端点 |
| SBC | Subband Coding；A2DP 强制基线编解码 |
| AAC-LC | Advanced Audio Coding – Low Complexity |
| LATM | Low-overhead MPEG-4 Audio Transport Multiplex；A2DP AAC 的封装 |
| AU | Access Unit；AAC 的一帧编码数据 |
| PB flag | HCI ACL 包的 Packet Boundary Flag；`0b10` 表示可自动冲刷 |
| VHCI | Virtual HCI；ESP32 主机与内置控制器之间的虚拟 HCI |
| H4 | HCI over UART 的传输层 |
| ERTM | Enhanced Retransmission Mode；L2CAP 增强重传模式 |
| SSP | Secure Simple Pairing；蓝牙安全简单配对 |
| TLV | Tag-Length-Value；BTstack 用于保存链路密钥的存储格式 |
| NVS | Non-Volatile Storage；ESP-IDF 的键值存储 |
| PSRAM | Pseudo Static RAM；S31 模组内的动态 RAM |
| DMA | Direct Memory Access；USB/BT 外设直接访问内存 |
| P99 | 99 分位延迟；本方案用于 AAC 编码耗时验收 |
| underrun | 编码/发送取不到 PCM；本方案暂停发送，不插静音帧 |
| overrun | PCM 入队超过队列容量；本方案丢最旧 slot |
| flush | 控制器丢弃超时媒体包；弱链路下是正常 damage signal |
| jam-breaker | 发送停滞后的恢复逻辑；清 staged、重置信用、重新请求发送 |
| hole-snap | 欠载恢复时把 RTP 时间戳对齐到墙钟，避免空洞累积 |
| bInterval | USB 端点轮询间隔；HS 下 1 = 125 µs，4 = 1 ms |
| Device Qualifier | HS-capable 设备给 FS 主机看的速度/端点信息 |
| Other Speed Configuration | 另一速度下的配置描述符；与 qualifier 配套 |
| golden sample | 用于一致性对比的已知良好样机/固件 |
