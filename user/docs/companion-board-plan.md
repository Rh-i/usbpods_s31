# ESP32-S31 圆形副机硬件方案

版本：v0.1（2026-12-14）
目标：圆形小屏副机，SD 卡播放 / 电子书 / USB / I2S → 蓝牙，带电池。

## 1. 已定决策

- 使用 ESP32-S31（WT0132S31-S1 级别模组）。
- **RGB565 使用 IOMUX 固定脚**，不使用 GPIO matrix。
- **去掉 FUSB**，不使用原生 USB Serial/JTAG。
- **两条烧录路径**：

  1. UART0（GPIO58/59）+ CH343P → USB-C；
  2. HUSB（专用 40/41）ROM USB-OTG 下载。
- **HUSB 正常功能**：`UAC2 + CDC + HID + OTA` 复合设备，High-Speed；不做 OTG Host。
- **不需要外部 JTAG**。
- **RTC 只放一个 32.768 kHz 晶振**，接 GPIO0/1。
- **低速 IO 用带中断的 I2C IO 扩展器**（TCA9535 级别），不使用低功耗 MCU。
- 触摸与 MPU6050 使用两条独立 I2C 总线。

## 2. 总体结构

```text
                 ┌─────────────────────────────┐
  RGB565 FPC ────┤ IOMUX RGB + RESET           │
  Touch I2C  ────┤ I2C0                        │
  MPU/IO Exp ────┤ I2C1 + INT                  │
  SD 4-bit   ────┤ SDMMC slot0                 │
  I2S 3 线   ────┤ I2S                         │
  UART 外部  ────┤ UART1                       │
  CH343P USB ────┤ UART0 58/59                 │
  HUSB USB-C ────┤ USB OTG 专用 40/41          │
  Battery    ────┤ ADC + 充电检测 + 电源键     │
  RTC 32.768k────┤ XTAL_32K 0/1                │
                 └─────────────────────────────┘
```

## 3. GPIO 预算

| 功能           |     MCU GPIO | 备注                            |
| -------------- | -----------: | ------------------------------- |
| RGB565 IOMUX   |           20 | 16 数据 + PCLK/DE/HS/VS；RESET 在扩展器 |
| 触摸           |            4 | SCL/SDA/INT/RST，独立 I2C       |
| 背光 PWM       |            1 | MCU                             |
| LCD RESET      |            0 | IO 扩展 P03 输出                |
| 拨轮 A/B/S     |            3 | A/B/S 都接 MCU                  |
| 电源键         |            1 | MCU 内部上拉                    |
| WS2812         |            1 | MCU                             |
| SD 4-bit       |            6 | GPIO20–25                      |
| I2S            |            3 | BCLK/WS/DIN                     |
| 对外 UART      |            2 | 给其他设备                      |
| RTC 晶振       |            2 | GPIO0/1                         |
| 电池 ADC       |            1 | ADC1                            |
| MPU6050 I2C    |            2 | 与 IO 扩展共用                  |
| UART0 + CH343P |            2 | GPIO58/59                       |
| IO 扩展 INT    |            1 | GPIO57                          |
| BOOT           |            1 | GPIO61                          |
| HUSB           |            0 | 专用模块 40/41                  |
| **合计** | **50** | 54 个可用，剩 4 个              |

`GPIO37/38/39/60` 为剩余脚，但都涉及启动 strap，不能当普通安全余量使用。

## 4. 引脚分配

| GPIO   | 功能                  | 说明                               |
| ------ | --------------------- | ---------------------------------- |
| 0 / 1  | RTC 32.768 kHz 晶振   | XTAL_32K_N/P，固定                 |
| 2      | Touch SCL             | 独立触摸 I2C                       |
| 3      | Touch SDA             | 独立触摸 I2C                       |
| 4      | Touch INT             | 触摸中断                           |
| 5      | Touch RST             | 触摸复位                           |
| 6      | 拨轮 A                | MCU 内部上拉                       |
| 7      | 拨轮 B                | MCU 内部上拉                       |
| 8–19  | RGB D0–D11           | IOMUX                              |
| 20–25 | SD CLK/CMD/D0–D3     | SDMMC slot0                        |
| 33–36 | RGB D12–D15          | IOMUX；原 FUSB 脚                  |
| 37     | 预留                  | JTAG 源选择 strap                  |
| 38     | 预留                  | IDF 标 boot select，保守处理       |
| 39     | 预留                  | IDF 标 boot select，保守处理       |
| 40     | RGB PCLK              | IOMUX；不是 HUSB 的模块 pin 40     |
| 41     | NC                    | 未引出                             |
| 42     | 电源键                | **MCU 内部上拉**，无外部上拉 |
| 43     | RGB DE                | IOMUX                              |
| 44     | RGB HSYNC             | IOMUX                              |
| 45     | RGB VSYNC             | IOMUX                              |
| 46     | WS2812                | RMT                                |
| 47     | 电池 ADC              | ADC1_CH5，分压到 ≤3.3V            |
| 48     | I2S BCLK              | GPIO matrix                        |
| 49     | I2S WS                | GPIO matrix                        |
| 50     | I2S DIN               | GPIO matrix                        |
| 51     | 对外 UART TX          | UART1                              |
| 52     | 对外 UART RX          | UART1                              |
| 53     | MPU SDA + IO 扩展 SDA | I2C1                               |
| 54     | MPU SCL + IO 扩展 SCL | I2C1                               |
| 55     | 背光 PWM              | LEDC/PWM                           |
| 56     | 拨轮按下 S            | MCU 内部上拉                       |
| 57     | IO 扩展 INT           | 开漏输入，内部/外部上拉            |
| 58     | UART0 TX              | → CH343P RXD                      |
| 59     | UART0 RX              | ← CH343P TXD                      |
| 60     | 预留                  | boot strap                         |
| 61     | BOOT                  | 下载模式按键                       |

HUSB 的 USB_DP/DM 使用模组专用 40/41，不占 GPIO；GPIO40 和模组 pin 40 不是同一个东西。

## 5. RGB565 IOMUX

```text
D0–D7   = GPIO8–15
D8–D11  = GPIO16–19
D12–D15 = GPIO33–36
PCLK    = GPIO40
DE      = GPIO43
HSYNC   = GPIO44
VSYNC   = GPIO45
RESET   = IO 扩展 P03（默认下拉/RC 保持复位）
```

注意：

- GPIO36（D15）是 VDD_SPI strap，复位时必须有确定高电平；
- GPIO40（PCLK）是启动敏感脚，需要按 strap 要求处理；
- GPIO33/34 原本是 USB Serial/JTAG pad；去掉 FUSB 后用作 LCD D12/D13；
- 全部使用 IOMUX，直连时序最好，不走 GPIO matrix；
- 屏幕 FPC 附近加 ESD，RGB 总线按短、等长、完整地参考布线；
- 背光 PWM 独立走 GPIO55，避免和 RGB 数据线并行长距离。

## 6. 烧录与调试

### 6.1 UART0 + CH343P

```text
CH343P TXD → GPIO59（S31 RXD）
CH343P RXD → GPIO58（S31 TXD）
CH343P DTR/RTS → 三极管 → EN / BOOT
CH343P USB-C → 电脑
```

- CH343P 3.3V I/O；
- 支持最高 6 Mbps，S31 UART0 最高 5 Mbaud；
- 实际烧录建议 **921600 / 1152000**，失败降到 921600；
- 也可作为日志/控制台输出；
- DTR/RTS 自动下载电路不需要额外 MCU GPIO。

### 6.2 HUSB

正常启动：

```text
HUSB = UAC2 + CDC + HID + OTA（Device，High-Speed 480 Mbps）
```

烧录：

```text
GPIO61 BOOT 拉低 → 复位/上电
ROM 进入 Joint Download
HUSB 枚举为 USB-OTG 下载设备
esptool / idf.py 通过 HUSB 烧录
```

- 不连接 FUSB，不需要原生 USB Serial/JTAG；
- HUSB 不做 OTG Host，不需要 5V 升压和 VBUS 输出；
- OTA 通过 CDC 或自定义接口实现，属于正常启动路径；
- 如果启用 Secure Boot / Flash Encryption，需要确认 ROM USB-OTG 下载是否仍可用。

## 7. IO 扩展（带中断）

使用 **TCA9535**（16-bit I2C GPIO 扩展，带 INT）：

```text
SDA = GPIO53（与 MPU6050 共用）
SCL = GPIO54（与 MPU6050 共用）
INT = GPIO57（开漏输出，接 MCU 外部中断）
VDD = 3.3V
```

分配：

| 扩展器引脚 | 功能                | 方向 |
| ---------- | ------------------- | ---- |
| P00        | 返回键              | 输入 |
| P01        | 充电 CHG            | 输入 |
| P02        | 充电 PG             | 输入 |
| P03        | LCD RESET           | 输出 |
| P04        | SD 卡检测（可选）   | 输入 |
| P05        | PMIC IRQ（可选）    | 输入 |
| P06        | 状态灯/其他（可选） | 输出 |

要求：

- 输入加必要的外部上拉/下拉；按钮接 GND；
- INT 为开漏低有效，MCU GPIO57 配置上拉/下降沿中断；
- 中断服务里读取输入寄存器清中断，再做消抖；
- 电源键保持 GPIO42 + MCU 内部上拉，不接外部上拉，也不放到扩展器；
- 不把拨轮 A/B/S、电源键、WS2812、I2S、UART、RGB、ADC 放到扩展器；
- LCD RESET 放扩展器时，P03 加默认下拉/RC，保证扩展器未初始化前屏幕保持复位；
- GPIO57 不是 LP/RTC 脚，扩展器 INT 可以用于运行期和 light sleep，**不能直接做 deep-sleep 唤醒**。

## 8. 电源

- 3.7V 单节锂电池 + 充电管理；
- 充电器 CHG/PG 接 IO 扩展；
- 电池电压经分压接 GPIO47，确保最大电压 ≤3.3V；
- 硬开关直接断电池；
- 软件电源键接 GPIO42，内部上拉，按下拉低；
- 3.3V 主电源给 S31、屏幕、SD、传感器；
- CH343P 和 HUSB 的 USB 5V 做电源合路/防反灌；
- 不做 HUSB OTG Host，因此不需要 5V 升压和 VBUS 负载开关；
- 屏幕背光如需要升压，单独按屏规格设计，并由 GPIO55 PWM 控制。

## 9. RTC

- 只使用一个 32.768 kHz 晶振，接 GPIO0/1；
- 两颗负载电容按晶振 CL 计算，典型 10–22 pF；
- 晶振靠近芯片，短走线，下面和周围不走高速信号；
- 远离 RGB FPC、USB、DC-DC、天线；
- 不使用摄像头时，GPIO0/1 只给 RTC 晶振；
- 不再增加第二个 RTC 晶振或外部 RTC 芯片。

## 10. 圆形 PCB 布局建议

- 建议 4 层板：顶层器件/短走线，内层完整 GND，电源层；
- RGB565 IOMUX 总线从模组到 FPC 短距离、等长、少过孔；
- PCLK 尽量短，数据线可串 22Ω 左右阻尼电阻；
- 触摸 I2C 和 MPU/扩展器 I2C 分开走，避免长距离平行；
- SD 20–25 走线短，CLK 远离模拟/晶振；
- 32.768k 晶振做局部包地；
- CH343P 和 HUSB 的 USB 差分线按 USB 规则走，加 ESD；
- 电池、充电、升压远离晶振和 RGB FPC；
- 所有 strap 脚（36/37/38/39/40/60/61）预留测试点，便于检查复位电平。

## 11. 启动与烧录流程

1. **首次烧录**：UART0 + CH343P，`idf.py -p /dev/ttyUSBx flash`；
2. **备用烧录**：GPIO61 拉低复位，HUSB USB-OTG，`esptool`/`idf.py`；
3. **正常运行**：HUSB 复合设备，UAC2 音频 + CDC 控制 + HID + OTA；
4. **OTA**：通过 HUSB CDC/自定义接口更新应用；
5. 不连接 FUSB，不连接外部 JTAG。

## 12. 验证清单

- [ ] 上电复位 strap 电平：36/37/38/39/40/60/61；
- [ ] CH343P 自动下载 + 串口日志；
- [ ] HUSB ROM USB-OTG 烧录；
- [ ] HUSB 正常枚举：UAC2 + CDC + HID + OTA；
- [ ] RGB565 480×854 显示、无花屏/撕裂；
- [ ] 触摸 I2C、INT、RST；
- [ ] TCA9535 INT、按键、CHG/PG 读取；
- [ ] 拨轮 A/B/S 三路 MCU 输入；
- [ ] SD 4-bit 读写；
- [ ] I2S 192k/24 输入；
- [ ] 对外 UART 通信；
- [ ] 电池 ADC 精度；
- [ ] 32.768k RTC 计时；
- [ ] 电源键内部上拉、硬开关、充电切换。

## 13. 与 WT9932S31-TINY 开发板的差异

本方案按**自定义圆形板**设计。若直接使用 WT9932S31-TINY 开发板：

- GPIO33/34 只接到 FUSB，不在排针上；
- GPIO19 固定板载 WS2812，不在排针上；
- GPIO0/1 用于 DVP SCCB，不是 RTC 晶振；
- GPIO46–57 在未焊接的 U5 DVP 排针上；
- HUSB J1 不能对外提供 5V；
- 没有电池充电电路。

开发板只适合验证 HUSB、屏幕和基本 IO，最终电池/RTC/扩展器方案需要自定义底板。

## 14. 待确认

- 充电管理芯片/PMIC 型号、CHG/PG 电平；
- 触摸控制器型号和 I2C 地址；
- 屏幕 FPC 具体线序和背光升压要求；
- 32.768k 晶振 CL 和负载电容；
- TCA9535 地址和输入上下拉；
- 是否需要扩展器 INT 做 light-sleep 唤醒；
- 是否保留 GPIO58/59 测试点用于 UART0 备份。

## 15. 可选：用 STM32L0 替代 TCA9535

可以使用 STM32L0 作为低功耗协处理器，但它是“可选升级”，当前默认方案仍是 TCA9535：

| 项目 | TCA9535 | STM32L0 |
|---|---|---|
| 接口 | I2C 53/54 + INT57 | I2C 53/54 + INT57（或 UART） |
| 低速 IO | 16 路，按键/充电/复位 | 自身 GPIO，可接编码器/电源键/充电 |
| 固件 | 不需要 | 需要固件、SWD 下载 |
| 上拉 | 输入按需外部上拉 | MCU 内部上拉可配 |
| deep-sleep | INT 不能直接唤醒 S31 | 可经 LP 脚/EN 唤醒 S31 |
| 成本/复杂度 | 低 | 较高 |

建议：

- 只需要按键、充电状态、LCD RESET：继续用 TCA9535 + INT；
- 如果要把 **拨轮 A/B/S、电源键、返回键、充电** 都交给协处理器，并需要低功耗唤醒：
  - 可用 STM32L0（如 STM32L031/L051，32-pin 级别）；
  - 挂在 I2C 53/54，INT 接 GPIO57；
  - 电源键用 STM32L0 内部上拉，不接外部上拉；
  - 释放 S31 的 GPIO6/7（编码器）、GPIO56（拨轮 S）、GPIO42（电源键）等脚；
  - 释放出来的 GPIO6/7 是 LP 脚，可作为 S31 deep-sleep 唤醒线；
  - STM32L0 需要 3.3V 常电、SWD 测试点（SWDIO/SWCLK/NRST/GND）和独立固件。
