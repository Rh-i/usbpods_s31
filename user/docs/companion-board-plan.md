# ESP32-S31 圆形副机硬件方案

## 总体结构

```text
S31
├── RGB565 IOMUX → 屏幕 FPC
├── I2C0 → 触摸
├── I2C1 → MPU6050 + TCA9535
├── SDMMC slot0 → SD 卡
├── I2S → 外部音频
├── UART1 → 外部设备
├── UART0 → CH343P → USB-C（烧录/日志）
├── HUSB（专用 40/41）→ USB-C（UAC2+CDC+HID+OTA / ROM USB-OTG 烧录）
├── XTAL_32K 0/1 → 32.768 kHz 晶振
└── ADC/GPIO → 电池、电源键、编码器、WS2812、背光
```

## 方案选择

| 项目 | 选择 |
|---|---|
| 屏幕 | RGB565 IOMUX 固定脚 |
| 烧录 | UART0+CH343P；HUSB ROM USB-OTG 双路径 |
| HUSB 功能 | UAC2+CDC+HID+OTA；不做 OTG Host |
| FUSB / 外部 JTAG | 不使用 |
| IO 扩展 | **TCA9535 + INT**（暂不使用 STM32L0） |
| 电源键 | MCU 内部上拉 |
| 拨轮 | A/B/S 全部 MCU |
| RTC | 单颗 32.768 kHz 晶振 |

## 引脚分配

| GPIO | 功能 |
|---|---|
| 0 / 1 | RTC 32.768 kHz 晶振 |
| 2 / 3 | 触摸 SCL / SDA |
| 4 / 5 | 触摸 INT / RST |
| 6 / 7 | 拨轮 A / B |
| 8–19 | RGB D0–D11 |
| 20–25 | SD CLK/CMD/D0–D3 |
| 33–36 | RGB D12–D15 |
| 37 / 38 / 39 | 预留（strap） |
| 40 | RGB PCLK |
| 41 | NC |
| 42 | 电源键（内部上拉） |
| 43 / 44 / 45 | RGB DE / HSYNC / VSYNC |
| 46 | WS2812 |
| 47 | 电池 ADC |
| 48 / 49 / 50 | I2S BCLK / WS / DIN |
| 51 / 52 | 外部 UART TX / RX |
| 53 / 54 | I2C SDA / SCL（MPU6050 + TCA9535） |
| 55 | 背光 PWM |
| 56 | 拨轮 S |
| 57 | TCA9535 INT |
| 58 / 59 | UART0 TX / RX → CH343P |
| 60 | 预留（strap） |
| 61 | BOOT |
| HUSB | 专用模块 40/41 |
| EN | 专用复位 |

## TCA9535 分配

| 扩展脚 | 功能 |
|---|---|
| P00 | 返回键 |
| P01 | 充电 CHG |
| P02 | 充电 PG |
| P03 | LCD RESET |
| P04–P17 | 空闲/可选 |

**GPIO 用量：50 / 54，剩余 37/38/39/60（均为 strap 脚）。**
