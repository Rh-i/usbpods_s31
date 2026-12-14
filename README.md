# USBPods S31

ESP32-S31 USB 蓝牙声卡。电脑把它识别为 USB UAC2 声卡，固件通过 A2DP Source 把音频送到一副耳机。

当前发布：**v1.0.6**。

> v1.0.6：内部 RAM 进一步收紧，给 LVGL/小屏留余量。编码包队列合并为一个 11.4 KB 共享池；AAC-ELD 关闭未使用的 SBR 模块并读回校验；btstack/ELD/LDAC/status_led 栈按实测高水位缩减；CDC TX/RX 环移到 PSRAM；BTstack 按单耳机连接配置；LHDC 只把冷 helper 移出 IRAM，保留 5 个热函数。WebUI 内存页同步新布局，并修复设备重新枚举后串口失联的问题。AAC-ELD、SBC、AAC、LDAC 990/96/24 已实测；LHDC 未做耳机硬件测试，只跑了 96k/24 编码 bench。
>
> v1.0.5：WebUI 重做为居中、中英双语的普通/详细参数双视图；详细参数合并为「概览 / 诊断 / 编码设置」三页。新增串口选择、一键重连、断开、MEM2/IRAM/PSRAM 内存遥测和 64 条音频事件 trace。音频热路径恢复为 v1.0.4 的实时布局，并保留 PCM credit 余数、USB resume 与 LHDC 时间线修复；AAC-ELD 重新可用。
>
> v1.0.4：隔离 VS Code 的 CMake Tools，避免它用系统 CMake 在没有 `IDF_PATH` 的情况下配置本工程。

> **换模组前必读**：[user_code/docs/development.md](user_code/docs/development.md) 的「5.1 目标与配置锁定」。
> N16R32（16 MB Flash + 32 MB PSRAM）和 N32R16V（32 MB Flash + 16 MB PSRAM）的 Flash 配置不同。
> 不要手动改 menuconfig，也不要用 ESP-IDF 扩展的 Set Target；先运行 `user_code/tools/hw_detect.py`，
> 再执行 `idf.py reconfigure`，随后正常 Build/Flash。

## 主要功能

- ESP32-S31-WROOM-3（N16R32），双核 RISC-V，USB High Speed，16 MB Flash，32 MB PSRAM
- BTstack A2DP Source，BR/EDR
- SBC、AAC-LC、Apple AAC-ELD、LDAC 330/660/990
- LHDC V5：256/400/500/900/1000 kbps；192k/24 支持 900/1000（全部编码在 CPU1，高负载）
- LDAC 可选 48/96k 和 16/24-bit；LHDC 44.1/48k 可选 16/24-bit，96/192k 固定 24-bit
- SBC/AAC-LC/AAC-ELD 从 USB 固定收 48k/16-bit；耳机需要 44.1k 时固件内部重采样
- 格式选择只显示耳机实际支持的编码，不显示无关配置
- 4 个配对槽位，同一时间只连接一副耳机
- 每个槽位独立保存编码开关、LDAC 档位/格式、LHDC 码率/格式、TX 功率
- Linux / Windows 零依赖 WebUI，中英双语；普通使用与详细参数双视图，支持串口选择、扫描、配对、切槽、编码、格式、TX、音量和一键重连/断开
- 详细参数合并为概览、诊断、编码设置三页；诊断页提供 MEM2/IRAM/PSRAM/NVS 和 64 条音频事件 trace
- 音频事件 trace 固定 64 条，避免挤占 FDK/AAC-ELD 的内部工作区；串口控制台支持 `trace` / `trace 48` / `mark` / `trace clear`
- Linux curses TUI（Windows 也可运行，但推荐 WebUI），与 WebUI 功能一致
- USB 复合设备：UAC2 + CDC 控制台 + HID 媒体键
- 16-bit 编码内部做 48k↔44.1k 线性重采样；24-bit 主机 PCM 先截成 16-bit
- 统一双核布局：Controller、BTstack 与全部编码器（含 LHDC）都在 CPU1；USB、控制台、设置和 LED 在 CPU0
- LHDC 192k/24 支持 900/1000 kbps；192k 与 96k/48k 的全部 LHDC 编码都在 CPU1，192k/1000 稳态 CPU1 约 76–83%
- 耳机音量通过 AVRCP Absolute Volume 控制，并与 UAC2 Feature Unit 音量状态同步
- 诊断页的 trace 覆盖 USB、AVDTP、PCM slot、编码超预算、静音和心跳事件；WebUI 可标记、暂停、导出和清空

## 引脚图

完整、可交互的静态页面：[user_code/docs/pinout.html](user_code/docs/pinout.html)。直接在浏览器打开这个文件即可；GitHub 的文件页只显示源码，不是渲染页。也可以运行 `python3 -m http.server` 后访问 `/user_code/docs/pinout.html`。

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
cp user_code/tools/env/env_idf.example.sh user_code/tools/env/env_idf.sh   # 首次；按需改 IDF_PATH
. user_code/tools/env/env_idf.sh
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

仓库根目录就是 ESP-IDF 工程根，VS Code 的 ESP-IDF 扩展直接打开仓库根（不需要进入子目录）。`user_code/tools/env/env_idf.example.sh` 是可移植的环境脚本模板；本机的 `user_code/tools/env/env_idf.sh` 已被 `.gitignore` 忽略。

串口权限（Linux 的 `dialout`/`uucp`/udev）、Windows 工具链、VS Code/clangd 生成和所有“每台机器不同、不要提交”的配置见 [user_code/docs/development.md](user_code/docs/development.md)。

调试口是 USB Serial/JTAG（`303a:1001`）。产品 USB 是 `cafe:7015`，承载 UAC2、CDC 和 HID。

## WebUI

Python 标准库实现的跨平台浏览器界面，零第三方依赖（Windows 串口层用
ctypes），功能与 TUI 一致并增加主机格式按钮、诊断面板和日志面板：

```sh
python3 user_code/tools/usbpods_webui/usbpods_webui.py
python3 user_code/tools/usbpods_webui/usbpods_webui.py --list
python3 user_code/tools/usbpods_webui/usbpods_webui.py --demo   # 无设备预览界面
```

启动后打开 `http://127.0.0.1:8765/`。Windows 上同样直接运行，不需要
pyserial / windows-curses。WebUI 与 TUI **二选一**运行，避免同时占用
CDC 控制台。普通使用页只放设备、音质、音量和连接；详细参数页为
「概览 / 诊断 / 编码设置」三页。详见
[user_code/tools/usbpods_webui/README.md](user_code/tools/usbpods_webui/README.md)。

## TUI

Linux：

```sh
python3 user_code/tools/usbpods_tui/usbpods_tui.py
python3 user_code/tools/usbpods_tui/usbpods_tui.py --list
```

Windows（TUI 需要 pyserial 和 windows-curses；更推荐上面的 WebUI）：

```powershell
py -m pip install -r user_code\tools\usbpods_tui\requirements.txt
py user_code\tools\usbpods_tui\usbpods_tui.py
py user_code\tools\usbpods_tui\usbpods_tui.py --list
py user_code\tools\usbpods_tui\usbpods_tui.py --port COM5
```

Windows 上没有 PipeWire：TUI 不会自动切主机格式，会按 `EVT USBREQ` 提示到系统声音设置里改采样率/位深；主机音量同步也不可用，TUI 的 `+/-` 仍通过 AVRCP 调耳机。详见 [user_code/tools/usbpods_tui/README.md](user_code/tools/usbpods_tui/README.md)。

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
CMakeLists.txt / main/ / components/ / src/ / third_party/   ESP-IDF 工程根
partitions.csv, sdkconfig.defaults*, dependencies.lock       构建配置
user_code/                                                    用户文档、WebUI/TUI、环境脚本、板型配置
LICENSES/                                                    许可文本和第三方声明
```

更详细说明见 `user_code/docs/README.md` 和 `user_code/docs/layout.md`。

## 当前限制

- LHDC 192k/24 900/1000 的编码器与 Controller、BTstack 同在 CPU1；稳态 CPU1 约 76–83%（事件唤醒后约 77%），属于高负载但可用的组合
- LDAC/LHDC 的手动格式不会超过编解码器理论上限，不做主机源流自动检测
- LHDC 96k/192k 只保留 24-bit（编码器的 16-bit 量化表只调到 48k）；16-bit 仅用于 44.1/48k。耳机只在高采样率报 16-bit 时，固件按 LHDC 48k/16 连接，由主机源侧重采样到 48k；固件不做 16↔24 转换
- LHDC 192k/24 的 900/1000 kbps 是 200 包/s（每 5 ms 一包），连接/切格式后前 2–4 秒为启动排空，排空后稳态 0 丢样；若排空后仍持续丢音，再检查 RF/距离/耳机，500 kbps 余量更大
- I2S + UART 模式只有模式选择和 NVS 持久化，I2S/UART 驱动和 P4 格式协商尚未实现
- 显示屏尚未实现
- USB 复合模式与 I2S+UART 模式互斥
- BTstack 非商业许可限制仍然适用

## 实测距离

无遮挡、近距离到远距离的 LDAC 结果：

| 档位     | 距离 |
| -------- | ---- |
| LDAC 330 | 10 m |
| LDAC 660 | 5 m  |
| LDAC 990 | 3 m  |

AAC-ELD、AAC-LC、SBC 尚未标定距离。LHDC 也未做距离标定。

统一双核布局下，Controller、BTstack 与全部编码任务（含 LHDC）都在 CPU1；USB、控制台、设置和 LED 在 CPU0。LHDC 192k/24 支持 900/1000，编码器与 Controller/BTstack 同核，192k/24/1000 稳态 CPU1 约 76–83%（事件唤醒后约 77%）；连接/切格式后前 2–4 秒为启动排空。实测 LDAC 990 时 CPU1 约 77%（Controller 25 + BTstack 19 + 编码 32），AAC-ELD 约 66%。LDAC 和 LHDC 的采样率/位深可以在每个槽位里选 auto 或手动值；SBC/AAC/AAC-ELD 固定 48k/16-bit 输入。

## 路线图

硬件编解码/加速器可行性与“空闲核心跑 LVGL/交互/IO”的待办见 [user_code/docs/roadmap.md](user_code/docs/roadmap.md)。

## 致谢与许可

本工程是个人项目 [wasdwasd0105/USBPods-Pico2W](https://github.com/wasdwasd0105/USBPods-Pico2W) 的移植和衍生工程。上游项目和其 GPL-3.0 许可在此致谢。

固件源码采用 **GPL-3.0-only**，并附带上游的 GPLv3 第 7 条链接例外，允许与 BTstack、FDK AAC、LDAC/LHDC、TinyUSB 等组件组合分发。完整文本见 `LICENSE`、`LICENSES/GPL-3.0-EXCEPTIONS.md` 和 `LICENSES/`。

第三方组件保留各自许可，详见 `LICENSES/THIRD_PARTY_NOTICES.md`。商业分发仍需取得 BlueKitchen BTstack 商业许可，以及 AAC、LDAC、LHDC 相关专利或编解码器许可。

---

## English summary

USBPods S31 is an ESP32-S31 USB Bluetooth audio adapter. It exposes a USB
UAC2 sound card and streams A2DP to one headset at a time. Supported codecs:
SBC, AAC-LC, Apple AAC-ELD, LDAC 330/660/990 and LHDC V5 at
256/400/500/900/1000 kbps. Controller, BTstack and every encoder, including
LHDC, run on CPU1; USB, console and settings run on CPU0. LHDC at 192 kHz
supports 900/1000 kbps on CPU1 as a high-load configuration.
The TUI reports the
active PipeWire LHDC/LDAC accept per-slot manual sample rate and bit depth.
SBC/AAC/AAC-ELD take 48 kHz/16-bit from USB and resample internally when the
headset needs 44.1 kHz. No automatic host-source detection.
A zero-dependency browser WebUI and a curses TUI handle scanning, pairing,
four slots, per-slot codec and TX settings, and volume. Build at the repository
root with ESP-IDF 6.1.x:

```sh
git submodule update --init --recursive
rustup target add riscv32imafc-unknown-none-elf
cp user_code/tools/env/env_idf.example.sh user_code/tools/env/env_idf.sh
. user_code/tools/env/env_idf.sh
idf.py set-target esp32s31
idf.py build
```

This is a port of the personal project
[wasdwasd0105/USBPods-Pico2W](https://github.com/wasdwasd0105/USBPods-Pico2W).
The firmware source is GPL-3.0-only with the upstream GPLv3 section 7 link
exception. Third-party notices are in `LICENSES/THIRD_PARTY_NOTICES.md`.
Commercial distribution still requires the third-party licenses, including a
BlueKitchen BTstack license.
