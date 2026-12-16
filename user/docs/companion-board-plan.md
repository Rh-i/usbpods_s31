# ESP32-S31 方屏副机硬件方案

## 1. 总体结构

```text
ESP32-S31-WROOM-3 / WT0132S31-S1
├── RGB565 并行接口（IOMUX） ── 方屏 FPC
├── I2C0 ────────────────────── 屏幕触摸（GPIO2/3 + INT GPIO4）
├── I2C1 ────────────────────── MPU6050 + TCA9555（GPIO53/54，共享总线）
├── TCA9555 INT ─────────────── GPIO57（开漏中断输入）
├── SDIO slot0 ──────────────── SD 卡（GPIO20–25）
├── I2S0 ────────────────────── 外部音频输入（GPIO48/49/50，GPIO matrix）
├── UART1 ───────────────────── 外部设备通信（GPIO51/52）
├── UART0 ───────────────────── CH343P → USB-C（烧录/日志）
├── HUSB 专用 USB ───────────── USB-C（UAC2+CDC+HID+OTA / ROM USB-OTG 烧录）
├── GPIO6 / GPIO7 ───────────── 电源键（内部上拉，LP 唤醒）/ PWR_HOLD
├── GPIO47 ──────────────────── 电池分压 ADC（≤3.3 V）
├── GPIO55 ──────────────────── 屏幕背光 PWM
└── GPIO0/1 ─────────────────── 32.768 kHz RTC 晶振
```

完整的 64-pin 符号位置、每个引脚的矩阵类型（M/F/G/S/D）和模块卡片见
[pinout.html](pinout.html)。本文与页面中的引脚分配保持一致。

## 2. 方案选择

| 项目 | 选择与理由 |
|---|---|
| 屏幕 | RGB565 并行，使用 LCD IOMUX 固定引脚；不通过 GPIO matrix 换脚，保证时序 |
| 屏幕形状 | 方屏；不按圆屏布局做异形 UI/外壳假设 |
| 烧录 | 双路径：UART0 + CH343P（普通串口烧录/日志）和 HUSB ROM USB-OTG；两条路径互不占 GPIO |
| HUSB 功能 | 产品口复用 UAC2 + CDC + HID + OTA；不做 OTG Host，不实现 FUSB 外部 PHY |
| 外部 JTAG | 不使用；调试脚（pad JTAG 54–57）保留给烧录备注，不额外占扩展器 |
| 低速 IO | TCA9555 16-bit I2C 扩展器 + INT（GPIO57），I2C 地址 0x20–0x27 |
| 电源键 | 软电源键：GPIO6 内部上拉、LP 可唤醒；短按休眠/唤醒，长按关机 |
| 负载保持 | GPIO7 = PWR_HOLD，直接控负载开关/PMIC 使能，不放到扩展器 |
| 拨轮 | A/B/S 接 TCA9555 P05/P06/P07，通过 INT 读取；若快速旋转丢步，把 A/B 改到备用 GPIO5/42 |
| 指示灯 | 普通 LED，接 TCA9555 P10；不使用 WS2812（原固件的 GPIO19/37 可释放） |
| RTC | 单颗 32.768 kHz 晶振接 GPIO0/1 |
| 电池检测 | GPIO47 ADC1 输入，电阻分压限制在 ≤3.3 V |

## 3. S31 引脚分配

当前 MCU GPIO 用量：**46 已分配 + 8 空闲 + 8 保留/NC = 62**（模块另有 EN、3V3/GND、
USB 专用脚和 ANT 等非 GPIO）。

| GPIO | 功能 | 类型/说明 |
|---|---|---|
| 0 / 1 | RTC 32.768 kHz 晶振 N/P | 固定 RTC 脚，单晶振方案 |
| 2 / 3 | 触摸 I2C0 SCL / SDA | 可矩阵，需上拉 |
| 4 | 触摸 INT | 可矩阵 |
| 5 | 空闲 | 可作拨轮 A/B 备用 |
| 6 | 电源键 | 内部上拉，LP 可唤醒；短按休眠/唤醒 |
| 7 | PWR_HOLD | 控负载开关/PMIC；长按关机时释放 |
| 8–19 | RGB565 D0–D11 | LCD IOMUX 固定 |
| 20–25 | SD slot0 D0–D3 / CLK / CMD | SDIO 固定 IOMUX |
| 26–32 | 模块内部 Flash（不引出） | 保留，不可作 GPIO |
| 33 / 34 | RGB565 D12 / D13 | LCD IOMUX；原 USB Serial/JTAG pad，本方案不使用 FUSB，调试口改走 UART0/外部烧录 |
| 35 / 36 | RGB565 D14 / D15 | 固定 IOMUX；GPIO36 为 VDD_SPI strap，复位保持高/勿拉低 |
| 37 / 38 / 39 | 空闲（strap） | 37 = JTAG select，38/39 = IDF boot select；保守保持高/勿强拉 |
| 40 | RGB565 PCLK | LCD IOMUX；启动敏感，复位电平注意 |
| 41 | NC | 未引出 |
| 42 | 空闲 | 可作拨轮 A/B 备用 |
| 43 / 44 / 45 | RGB565 DE / HSYNC / VSYNC | LCD IOMUX |
| 46 | 空闲 | 可作拨轮 A/B 备用 |
| 47 | 电池 ADC | ADC1_CH5，分压 ≤3.3 V |
| 48 / 49 / 50 | I2S0 BCLK / WS / DIN | 外部音频输入；I2S 无固定 IOMUX，走 GPIO matrix |
| 51 / 52 | UART1 TX / RX | 外部设备通信；GPIO matrix |
| 53 / 54 | I2C1 SDA / SCL | MPU6050 + TCA9555，需上拉 |
| 55 | 屏幕背光 PWM | LEDC |
| 56 | 空闲 | 可作拨轮 A/B 备用 |
| 57 | TCA9555 INT | 开漏中断输入；启用内部/外部上拉 |
| 58 / 59 | UART0 TX / RX | → CH343P RXD/TXD（烧录/日志） |
| 60 | 空闲（strap） | boot strap，保持高/勿强拉 |
| 61 | BOOT 键 | 下载 strap；拉低复位进入 ROM 下载 |
| HUSB | 专用 USB_DP / USB_DM | 模块专用脚 40/41（64-pin 符号 33/34），不占 GPIO |
| EN | 复位 | 专用 CHIP_PU，低有效，内部上拉 |

空闲安全 GPIO：**5、42、46、56**（37/38/39/60 为 strap，不作普通安全余量）。

## 4. TCA9555 分配

I2C1 地址范围 0x20–0x27（A0–A2 按板级需要配置）；INT 为开漏输出到 GPIO57。

| 扩展脚 | 功能 | 方向 | 备注 |
|---|---|---|---|
| P00 | 返回键 BACK | 输入 | 按键到 GND |
| P01 | 充电 CHG | 输入 | 充电器状态，开漏/按充电 IC 极性 |
| P02 | 充电 PG | 输入 | 充电电源良好 |
| P03 | LCD RST | 输出 | 屏幕复位 |
| P04 | 触摸 RST | 输出 | 触摸控制器复位 |
| P05 | 拨轮 A | 输入 | 经 INT 读取，非 1 ms 轮询主路径 |
| P06 | 拨轮 B | 输入 | 同上；丢步可移到 GPIO5/42 |
| P07 | 拨轮 S（按下） | 输入 | 同上 |
| P10 | 普通 LED | 输出 | 状态指示；限流电阻 |
| P11 | 预留按钮 1 | 输入 | 按键到 GND |
| P12 | 预留按钮 2 | 输入 | 按键到 GND |
| P13 | SD 检测 | 输入 | 可选 |
| P14 | PMIC IRQ | 输入 | 可选 |
| P15 | CH343P VBUS 检测 | 输入 | 可选 |
| P16 / P17 | 空闲 | — | 未分配 |

注意：TCA9555 上电默认输入；固件初始化时再配置方向。I2C 总线与 MPU6050 共享，需确认
两端上拉和地址不冲突。

## 5. 电源键与 PWR_HOLD

- 轻触开关一端接 GPIO6、另一端到 GND；GPIO6 使用 MCU 内部上拉，可加小 RC 消抖。
- 短按：休眠/唤醒；GPIO6 是 LP GPIO，可作为低功耗唤醒源。
- 长按：固件释放 GPIO7 `PWR_HOLD`，负载开关/PMIC 断电。
- 开机：按键先使能电源，MCU 启动后把 GPIO7 拉高锁存；硬切断开关仍可独立断电。
- 电池电压经电阻分压接入 GPIO47，确保最高电压 ≤3.3 V。

## 6. 供电、CH343P 与烧录

```text
USB-C (UART/LOG)  ── VBUS 5V ── ESD/保险 ── 合路/理想二极管 ── 系统 5V
       │
       └── CH343P（VDD=5V，VIO=3.3V；DTR/RTS→EN/BOOT；TXD/RXD↔GPIO58/59）

USB-C (HUSB)      ── VBUS 5V ── ESD/保护 ── 合路/理想二极管 ── 系统 5V
       └── HUSB 专用 USB_DP/DM（模块 40/41）
```

- 两路 USB-C 的 CC 均用 5.1 kΩ Rd 下拉；VBUS 通过理想二极管/负载开关防反灌合路，
  避免同时插入时互相倒灌。
- CH343P 的 DTR/RTS 接 EN/BOOT 自动下载网络；VIO 接 3.3 V，UART 电平匹配。
- 可选 VBUS 检测接 TCA9555 P15，用于固件区分当前使用的烧录/供电路径。
- 烧录路径：
  1. UART0（GPIO58/59）经 CH343P 的 USB-C；
  2. HUSB 进入 ROM USB-OTG 下载模式（BOOT/复位操作）。
- 不实现 FUSB 外部 PHY、不做 OTG Host；外部 JTAG 不作为必需调试路径。

## 7. 设计检查清单

- [ ] RGB565 数据/控制全部使用 LCD IOMUX，未混用 GPIO matrix。
- [ ] GPIO33/34 用作 LCD D12/D13 后不接受 USB Serial/JTAG 调试；确认 UART0 烧录可用。
- [ ] GPIO37/38/39/60 的 strap 复位电平未设计成下拉/强驱动。
- [ ] TCA9555 地址、I2C 上拉、INT 上拉与 MPU6050 总线共享已核对。
- [ ] 两路 USB VBUS 防反灌和 CC 电阻已核对；CH343P 与 HUSB 5V 合路安全。
- [ ] 电池分压、背光 PWM 电平与 LCD/触摸复位上电时序已核对。
- [ ] TCA9555 P16/P17 与备用 GPIO 5/42/46/56 保留在原理图测试点中。

## 8. LVGL / 480×854 显存与刷新方案（待实现）

屏幕固定为 RGB565 并行 + LCD IOMUX（无 MIPI DSI），用 `esp_lcd_new_rgb_panel`；内部 Flash
只放只读字库/图片，像素刷新缓冲放内部 SRAM/PSRAM。LHDC 下当前最紧的内部连续块约 88 KiB
（90,112 B）；480×854 RGB565 单帧 819,840 B、双帧 1,639,680 B，全屏帧缓冲必须放 PSRAM。
AAC 修复后各 codec slot arena 上限：LDAC 49,152 B、LHDC 46,080 B、AAC 16,384 B、
AAC-ELD 11,520 B、SBC 8,192 B。

### 方案 A：PSRAM 直接 scanout + 内部刷新缓冲（默认）

- RGB LCD：`fb_in_psram=1`，先验证 `bounce_buffer_size_px=0` 直接 DMA scanout；PSRAM 放
  **2 帧**（1,639,680 B）或 **3 帧**（2,459,520 B，driver 上限 3）；LVGL `LV_COLOR_DEPTH=16`、
  脏区局部刷新，`LV_DISPLAY_RENDER_MODE_PARTIAL`；LVGL heap 放 PSRAM（建议 2 MiB）。
- 内部 SRAM（允许较多占用；启动时 `heap_caps_aligned_alloc(64B, ..., INTERNAL|DMA)` 一次性分配，常驻）：

| 项目 | 大小 | 说明 |
|---|---:|---|
| LVGL 内部刷新缓冲（双条带） | 2 × 480×16×2 = **30,720 B（30 KiB）** | 局部脏区渲染 + DMA2D flush 到 PSRAM 帧缓冲 |
| LVGL 任务栈 | 6,144 B（6 KiB） | 固定 CPU0 低优先级（1/2） |
| LCD 驱动/DMA 描述符/TCB 预留 | 4,096–5,120 B（4–5 KiB） | 以实测为准 |
| 内部新增合计 | 约 **40 KiB** | 88 KiB 最大块剩约 48 KiB，贴近 LDAC 49,152 B 边界，需实测各 codec 重连 |

- 若代码重连出现连续块不足，LVGL 条带回退为 **2 × 480×12 = 23,040 B（22.5 KiB）**（内部合计
  约 33.5 KiB，剩余约 54.5 KiB），或把 draw buffer 移到 PSRAM；LVGL 任务与刷新默认 20–30 fps。
- 局部 flush 可用 `esp_lcd_rgb_panel_enable_dma2d()` / PPA / DMA2D；全屏刷新走 PSRAM 全帧缓
  冲区。全屏 30 fps PSRAM 带宽约 24.6 MB/s 写 + 24.6 MB/s 读。

### 方案 B：尽量占 PSRAM（宽裕配置）

| PSRAM 项目 | 规格 | 合计 |
|---|---:|---:|
| RGB565 扫描帧缓冲 | 3 × 819,840 B | 2,459,520 B（2.35 MiB） |
| LVGL 全屏渲染缓冲 | 2 × 819,840 B | 1,639,680 B（1.56 MiB） |
| LVGL 全屏合成/截图缓冲 | 1 × 819,840 B | 819,840 B（800.6 KiB） |
| LVGL heap | 2 MiB | 2,097,152 B |
| 图片/字体解码缓存 | 4 MiB | 4,194,304 B |
| **PSRAM 合计** | — | **约 10.7 MiB**（可扩 heap 4 MiB + 缓存 8 MiB 至约 17 MiB） |

内部 SRAM 使用方案 A 的 **双 480×16（30 KiB）刷新缓冲 + 6 KiB 栈 + 4–5 KiB 驱动预留**，
约 40 KiB；全屏/过渡使用 PSRAM 全屏缓冲，局部快速刷新使用内部刷新缓冲。PSRAM 总空闲约
33.4 MB，音频 PSRAM 包池 91,136 B 不受影响。

### 方案 C：RGB 必须用内部 bounce buffer（备选）

- IDF RGB 驱动要求 `fb_size % bb_size == 0`（854 行只能整除 7/14），禁止 8/10 行；EOF ISR
  会用 CPU `memcpy` 从 PSRAM 帧缓冲拷到内部 bounce：整帧 819,840 B/帧，30 fps 约 24.6 MB/s、
  60 fps 约 49.2 MB/s，建议刷新率先限 30 fps 并实测 CPU0/LHDC 丢样。
- 内部预算（LVGL draw buffer 改放 PSRAM，例如 2 × 480×16×2 = 30,720 B PSRAM）：

| 项目 | 大小 | 说明 |
|---|---:|---|
| RGB bounce buffer ×2（14 行） | 2 × 480×14×2 = **26,880 B（26.25 KiB）** | 854/14=61 块/帧，推荐（如预算紧可用 7 行 13,440 B） |
| LVGL 任务栈 | 6,144 B（6 KiB） | CPU0 |
| LCD 驱动/DMA/TCB 预留 | 4,096–5,120 B（4–5 KiB） | 实测调整 |
| 内部合计（14 行 / 7 行） | **约 36.25 / 23.1 KiB** | 88 KiB 下分别剩约 51.75 / 64.9 KiB，给 codec arena 留足 |

- 优先级：先测 **方案 A（无 bounce 直接 scanout）**；直接 scanout 稳定时不用 bounce（省 CPU0
  ISR 与内部 RAM）。出现异常或需更高 PCLK/刷新率时再切 **方案 C（14 行 bounce + 30 fps +
  LVGL draw buffer 放 PSRAM）**；方案 B 用于想要宽松 PSRAM 缓冲/扩展资源缓存时。
