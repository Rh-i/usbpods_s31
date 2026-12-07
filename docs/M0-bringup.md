# M0 板级 bring-up 记录

> 日期：2026-12-06
> 固件：`usbpods_s31` 初始骨架（system / board / app 分层）

## 1. 硬件

| 项目 | 实测/确认 |
| --- | --- |
| 模组 | ESP32-S31-WROOM-3 N32R16 |
| Flash | 32 MB（OpenOCD 自动识别 32768 KB；esptool 配置 `--flash-size 32MB`） |
| PSRAM | 16 MB（启动日志 `Adding pool of 16384K of PSRAM`，`SPI SRAM memory test OK`） |
| CPU | 双核 RISC-V，320 MHz（启动日志 `cpu freq: 320000000 Hz`） |
| WS2812 | GPIO37，1 颗（Kconfig `CONFIG_USBPODS_LED_GPIO`） |
| 烧录口 | USB Serial/JTAG，`/dev/ttyACM0`，`303a:1001` |
| 产品口 | USB 2.0 HS OTG（HUSB，另一个 Type-C） |
| 其他 | SD 卡槽、BOOT / RST |

## 2. 环境

| 项目 | 版本/路径 |
| --- | --- |
| ESP-IDF | v6.1.1，`/home/rh/.espressif/v6.1.1/esp-idf` |
| 工具链 | `riscv32-esp-elf` 15.2.0（`esp-15.2.0_20251204`） |
| Python venv | `/home/rh/.espressif/tools/python/v6.1.1/venv` |
| 环境脚本 | 工程根目录 `env_idf.sh` |
| 目标 | `esp32s31`（preview） |

构建：

```bash
. ./env_idf.sh
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

## 3. 烧录问题与修复

**现象**：VSCode ESP-IDF 扩展无法烧录 S31。

**根因**：另一个工作区（`/home/rh/AAA/ESP32/blink`）遗留的 OpenOCD 进程仍在运行，
配置为 `board/esp32p4-builtin.cfg`，占用 JTAG 端口 3333/4444；S31 的 JTAG 烧录
启动 OpenOCD 时报 `couldn't bind gdb to socket on port 3333`。

**处理**：

1. 结束残留 OpenOCD 进程；
2. VSCode `idf.flashType` 从 `JTAG` 改为 `UART`（esptool 走 `/dev/ttyACM0`）；
3. 验证两种方式均可用：
   - `idf.py -p /dev/ttyACM0 flash`；
   - `openocd -f board/esp32s31-builtin.cfg -c "program_esp ... 0x10000 verify reset exit"`。

## 4. M0 验收项

| 项 | 结果 |
| --- | --- |
| 从干净环境构建 | 通过（`set-target esp32s31` + `build`） |
| Flash 32 MB | 通过 |
| PSRAM 16 MB | 通过 |
| CPU 320 MHz | 通过 |
| WS2812 颜色循环 | 固件已运行，待目视确认 |
| USB HS 金丝雀（`usb_device_uac`） | **通过** |
| CDC 回环 | 待做 |
| USB 母线电流/峰值 | 待测 |

## 5. 启动日志（节选）

```text
I (579) cpu_start: cpu freq: 320000000 Hz
I (582) esp_psram: Adding pool of 16384K of PSRAM memory to heap allocator
I (588) system: USBPods S31 starting
I (588) system: chip: 2 core(s), revision 0, cpu 320 MHz
I (588) system: memory: flash 32 MB, psram 16 MB
I (589) system: reset reason: unknown
I (590) board: WS2812 ready on GPIO37, 1 pixel(s)
I (590) system: system running
```

## 6. USB HS 金丝雀实测（2026-12-06）

工程：`tools/canary/usb_uac`，使用 `espressif/usb_device_uac` v1.3.2（依赖 TinyUSB 0.19.0~3）。

| 项 | 结果 |
| --- | --- |
| 枚举 | `lsusb`：`303a:8000 Espressif ESP UAC Device` |
| 速率 | `/proc/asound/cards`：`Espressif ESP UAC Device at usb-...-2.3, high speed`（480 Mbit/s） |
| ALSA | `card 2: Device [ESP UAC Device], device 0: USB Audio` |
| 播放 | `speaker-test -D hw:2,0 -t sine -f 1000 -c 2 -l 1` 后，回调收到 732,280 字节 / 29,913 次，无断流 |
| 配置 | 48 kHz / 16 bit / 2 ch，无麦克风 |

结论：S31 HS OTG + TinyUSB + UAC2 播放链路成立；M1 可以按第 3 章做 UAC2+CDC+HID 复合描述符。

## 7. 待确认

- `reset reason: unknown`：首次上电/烧录复位路径的枚举值，后续用 RST 键与看门狗复位分别复测；
- WS2812 的实际颜色顺序（GRB/RGB）与亮度上限；
- HUSB/OTG 口的 VBUS 检测与 ESD 设计；
- 板载 SD 卡在 V1 不使用，引脚是否与 USB/PSRAM 冲突。
