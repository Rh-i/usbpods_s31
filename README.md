# USBPods S31

ESP32-S31（WROOM-3 N32R16）单芯片 USB 蓝牙声卡。目标形态：

- USB 复合设备：UAC2 声卡 + CDC ACM 控制台 + HID 消费类媒体键；
- 电脑播放的 48 kHz / 16 bit / 立体声 PCM 经 USB 进入，编码成 SBC / AAC-LC 后由经典蓝牙 A2DP Source 送到耳机；
- 耳机 AVRCP 按键经 HID 回传电脑，电脑音量/静音经 AVRCP 绝对音量回传耳机；
- 无屏、无 Wi-Fi，USB 母线供电。

移植方案见 [docs/11-S31移植方案.md](docs/11-S31移植方案.md)。RP2350 原始工程的完整副本在
`/home/rh/AAA/Obsidian/MP4/RP2350B/USBPods-Pico2W`；本工程内的原始板级文件在
`third_party/rp2350-reference/`，原始文档在 `docs/rp2350/`。

## 当前状态

| 里程碑 | 状态 | 说明 |
| --- | --- | --- |
| M0 板级 bring-up | **通过** | 32 MB Flash / 16 MB PSRAM / 320 MHz；WS2812（GPIO37）；USB HS 金丝雀 480M + 播放正常 |
| M1 USB 复合设备 | **基本通过** | `cafe:7015`；UAC2 播放、CDC 10 KB 回环、HID 枚举；Windows/HID 按键待测 |
| M2 BTstack Classic | **通过** | v1.8.3 + VHCI；HCI up、inquiry 正常 |
| M3 SBC 端到端 | **进行中** | S31 引擎 + slot/泵/RTP/AVDTP 已编译；等耳机复测出声 |
| M4 AAC-LC | **进行中** | FDK 编码器子集构建；自测 4.25 ms/帧；耳机协商待测 |
| M5 产品化 | **基本通过** | CDC 控制台（help/status/stats/scan/list/pair/forget/codec/vol/reboot）+ NVS 持久化；LED/EVT 待做 |
| M6 稳定性 | 未开始 | flush/PB 标定、长跑 |

## 目录

```text
usbpods_s31/
├─ code/                      库源码（包含路径只有 code/）
│  ├─ bsp/                    ESP-IDF 外设封装（led / usb_phy / …）
│  ├─ service/                系统、控制台、设置、诊断
│  │  └─ system/              Status、system_init/system_start
│  ├─ device/                 协议与设备逻辑（BTstack 传输、codec、UAC2）
│  ├─ tasks/                  FreeRTOS 任务体
│  └─ algorithm/              纯算法（V1 暂空）
├─ main/                      ESP-IDF 宿主入口
│  ├─ app_main.cpp            启动顺序：system_init → board_init → app_init → system_start
│  ├─ app/                    业务任务创建
│  └─ board/                  board_cfg（板级实例）与 board_init
├─ components/                IDF 组件（btstack_config、fdk-aac，后续加）
├─ third_party/               上游源码（btstack、fdk-aac、ldacBT、lhdcv5）
│  ├─ patches/                第三方补丁（BTstack USBPods 补丁）
│  └─ rp2350-reference/       RP2350 板级文件与旧 main.c（不参与构建）
├─ docs/                      移植方案、bring-up 记录、rp2350/ 原始文档
├─ tools/                    脚本、canary 工程
└─ reference/                 原始仓库入口说明（源码在 Obsidian 路径）
├─ partitions.csv             32 MB Flash 分区表
├─ sdkconfig.defaults         公共默认值
└─ sdkconfig.defaults.esp32s31  S31 板级默认值
```

分层规则沿用 M0BSP / ICBSP：`algorithm`、`bsp` → `service` → `device` → `tasks`，上层可包含下层，
反向禁止；新代码用 C++20（`code/` 内写全子目录 include，如 `"bsp/bsp_led.hpp"`），
从 RP2350 移植的 C 内核（`btstack_avdtp_source.c`、`codec_*`、`uac.c`）保留 C，
通过 `extern "C"` 接口接入。

## 硬件

| 项目 | 配置 |
| --- | --- |
| 模组 | ESP32-S31-WROOM-3 N32R16：32 MB Flash + 16 MB PSRAM，双核 RISC-V 320 MHz |
| 板载灯 | WS2812，GPIO37，1 颗 |
| 调试/烧录 | 独立 USB Serial/JTAG（Type-C），枚举为 `/dev/ttyACM0` |
| 产品 USB | USB 2.0 HS OTG（另一个 Type-C，HUSB） |
| 其他 | SD 卡槽、BOOT / RST 按键、排针 |

## 构建与烧录

```bash
. ./env_idf.sh

idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

> 烧录必须用 **USB Serial/JTAG** 那个 Type-C，不是 HUSB/OTG 产品口。
> 如果 VSCode 的 ESP-IDF 扩展点烧录失败，先检查是否有旧的 OpenOCD 进程占着 3333/4444 端口；
> 当前 `idf.flashType` 已设为 `UART`，用 esptool 烧录不依赖 OpenOCD。

## 构建环境（2026-12-06）

- ESP-IDF v6.1.1，`IDF_PATH=/home/rh/.espressif/v6.1.1/esp-idf`
- 工具链 `riscv32-esp-elf` 15.2.0
- 目标 `esp32s31`（preview target）
- PSRAM：S31 只支持 8-line 模式，当前 200 MHz

## 许可

沿用上游 USBPods 的 GPL-3.0-only + 第 7 条链接例外；BTstack、FDK-AAC、AAC 专利等
独立许可要求见移植方案第 12 章。
