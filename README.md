# USBPods S31

ESP32-S31 USB 蓝牙声卡。电脑把它识别为 USB UAC2 声卡，固件通过 A2DP Source 把音频送到一副耳机。

当前发布：**v1.0.8**（2026-12-16；硬件 ASRC、发送停滞/断链稳定性修复、LHDC 96k/24 1000 CPU1 热路径/热表优化与 128 包队列、低亮度彩虹状态灯、WebUI 芯片温度与发送诊断、标准 AFH 命令；详见 [user/docs/review.md](user/docs/review.md) 和 [user/docs/testing/headsets.md](user/docs/testing/headsets.md)）。

> v1.0.8：接入 ESP32-S31 硬件 ASRC（`espressif/esp_asrc` 1.2.0 HW_ONLY，任务固定在 CPU1，失败自动回退软件）；修复 NVS 热路径、断链/重拨静默、CAN_SEND/发送看门狗、VHCI credit/事件环与 BTstack HCI/L2CAP/AVDTP 错误路径；LHDC 96k/24 1000 保持全部编码在 CPU1，热函数迁 `.iram1.lhdc`、热查找表迁内部 DRAM `.dram1.lhdc`、事件唤醒 + 128 包 PSRAM 队列（约 640 ms），发送泵恢复并锁定 2 ms；状态灯改为 10 ms 刷新、3 s 一圈、峰值亮度 10/255 的连续彩虹渐变；新增芯片温度（CPU0 约 1 Hz 采样，WebUI 显示）、`rates` NOCP/CAN_SEND/ring 诊断与标准 `afh` Host Channel Classification 命令；静态 DRAM 69,612 B（bss 53,488 + data 16,124），镜像 `0x163770`；补充 LVGL RGB565/PSRAM 显存方案文档。
>
> 未发布（2026-12-16，已烧录验证 AAC-ELD/LDAC/LHDC）：USBPods 收敛修订——HCI 句柄 0 哨兵改为 `HCI_CON_HANDLE_INVALID`、VHCI credit 表支持 0 号句柄；slot 锁统一 SAFE、ASRC 改 SPSC 环并把拷贝移出临界区；关键跨核状态原子化、SBC/AAC/AAC-ELD/LHDC 编码任务改事件唤醒（LDAC 经实测回归保留原轮询实现）；包池 owner 孤儿回收；包型函数重命名与 console pkt 掩码校验；UAC2 音量范围统一 -60..0 dB 并支持静音；LHDC 编解码/队列/发送泵已按用户要求回滚到 v1.0.8 基线：`LHDC_PKT_QUEUE 128`（PSRAM 共享包池 91,136 B，约 640 ms）、恢复 startup resync/trim，移除本轮新增的预缓冲/KICK/auto 回退 500/内部 RAM 优先阈值（`CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` 恢复默认 16,384，内部最大连续块恢复约 88 KiB），保留 `third_party` 未修改；其余最新修订保留：每槽位音频配置 v5 新增 LDAC/LHDC 包型选择 `ldac_pkt`/`lhdc_pkt`（auto/2-DH5/3-DH5，控制台 `slotcfg` 与 WebUI 可选，实时生效）；静态 DRAM 69,660 B（bss 53,512 + data 16,148），镜像 `0x165140`；新增主机侧单测与 HIL 冒烟脚本。下一项目（方屏副机/LVGL）不在本工程实现。

> v1.0.7：移除 LHDC 192k/24 与 USB 176.4/192k 主机能力（LHDC 最高 96k/24），回收 Rust workspace/动态 slot 池并保持 44.1/48/96k 与全部码率；静态 DRAM 降至 66.6 KiB，LHDC 96k/24 活跃 slot arena 46,080 B；修复 FDK/LHDC/LDAC 互斥锁与任务生命周期、HCI 连接池切换竞态、PCM slot 状态机/flush、USB 16/24-bit 互通与重采样、AAC/AAC-ELD 发送重试、NVS 防抖、控制台参数解析及 WebUI/TUI 多项问题；AirPods Pro 完成 AAC-ELD/AAC-LC/SBC 轮换、16/24-bit 与 44.1k 主机切换、10 s 暂停恢复回归，LDAC/XM4 历史矩阵与 LHDC 回归项见测试记录。
>
> v1.0.6：内部 RAM 进一步收紧，给 LVGL/小屏留余量。编码包队列合并为一个 11.4 KB 共享池；AAC-ELD 关闭未使用的 SBR 模块并读回校验；btstack/ELD/LDAC/status_led 栈按实测高水位缩减；CDC TX/RX 环移到 PSRAM；BTstack 按单耳机连接配置；LHDC 只把冷 helper 移出 IRAM，保留 5 个热函数。WebUI 内存页同步新布局，并修复设备重新枚举后串口失联的问题。AAC-ELD、SBC、AAC、LDAC 990/96/24 已实测；LHDC 未做耳机硬件测试，只跑了 96k/24 编码 bench。
>
> v1.0.5：WebUI 重做为居中、中英双语的普通/详细参数双视图；详细参数合并为「概览 / 诊断 / 编码设置」三页。新增串口选择、一键重连、断开、MEM2/IRAM/PSRAM 内存遥测和 64 条音频事件 trace。音频热路径恢复为 v1.0.4 的实时布局，并保留 PCM credit 余数、USB resume 与 LHDC 时间线修复；AAC-ELD 重新可用。
>
> v1.0.4：隔离 VS Code 的 CMake Tools，避免它用系统 CMake 在没有 `IDF_PATH` 的情况下配置本工程。

> **换模组前必读**：[user/docs/development.md](user/docs/development.md) 的「5.1 目标与配置锁定」。
> N16R32（16 MB Flash + 32 MB PSRAM）和 N32R16V（32 MB Flash + 16 MB PSRAM）的 Flash 配置不同。
> 不要手动改 menuconfig，也不要用 ESP-IDF 扩展的 Set Target；先运行 `user/tools/hw_detect.py`，
> 再执行 `idf.py reconfigure`，随后正常 Build/Flash。

## 主要功能

- ESP32-S31-WROOM-3（N16R32），双核 RISC-V，USB High Speed，16 MB Flash，32 MB PSRAM
- BTstack A2DP Source，BR/EDR
- SBC、AAC-LC、Apple AAC-ELD、LDAC 330/660/990
- LHDC V5：256/400/500/900/1000 kbps；最高 96k/24（192k/24 已移除；全部编码任务在 CPU1）
- LDAC 可选 44.1/48/88.2/96k 和 16/24-bit；LHDC 44.1/48k 可选 16/24-bit，96k 固定 24-bit
- SBC/AAC-LC/AAC-ELD 从 USB 接收主机 PCM（固件固定请求 48k/16-bit）；编码器输出 44.1k 或主机采样率不一致时优先用 S31 硬件 ASRC（88.2/96k 走软件线性回退）
- 格式选择只显示耳机实际支持的编码，不显示无关配置
- 4 个配对槽位，同一时间只连接一副耳机
- 每个槽位独立保存编码开关、LDAC 档位/格式/包型、LHDC 码率/格式/包型、TX 功率
- Linux / Windows 零依赖 WebUI，中英双语；普通使用与详细参数双视图，支持串口选择、扫描、配对、切槽、编码、格式、TX、音量和一键重连/断开
- 详细参数合并为概览、诊断、编码设置三页；`rates` 额外输出 `nocp_pkts/nocp_evt/can_evt/ring_acl/ring_evt` 发送/credit 诊断；控制台支持标准 `afh`（AFH Host Channel Classification，需链路断开后设置，`afh` 显示 map/状态及远端耳机 AFH 能力）；WebUI 显示芯片温度（ESP32-S31 内部温度传感器，CPU0 `settings` 任务约 1 Hz 采样）；诊断页提供 MEM2/IRAM/PSRAM/NVS、动态 PCM 槽位池、固件诊断命令输出、主机日志和 64 条音频事件 trace
- 音频事件 trace 固定 64 条，避免挤占 FDK/AAC-ELD 的内部工作区；串口控制台支持 `trace` / `trace 48` / `mark` / `trace clear`
- Linux curses TUI（Windows 也可运行，但推荐 WebUI），与 WebUI 功能一致
- USB 复合设备：UAC2 + CDC 控制台 + HID 媒体键
- 16-bit 编码的采样率转换优先走 **ESP32-S31 硬件 ASRC**（`espressif/esp_asrc`，支持 8/16/24/32/44.1/48k ↔ 44.1/48k、16-bit 立体声；专用 `asrc` 任务在 CPU1，非阻塞环 + 失败自动回退软件重采样）；88.2/96k 主机采样率保留原 64 位线性插值回退。24-bit 主机 PCM 先截成 16-bit；24-bit 编码遇同采样率 16-bit 主机 PCM 时做 S16→S24 位深扩展兜底
- 统一双核布局：Controller、BTstack、全部编码任务（含 LHDC）与硬件 ASRC 任务在 CPU1；USB、控制台、设置和 LED 在 CPU0
- LHDC 最高 96k/24 支持 900/1000 kbps；全部编码任务仍在 CPU1，为降低 CPU1 干扰：LHDC 每帧热路径（编码/FFT/算术编码/环形缓冲等）全量放 `.iram1.lhdc`，编码任务改事件唤醒（10 ms 兜底）消除 1 kHz 轮询，发送队列为 128 包（PSRAM，约 640 ms 上限）；Rust workspace 上限收敛到 96k（编码器堆占用约从 111.5 KiB 降到 58.6 KiB，详见 review.md），大块上下文已 Box 到堆，btstack 保持 16 KiB 栈（句柄初始化主构造链栈帧约 6.6 KiB）
- 内部 RAM 优化：PCM 槽位池由 64 KiB 静态数组改为按 codec 从内部 heap 动态分配（AAC-ELD 约 11.5 KiB、LHDC 最大 46,080 B，上限 64 KiB 仍归 AAC-LC），ACL 断开即释放；Rust LHDC workspace 以 96k/24 为上限后 heap 显著下降；静态 DRAM 69,660 B（bss 53,512 + data 16,148 B；较 192k 版减少约 62 KiB），USB ISR 访问缓冲仍是内部 SRAM、拷贝路径和实时性能不变；硬件 ASRC 空闲时约多占 8 KiB 内部 heap（3 KiB 任务栈 + 4 KiB 输入环 + TCB，打开句柄时临时约 2–3 KiB），最大连续块仍约 79–102 KiB
- 耳机音量通过 AVRCP Absolute Volume 控制，并与 UAC2 Feature Unit 音量状态同步
- 诊断页的 trace 覆盖 USB、AVDTP、PCM slot、编码超预算、静音和心跳事件；WebUI 可标记、暂停、导出和清空

## 引脚图

完整、可交互的静态页面：[user/docs/pinout.html](user/docs/pinout.html)。直接在浏览器打开这个文件即可；GitHub 的文件页只显示源码，不是渲染页。也可以运行 `python3 -m http.server` 后访问 `/user/docs/pinout.html`。

当前固件只占用 WS2812（GPIO19/37，兼容当前板和旧板）和调试 USB Serial/JTAG（GPIO33/34）；产品 USB 是专用 USB_DP/DM（模块 40/41），不占 GPIO。Flash 使用模块内部 GPIO26–32；32 MB PSRAM 在封装内，不占 GPIO。GPIO29/41 不可用，其余 50 个 GPIO 当前空闲。WROOM-3 排针实际引出 54 个 GPIO：0–25、33–40、42–61。

做底板前先看页面里的冲突提示：

- RGB565 并行 16 位数据是 `GPIO8–19 + 33–36`，其中 **33/34 是 USB Serial/JTAG 调试脚**，19 是 LED alt，35/36 是 SD1 D0/D1；同步脚 40 是 SD1 CMD。产品 USB 用专用 40/41，所以 16 位并行 RGB + 产品 USB 可行，但要放弃 USB 调试口（改用 pad JTAG 54–57 或 UART0 烧录），并关掉/搬走 19 的 LED。需要同时保留调试口/SD 时，可选 4 线 QSPI（例如 9–14）或 8 位 RGB（只有 RGB332）。
- SD slot0 = `20–25`，与 SPI2 IOMUX 重合；SD slot1 = `35–40`，与 LCD DATA14–18 / PCLK 重合，其中 37 还是当前 LED。SPI2 另有 octal 复用 `9–19`。
- Boot/strap = `36 VDD_SPI 电压 / 37 USB2JTAG select / 60·61 boot mode select`（61 是下载 strap）；38/39/40 被 IDF 标为 boot select，但 datasheet 只列 60/61，复位时保持高/勿强拉。JTAG = `54–57`；UART0 = `58 TX / 59 RX`；EN/CHIP_PU 是复位。
- I2S、I2C、UART1/2、RMT/PWM 没有固定引脚，任意空闲 GPIO 走 GPIO matrix。

## 构建

安装 ESP-IDF 6.1.x、Rust 工具链和组件管理器依赖：

```sh
git submodule update --init --recursive
rustup target add riscv32imafc-unknown-none-elf
cp user/tools/env/env_idf.example.sh user/tools/env/env_idf.sh   # 首次；按需改 IDF_PATH
. user/tools/env/env_idf.sh
idf.py build
# 烧录/监视请用 Espressif USB Serial/JTAG 调试口，而不是产品 CDC 口。
# Linux 可用 by-id 路径（ACM 编号会随枚举变化）；Windows 用调试口 COMx。
idf.py -p /dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_*-if00 flash monitor
```

仓库根目录就是 ESP-IDF 工程根，VS Code 的 ESP-IDF 扩展直接打开仓库根（不需要进入子目录）。`user/tools/env/env_idf.example.sh` 是可移植的环境脚本模板；本机的 `user/tools/env/env_idf.sh` 已被 `.gitignore` 忽略。

串口权限（Linux 的 `dialout`/`uucp`/udev）、Windows 工具链、VS Code/clangd 生成和所有“每台机器不同、不要提交”的配置见 [user/docs/development.md](user/docs/development.md)。

调试口是 USB Serial/JTAG（`303a:1001`）。产品 USB 是 `cafe:7015`，承载 UAC2、CDC 和 HID。

## WebUI

Python 标准库实现的跨平台浏览器界面，零第三方依赖（Windows 串口层用
ctypes），功能与 TUI 一致并增加主机格式按钮、诊断面板和日志面板：

```sh
python3 user/tools/usbpods_webui/usbpods_webui.py
python3 user/tools/usbpods_webui/usbpods_webui.py --list
python3 user/tools/usbpods_webui/usbpods_webui.py --demo   # 无设备预览界面
```

启动后打开 `http://127.0.0.1:8765/`。Windows 上同样直接运行，不需要
pyserial / windows-curses。WebUI 与 TUI **二选一**运行，避免同时占用
CDC 控制台。普通使用页只放设备、音质、音量和连接；详细参数页为
「概览 / 诊断 / 编码设置」三页。详见
[user/tools/usbpods_webui/README.md](user/tools/usbpods_webui/README.md)。

## TUI

Linux：

```sh
python3 user/tools/usbpods_tui/usbpods_tui.py
python3 user/tools/usbpods_tui/usbpods_tui.py --list
```

Windows（TUI 需要 pyserial 和 windows-curses；更推荐上面的 WebUI）：

```powershell
py -m pip install -r user\tools\usbpods_tui\requirements.txt
py user\tools\usbpods_tui\usbpods_tui.py
py user\tools\usbpods_tui\usbpods_tui.py --list
py user\tools\usbpods_tui\usbpods_tui.py --port COM5
```

Windows 上没有 PipeWire：TUI 不会自动切主机格式，会按 `EVT USBREQ` 提示到系统声音设置里改采样率/位深；主机音量同步也不可用，TUI 的 `+/-` 仍通过 AVRCP 调耳机。详见 [user/tools/usbpods_tui/README.md](user/tools/usbpods_tui/README.md)。

按键：

- 方向键：选择
- Tab：进入编码/TX 面板
- Enter：配对或确认
- `g`：连接
- `s`：扫描
- `d`：断开
- `f`：忘记
- `r`：改名
- `+` / `-`：调整音量
- `h`：帮助
- `q`：退出

## 目录

```text
CMakeLists.txt, sdkconfig*, partitions.csv, dependencies.lock   ESP-IDF 工程根
main/                                                        IDF main 组件薄壳（CMake/Kconfig/manifest）
user/                                                        全部应用代码、第三方源码、文档、工具
  main/ components/ src/ third_party/ docs/ tools/ config/
managed_components/, build/, cmake/                          IDF/组件管理器/构建脚本
LICENSES/                                                    许可文本和第三方声明
```

更详细说明见 `user/docs/README.md` 和 `user/docs/layout.md`。

## 当前限制

- LHDC 最高 96k/24；900/1000 为 200 包/s；LHDC 编码任务与其他编码器、BTstack、Controller 同在 CPU1，热路径全量 IRAM + 事件唤醒优化；编码包队列 128 包（PSRAM，约 640 ms 发送上限）
- LDAC/LHDC 的手动格式不会超过编解码器理论上限，不做主机源流自动检测
- LHDC 96k 协商只保留 24-bit（编码器的 16-bit 量化表只调到 48k）；16-bit 仅用于 44.1/48k。耳机只在高采样率报 16-bit 时，固件按 LHDC 48k/16 连接，由主机源侧重采样到 48k；24-bit 编码遇到同采样率 16-bit 主机 PCM 时固件做 S16→S24 位深扩展兜底，但音质仍以主机提供 24-bit 为准
- LHDC 96k/24 的 900/1000 kbps 是 200 包/s（每 5 ms 一包，1000 单包约 630 B），接近 2-DH5 空口余量。默认 auto 包型下 LHDC ≥900 走 2-DH5、LDAC 走 3-DH5；可在 WebUI 编码设置或控制台 `slotcfg <slot> ldac_pkt|lhdc_pkt auto|2dh5|3dh5` 按槽位选择 2-DH5/3-DH5（部分耳机如 MIRAGE 拒绝 3-DH5，会返回 HCI 0x1A）。播放期间关闭 page scan、使用 128 包（约 640 ms）LHDC 发送队列、全量热路径 IRAM 与 slot 低水位 trim；LHDC 已回滚到 v1.0.8 队列/启动排空行为（无自动回退 500），空口持续低于 200 包/s 时可能丢样，此时应检查耳机电量/RF 距离或手动降码率
- I2S + UART 模式只有模式选择和 NVS 持久化，I2S/UART 驱动和 P4 格式协商尚未实现
- 显示屏/LVGL 属于下一项目规划，不在本工程实现
- USB 复合模式与 I2S+UART 模式互斥
- BTstack 非商业许可限制仍然适用

## 实测距离

无遮挡、近距离到远距离的 LDAC 结果：

| 档位     | 距离 |
| -------- | ---- |
| LDAC 330 | 10 m |
| LDAC 660 | 5 m  |
| LDAC 990 | 3 m  |

AAC-ELD、AAC-LC、SBC 尚未标定距离。LHDC 未做距离标定；192k/24 已移除，当前最高 96k/24，耳机回归按 [user/docs/testing/headsets.md](user/docs/testing/headsets.md) 执行。

统一双核布局下，Controller、BTstack、全部编码任务（SBC/AAC/AAC-ELD/LDAC/LHDC）与硬件 ASRC 任务在 CPU1；USB、控制台、设置和 LED 在 CPU0。16-bit 编码的采样率转换优先用 S31 硬件 ASRC，88.2/96k 走软件线性回退；LHDC 最高 96k/24，支持 900/1000；LHDC 热路径全量 IRAM、编码任务事件唤醒、128 包发送队列（约 640 ms 上限）与启动排空（已回滚到 v1.0.8 基线）。实测 LDAC 990 时 CPU1 约 77%（Controller 25 + BTstack 19 + 编码 32），AAC-ELD 约 66%。LDAC 和 LHDC 的采样率、位深与包型（auto/2-DH5/3-DH5）可以在每个槽位里选；SBC/AAC/AAC-ELD 固定 48k/16-bit 输入。

## 路线图

硬件编解码/加速器可行性与下一项目规划见 [user/docs/roadmap.md](user/docs/roadmap.md)；本工程只实现 USBPods USB 声卡（下一步最多扩展 I2S/UART 输入），方屏副机/LVGL 在下一工作区实现。

## 致谢与许可

本工程是个人项目 [wasdwasd0105/USBPods-Pico2W](https://github.com/wasdwasd0105/USBPods-Pico2W) 的移植和衍生工程。上游项目和其 GPL-3.0 许可在此致谢。

固件源码采用 **GPL-3.0-only**，并附带上游的 GPLv3 第 7 条链接例外，允许与 BTstack、FDK AAC、LDAC/LHDC、TinyUSB 等组件组合分发。完整文本见 `LICENSE`、`LICENSES/GPL-3.0-EXCEPTIONS.md` 和 `LICENSES/`。

第三方组件保留各自许可，详见 `LICENSES/THIRD_PARTY_NOTICES.md`。商业分发仍需取得 BlueKitchen BTstack 商业许可，以及 AAC、LDAC、LHDC 相关专利或编解码器许可。

---

## English summary

USBPods S31 is an ESP32-S31 USB Bluetooth audio adapter. It exposes a USB
UAC2 sound card and streams A2DP to one headset at a time. Supported codecs:
SBC, AAC-LC, Apple AAC-ELD, LDAC 330/660/990 and LHDC V5 at
256/400/500/900/1000 kbps. Controller, BTstack, every encoder (including LHDC),
and the hardware-ASRC task run on CPU1; USB, console, settings, and the status LED run on CPU0. LHDC is
capped at 96 kHz/24-bit (192 kHz/24 has been removed) and supports 900/1000 kbps
with its full per-frame hot path in IRAM, an event-driven encoder task, and a
32-packet (PSRAM) transmit queue with page scan disabled while streaming; 16-bit codec
paths use the S31 hardware ASRC for 44.1/48 kHz conversions with a software
linear fallback for 88.2/96 kHz host rates.
The TUI reports the
active PipeWire LHDC/LDAC accept per-slot manual sample rate and bit depth.
SBC/AAC/AAC-ELD take 48 kHz/16-bit from USB and resample internally when the
headset needs 44.1 kHz (hardware ASRC when supported, software fallback
otherwise). No automatic host-source detection.
A zero-dependency browser WebUI and a curses TUI handle scanning, pairing,
four slots, per-slot codec and TX settings, and volume. Build at the repository
root with ESP-IDF 6.1.x:

```sh
git submodule update --init --recursive
rustup target add riscv32imafc-unknown-none-elf
cp user/tools/env/env_idf.example.sh user/tools/env/env_idf.sh
. user/tools/env/env_idf.sh
idf.py set-target esp32s31
idf.py build
```

This is a port of the personal project
[wasdwasd0105/USBPods-Pico2W](https://github.com/wasdwasd0105/USBPods-Pico2W).
The firmware source is GPL-3.0-only with the upstream GPLv3 section 7 link
exception. Third-party notices are in `LICENSES/THIRD_PARTY_NOTICES.md`.
Commercial distribution still requires the third-party licenses, including a
BlueKitchen BTstack license.
