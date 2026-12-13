# TODO：Bluetooth 副机 + 小屏 LVGL

> 定位：不是主力 USBPods，而是一台蓝牙副机/桌面小屏播放器。
>
> 目标功能：
> - SD 卡本地音乐播放；
> - USB UAC / I2S 输入转发到蓝牙；
> - ≤640×480 小屏，LVGL 显示播放状态、蓝牙连接、音频状态、歌词、专辑图、
>   少量动效；低刷新即可，分辨率也可以降低；
> - 可独立工作，也可作为现有 USBPods 的补充设备。

现有 USBPods 固件可复用：USB UAC2、I2S 输入、A2DP Source、SBC/AAC/AAC-ELD/
LDAC/LHDC 编码器、音频 slot/pump、设置/NVS、双核任务布局、共享编码包池。
新增部分：SD/FATFS、音频解码、元数据/歌词/专辑图、LVGL 显示与 UI 状态机。

## 0. 屏幕接口结论

**推荐：QSPI（4 线）RGB565 面板，带 GRAM，优先 320×480 或 480×480。**
不要用并行 RGB 接口，除非以后要做全屏视频/高刷。

原因：

- “RGB565”是像素格式，不是接口；SPI、QSPI、并行 RGB 都能用 RGB565。
- QSPI 面板自带 GRAM，LVGL 只需要局部绘制缓冲：
  - 480×20 行 ×2 B = 19,200 B/缓冲，双缓冲约 38 KB 内部 RAM；
  - 640×20 行 ×2 B = 25,600 B/缓冲，双缓冲约 51 KB；
  - 不需要 640×480 全屏 framebuffer。
- 引脚少：CLK/CS/D0-D3/DC/RST/BL 约 8–10 根；并行 RGB 需要 16 位数据 +
  HSYNC/VSYNC/DE/PCLK 等 20+ 根。
- 不持续扫描 PSRAM：SPI/QSPI 只写变化区域，音频编码/解码不跟显示抢
  PSRAM 带宽。
- 640×480 若必须：QSPI 80 MHz 4 线全屏理论约 60 fps、实际约 30 fps；
  单线 SPI 全屏理论约 16 fps、实际约 10–15 fps。局部刷新更快，低刷新状态 UI 够用。
- 参考：320×480 单线 SPI 全屏约 20–25 fps；480×480 建议 QSPI；
  640×480 必须 QSPI 或更高时钟。
- 并行 RGB 在 S31 上可行（`fb_in_psram` + 内部 bounce buffer），但 640×480
  单帧 600 KB、双缓冲 1.2 MB PSRAM，且持续扫描占用 DMA/PSRAM；本用途不值得。

建议面板：3.5" 320×480 QSPI IPS、4.0" 480×480 QSPI IPS，或 2.1" 480×480
QSPI AMOLED，RGB565，带 GRAM；触摸可选（I2C 电容屏），至少保留一组按键/旋钮。

### 选型/Pinmux 注意（S31）

- QSPI 主 IOMUX 在 GPIO20–25（CLK/CS/D0–D3），**与 SDMMC slot0 冲突**
  （CLK=24、CMD=25、D0–D3=20–23）。二者不能同时用主 IOMUX：
  SD 改用 slot1（35–40），或 QSPI 用第二组 IOMUX（52–57，和 JTAG 共用），
  或 QSPI 走 GPIO matrix。先查模组 datasheet 再画板。
- `esp_lcd` 的 `quad_mode` 只对颜色数据生效；命令/参数仍是单线。
  选 SH8601/CO5300/AXS15231B 这类“1-line command + 4-line data”的控制器；
  要求 4-line 命令的 QSPI 屏需要自定义驱动。
- 80 MHz 是 SPI 源上限，不是 PCB/面板保证。640×480 RGB565 全屏理论
  约 15.4 ms（65 fps），480×20 局部刷新约 0.48 ms；单线 SPI 全屏约
  61.4 ms（16 fps）。bring-up 先用 40–60 MHz，再视信号质量提速。
- LVGL draw buffer **不要放 PSRAM**：SPI master 可能把它复制到内部临时
  DMA buffer，或与 PSRAM 带宽冲突；保持内部 SRAM。
- 真正的 640×480 QSPI 面板较少；优先 320×480 或 480×480。
- 并行 RGB 用 GPIO8–19 + 33–36 数据、40/43/44/45 同步（约 20 针），
  需要 600 KB/帧 PSRAM framebuffer + 内部 bounce buffer，持续 DMA；
  开 `CONFIG_PM_ENABLE` 时还会持有 no-light-sleep 锁。只适合高刷/视频，
  不适合本副机。

## 1. 板级与引脚

- [ ] 冻结屏幕型号：QSPI/SPI、分辨率、GRAM、RGB565、背光、触摸。
- [ ] 引脚表：QSPI CLK/CS/D0-D3/DC/RST/BL；SDMMC CMD/CLK/D0-D3；
      I2S BCLK/LRCK/DIN；USB D+/D-；按键/旋钮；电池 ADC；充电状态。
- [ ] 确认 SD 用 SDMMC 4-bit（优先）还是 SPI；屏幕与 SD 是否共用 SPI。
- [ ] 电源树：电池/充电/升压、背光、屏幕逻辑电平；音频只走蓝牙还是要本地 DAC。
- [ ] 分区表：app 4 MB、NVS、coredump、storage（缓存/OTA）。
- [ ] 确认 S31 的 QSPI LCD + PSRAM + SDMMC + I2S + USB 引脚不冲突。

验收：原理图/引脚表评审通过；屏幕 datasheet 明确 QSPI + GRAM + RGB565；
无引脚冲突；供电和背光电流满足。

## 2. 显示 + LVGL bring-up

- [ ] 接入 `esp_lcd` QSPI/SPI panel IO（`quad_mode` 或单线 SPI），面板初始化序列。
- [ ] LVGL 移植：tick、task、draw buffer（1/10 屏或 20 行）、partial refresh。
- [ ] 背光 PWM、旋转、RGB 顺序/镜像校准。
- [ ] UI 骨架：状态栏（蓝牙/编码/码率/电量）、Now Playing、进度条、
      歌词/专辑图占位、设置/列表页。
- [ ] 显示任务固定 CPU0；音频编码保持在 CPU1；UI 不阻塞音频。
- [ ] 监控：LVGL 任务栈、内部 heap、PSRAM、刷新帧率。

验收：小面积刷新 20–30 fps；全屏 6–10 fps；播放 LDAC 990/96/24 时
`push_drops=0`，UI 操作不引起音频卡顿；连续运行 1 小时内存不下降。

## 3. SD 卡与媒体库

- [ ] SDMMC 4-bit + FATFS 挂载；支持 FAT32，评估 exFAT。
- [ ] 热插拔/重新挂载；拔卡时停止播放并回到安全页面。
- [ ] 文件浏览/播放列表：目录、长文件名、排序、随机/循环。
- [ ] 元数据：MP3 ID3v2、FLAC Vorbis comment、WAV；标题/艺术家/专辑/时长。
- [ ] 专辑图提取（APIC/Picture），JPEG/PNG 解码为 RGB565，缓存到 PSRAM 或 SD。
- [ ] LRC 歌词查找与解析；无歌词时显示占位。
- [ ] 缓存：元数据/封面缓存，避免每次进页重新解码。

验收：1000+ 文件扫描不卡 UI；拔插卡安全；长文件名/中文正常；
封面 <200 ms 显示；歌词解析正确。

## 4. 解码与本地播放

- [ ] 解码器选型：
  - WAV/PCM（必需，最简单）；
  - MP3（minimp3/helix，优先）；
  - FLAC（dr_flac，优先）；
  - AAC/M4A（需解码器，评估 FDK 解码或 helix；工作量较大）；
  - 其他格式按需。
- [ ] 解码任务：CPU0 或独立任务；PCM ring buffer；控制播放/暂停/seek/上一首/下一首。
- [ ] 采样率/位深转换：文件 44.1/48/96/192 → 编码器输入率；需要重采样器，
      不能假设文件率等于蓝牙编码率。
- [ ] 与 A2DP 编码器对接：复用 `audio_slot`/pump 或新增 PCM source router。
- [ ] 播放状态机：idle/playing/paused/seeking/error；断电/拔卡/蓝牙断开处理。

验收：WAV/MP3/FLAC 各 30 分钟稳定；seek 后无爆音；切歌不卡顿；
CPU/内存有余量；LDAC/LHDC 高码率下不丢样。

## 5. USB UAC / I2S 输入与源切换

- [ ] 复用现有 UAC2 设备路径和 I2S 输入模式。
- [ ] 增加 PCM source router：SD / USB / I2S 三选一（或优先级）。
- [ ] 源切换淡入淡出/静音，避免爆音；蓝牙连接保持。
- [ ] USB 主机格式变化、I2S 时钟/采样率变化处理。
- [ ] UI 显示当前源、采样率、位深、码率。

验收：SD↔USB↔I2S 切换不重启、不爆音；蓝牙不断连；各源 30 分钟稳定。

## 6. UI 与交互

- [ ] 页面：Now Playing（封面/标题/进度/编码/码率/电量）、媒体库、
      蓝牙配对/设备、设置、歌词。
- [ ] 歌词滚动：按 LRC 时间轴，居中高亮；偏移校准。
- [ ] 专辑图：解码/缩放/圆角/占位；缓存。
- [ ] 动效：进度、页面切换、简单频谱（可选）；避免全屏高频动画。
- [ ] 输入：触摸/旋钮/按键；消抖；长按/双击；屏幕超时关闭。
- [ ] 语言/字体：中英文字体子集，放 flash 或 SD；注意 LVGL 字体内存。

验收：所有页面可导航；歌词同步 ±100 ms；封面/页面切换流畅；
触摸/按键无误触；屏幕关闭/唤醒正常。

## 7. 系统、电源与可靠性

- [ ] 电池电量/充电状态；低电提示/关机。
- [ ] 屏幕超时、背光调光、浅睡/唤醒；蓝牙保持连接策略。
- [ ] OTA/USB 烧录/SD 恢复；看门狗；coredump。
- [ ] 设置持久化（NVS）：音量、亮度、主题、EQ、上次播放位置。
- [ ] 工厂复位；SD 缓存清理。
- [ ] 蓝牙断开/重连、AVRCP、配对失败恢复。

验收：目标续航；断电/复位后设置和播放恢复合理；无 SD 损坏；
蓝牙异常可自恢复。

## 8. 内存预算（估算，bring-up 后实测修正）

内部 SRAM（当前优化后 USBPods：static 143 KB，free 176 KB，largest 108 KB）：

| 项目 | 估算 |
|---|---:|
| LVGL 任务栈 | 8–12 KB |
| QSPI draw buffer 双缓冲（480×20） | 约 38 KB |
| QSPI 驱动/DMA/队列 | 5–10 KB |
| 解码任务栈（MP3/FLAC） | 16–32 KB |
| SDMMC/FATFS | 8–16 KB |
| USB/I2S/蓝牙/编码器 | 复用现有，约 100+ KB |
| 余量目标 | ≥40–60 KB |

PSRAM（32 MB）：

| 项目 | 估算 |
|---|---:|
| LVGL heap | 256–512 KB |
| 专辑图缓存 | 2–8 MB |
| 元数据/歌词缓存 | 1–2 MB |
| 音频读缓冲/解码缓冲 | 1–2 MB |
| framebuffer | QSPI 不需要；并行 RGB 才需要 600 KB–1.2 MB |

原则：framebuffer 不进内部 RAM；LVGL heap 和封面缓存放 PSRAM；
draw buffer 优先内部；内部紧张时减到单缓冲/10 行，不要挤音频。

## 9. 测试矩阵

- 屏幕：颜色/旋转/镜像、局部刷新、撕裂、触摸校准、背光。
- SD：FAT32/exFAT、热插拔、1000 文件、长文件名、中文、拔卡播放。
- 文件：WAV/MP3/FLAC（后续 AAC/M4A）× 44.1/48/96/192 × 16/24 × 单/双声道。
- 蓝牙：SBC/AAC/LDAC/LHDC 耳机；连接/断开/重连/AVRCP；高码率长播。
- 输入：USB UAC 44.1/48/96/192、16/24；I2S 各率；源切换。
- UI：页面切换、歌词滚动、封面解码、动画、屏幕关闭/唤醒。
- 稳定性：1–4 小时长播；内存/CPU/温度；电池续航；断电恢复。

## 10. 待确认

- [ ] 最终屏幕：QSPI 还是 SPI？320×480、480×480 还是 640×480？触摸？
- [ ] 音频格式范围：只要 WAV/MP3/FLAC，还是必须 AAC/M4A/Opus？
- [ ] 本地扬声器/DAC 要不要，还是只走蓝牙？
- [ ] “接收 USB I2S”具体指 UAC 设备（PC 输入）还是 USB Host（U 盘）？
- [ ] 电池容量/目标续航/整机尺寸；是否需要充电管理。
- [ ] 是否保留 WebUI/console 作为调试/设置入口。
- [ ] 蓝牙编码范围（LDAC/LHDC 授权与耳机支持）。
- [ ] 按键/旋钮/触摸的具体数量和交互。
