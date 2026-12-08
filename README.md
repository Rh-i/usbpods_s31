# USBPods S31

ESP32-S31 USB 蓝牙声卡。电脑把它识别为 USB UAC2 声卡，固件通过 A2DP Source 把音频送到一副耳机。

## 主要功能

- ESP32-S31-WROOM-3，双核 RISC-V，USB High Speed，16 MB PSRAM，32 MB Flash
- BTstack A2DP Source，BR/EDR
- SBC、AAC-LC、Apple AAC-ELD、LDAC 330/660/990
- LHDC V5：normal 模式最高 500 kbps，lhdc-high 模式 900/1000 kbps
- LDAC 和 LHDC 的采样率、位深都支持 auto 或手动选择，手动值不会超过 USB 主机实际源流上限
- 4 个配对槽位，同一时间只连接一副耳机
- 每个槽位独立保存编码开关、LDAC 档位/格式、LHDC 码率/格式、TX 功率
- Linux curses TUI，中文界面，支持扫描、配对、切槽、编码和音量调整
- USB 复合设备：UAC2 + CDC 控制台 + HID 媒体键
- 固件不做重采样和位深转换，通过 USB 格式请求让主机切到编码需要的格式
- USB 格式上限：TUI 读取 PipeWire 当前输出流的实际 rate/format，通过 `usbcap` 告诉固件；固件不会请求高于该上限的格式。TUI 不在时以当前 USB 格式为上限
- normal 模式：Controller、BTstack 与 SBC/AAC-LC/AAC-ELD/LDAC/LHDC（最高 500 kbps）编码都在 CPU1
- lhdc-high 模式：Controller 与 BTstack 在 CPU0，LHDC 编码在 CPU1；只启用 LHDC 900/1000，不启用 AAC/SBC/LDAC/AAC-ELD
- lhdc-high 下耳机不接受当前 LHDC 格式时，自动写回 normal 并重启
- 模式切换写入 NVS，软重启后生效
- 耳机音量通过 AVRCP Absolute Volume 控制，并与 UAC2 Feature Unit 音量状态同步

## 构建

安装 ESP-IDF 6.1.x、Rust 工具链和组件管理器依赖：

```sh
git submodule update --init --recursive
rustup target add riscv32imafc-unknown-none-elf
export IDF_PATH=/path/to/esp-idf
. "$IDF_PATH/export.sh"
cd firmware
idf.py set-target esp32s31
idf.py build
idf.py -p /dev/ttyACM0 flash
```

`tools/env/env_idf.example.sh` 是可移植的环境脚本示例。本机的 `tools/env/env_idf.sh` 已被 `.gitignore` 忽略。

调试口是 USB Serial/JTAG（`303a:1001`）。产品 USB 是 `cafe:7015`，承载 UAC2、CDC 和 HID。

## TUI

```sh
python3 tools/usbpods_tui/usbpods_tui.py
python3 tools/usbpods_tui/usbpods_tui.py --list
```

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
- `b`：切换 normal / lhdc-high 核心模式，重启生效
- `h`：帮助
- `q`：退出

## 目录

```text
firmware/  ESP-IDF 工程：main、components、src、third_party
docs/      设计、移植、编解码器和硬件文档
tools/     Linux TUI 和环境脚本
LICENSES/  许可文本和第三方声明
```

更详细说明见 `docs/README.md` 和 `docs/layout.md`。

## 当前限制

- LHDC 192k/1000 仅在 lhdc-high 模式启用；编码器约占一个 CPU 核的 95%，属于编码器和硬件上限
- lhdc-high 只声明 LHDC；耳机不支持 LHDC 或当前格式时自动回 normal
- LDAC/LHDC 的实际采样率/位深不会超过 TUI 检测到的 USB 源流上限；TUI 不在时以当前 USB 格式为准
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

AirPods Pro 2 48k/16 的 AAC-ELD、AAC-LC、SBC CPU 与包率实测见 [docs/benchmarks/airpods-48k.md](docs/benchmarks/airpods-48k.md)。

Sony WF-1000XM4 96k/24 的 LDAC 330/660/990 CPU 与包率实测见 [docs/benchmarks/wf1000xm4-ldac-96k.md](docs/benchmarks/wf1000xm4-ldac-96k.md)。

normal 模式下 Controller、BTstack 和 SBC/AAC-LC/AAC-ELD/LDAC/LHDC 编码都在 CPU1。AAC-ELD 编码约 66%，加蓝牙部分约 76%–82%，CPU1 可放下。LHDC 在 normal 模式限制在 500 kbps。LDAC 和 LHDC 的采样率/位深可以在每个槽位里选 auto 或手动值。

lhdc-high 模式下 Controller 和 BTstack 回 CPU0，LHDC 编码独占 CPU1。192k/1000 编码约占 CPU1 的 95%，剩余余量很小。900 与 1000 使用相同的 5 ms 帧率，CPU 占用接近，不随码率明显下降。

## 致谢与许可

本工程是个人项目 [wasdwasd0105/USBPods-Pico2W](https://github.com/wasdwasd0105/USBPods-Pico2W) 的移植和衍生工程。上游项目和其 GPL-3.0 许可在此致谢。

固件源码采用 **GPL-3.0-only**，并附带上游的 GPLv3 第 7 条链接例外，允许与 BTstack、FDK AAC、LDAC/LHDC、TinyUSB 等组件组合分发。完整文本见 `LICENSE`、`LICENSES/GPL-3.0-EXCEPTIONS.md` 和 `LICENSES/`。

第三方组件保留各自许可，详见 `LICENSES/THIRD_PARTY_NOTICES.md`。商业分发仍需取得 BlueKitchen BTstack 商业许可，以及 AAC、LDAC、LHDC 相关专利或编解码器许可。

---

## English summary

USBPods S31 is an ESP32-S31 USB Bluetooth audio adapter. It exposes a USB
UAC2 sound card and streams A2DP to one headset at a time. Supported codecs:
SBC, AAC-LC, Apple AAC-ELD, LDAC 330/660/990 and LHDC V5. LHDC is capped at
500 kbps in normal mode; lhdc-high exposes only LHDC 900/1000 and falls back to
normal mode if the headset rejects it. The TUI reports the active PipeWire
source format to the firmware so LDAC/LHDC never request a higher USB format
than the host can actually feed. Both codecs also accept per-slot manual sample
rate and bit depth, clamped to that source ceiling.
A Linux curses TUI handles scanning, pairing, four slots, per-slot codec and TX
settings, and volume. Build with ESP-IDF 6.1.x:

```sh
git submodule update --init --recursive
export IDF_PATH=/path/to/esp-idf
. "$IDF_PATH/export.sh"
cd firmware
idf.py set-target esp32s31
idf.py build
```

This is a port of the personal project
[wasdwasd0105/USBPods-Pico2W](https://github.com/wasdwasd0105/USBPods-Pico2W).
The firmware source is GPL-3.0-only with the upstream GPLv3 section 7 link
exception. Third-party notices are in `LICENSES/THIRD_PARTY_NOTICES.md`.
Commercial distribution still requires the third-party licenses, including a
BlueKitchen BTstack license.
