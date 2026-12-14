# ESP32-S31 圆形副机硬件方案

## 总体结构

```text
S31
├── RGB565 IOMUX → 屏幕 FPC
├── I2C0 → 屏幕触摸
├── I2C1 → 类 MPU6050 + IO 扩展芯片 TCA9535
├── SDMMC slot0 → SD 卡
├── I2S → 外部音频输入
├── UART1 → 外部设备通信
├── UART0 → CH343P → USB-C（烧录/日志/供电）
├── HUSB（专用 40/41）→ USB-C（UAC2+CDC+HID+OTA / ROM USB-OTG 烧录）
├── XTAL_32K 0/1 → 32.768 kHz 晶振
└── 电源键 + PWR_HOLD → 电池/负载开关
```

## 方案选择

| 项目             | 选择                                  |
| ---------------- | ------------------------------------- |
| 屏幕             | RGB565 IOMUX 固定脚                   |
| 烧录             | UART0+CH343P；HUSB ROM USB-OTG 双路径 |
| HUSB 功能        | UAC2+CDC+HID+OTA；不做 OTG Host       |
| FUSB / 外部 JTAG | 不使用                                |
| IO 扩展          | TCA9535 + INT                         |
| 电源键           | 软电源键：短按休眠/唤醒，长按关机     |
| 拨轮             | A/B/S 接 TCA9535                      |
| 指示灯           | 普通 LED，接 TCA9535                  |
| RTC              | 单颗 32.768 kHz 晶振                  |

## S31 引脚分配

| GPIO         | 功能                               |
| ------------ | ---------------------------------- |
| 0 / 1        | RTC 32.768 kHz 晶振                |
| 2 / 3        | 触摸 SCL / SDA                     |
| 4            | 触摸 INT                           |
| 5            | 预留                               |
| 6            | 电源键（内部上拉，LP 唤醒）        |
| 7            | PWR_HOLD（负载开关保持）           |
| 8–19        | RGB D0–D11                        |
| 20–25       | SD CLK/CMD/D0–D3                  |
| 33–36       | RGB D12–D15                       |
| 37 / 38 / 39 | 预留（strap）                      |
| 40           | RGB PCLK                           |
| 41           | NC                                 |
| 42           | 预留                               |
| 43 / 44 / 45 | RGB DE / HSYNC / VSYNC             |
| 46           | 预留                               |
| 47           | 电池 ADC                           |
| 48 / 49 / 50 | I2S BCLK / WS / DIN                |
| 51 / 52      | 外部 UART TX / RX                  |
| 53 / 54      | I2C SDA / SCL（MPU6050 + TCA9535） |
| 55           | 背光 PWM                           |
| 56           | 预留                               |
| 57           | TCA9535 INT                        |
| 58 / 59      | UART0 TX / RX → CH343P            |
| 60           | 预留（strap）                      |
| 61           | BOOT                               |
| HUSB         | 专用模块 40/41                     |
| EN           | 专用复位                           |

## TCA9535 分配

| 扩展脚   | 功能                     | 方向 |
| -------- | ------------------------ | ---- |
| P00      | 返回键                   | 输入 |
| P01      | 充电 CHG                 | 输入 |
| P02      | 充电 PG                  | 输入 |
| P03      | LCD RESET                | 输出 |
| P04      | 触摸 RST                 | 输出 |
| P05      | 拨轮 A                   | 输入 |
| P06      | 拨轮 B                   | 输入 |
| P07      | 拨轮 S                   | 输入 |
| P10      | 普通 LED                 | 输出 |
| P11      | 预留按钮 1               | 输入 |
| P12      | 预留按钮 2               | 输入 |
| P13      | SD 检测（可选）          | 输入 |
| P14      | PMIC IRQ（可选）         | 输入 |
| P15      | CH343P VBUS 检测（可选） | 输入 |
| P16–P17 | 空闲                     | —   |

拨轮走 TCA9535 INT 读取；若快速旋转出现丢步，把 A/B 移回预留的 GPIO5/42。

**S31 GPIO 用量：46 / 54，剩余 5/37/38/39/42/46/56/60。**
其中 37/38/39/60 是 strap 脚。

## 电源键

- 轻触开关到 GND，GPIO6 内部上拉，RC 消抖。
- 短按：休眠/唤醒；GPIO6 是 LP 脚，可唤醒。
- 长按：关机；GPIO7 `PWR_HOLD` 释放负载开关/PMIC 使能。
- 开机：按键使能电源，MCU 启动后拉高 PWR_HOLD。
- 硬开关仍可独立切断电池。

## CH343P 供电

- USB-C VBUS 5V → 保险/ESD → 理想二极管/电源合路。
- CH343P VDD 接 5V，VIO 接 3.3V。
- 与 HUSB 5V 防反灌/优先合路。
- USB-C CC 用 5.1k Rd；DTR/RTS 接 EN/BOOT 自动下载。
- 可选 VBUS 检测接 TCA9535 P15。
