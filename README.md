# USBPods S31

ESP32-S31（WROOM-3 N32R16）单芯片 USB 蓝牙声卡。电脑通过 USB 播放 **96 kHz / 24 bit**
立体声 PCM：LDAC 路径原样使用 96k/24；SBC/AAC 路径在固件里降采样到 48k/16。
编码后由经典蓝牙 A2DP Source 送到耳机；耳机 AVRCP 按键回传为 USB HID 消费类媒体键。

当前版本在原有 SBC/AAC 基础上增加了：

- **4 个固定耳机配对槽位**：保存 4 副耳机的 MAC、名称和链路密钥，界面里自主选择配对/连接；
  同一时间只连接 1 副耳机；
- **Linux Python3 TUI**：扫描、配对、切换槽位、断开、忘记、重命名、查看状态与 NVS 占用；
- **Sony LDAC**：96k/24 S24 输入，330/660/990 kbps、支持 AUTO/ABR 自动码率；
- **实时遥测**：USB 格式、编码采样率/码率、是否达到 990 上限、CPU0/CPU1 占用、TX 功率；
- **TX 功率可配**：固定 4/8/12/18 dBm 或自动（芯片范围 -18..+18 dBm）；
- **机器可读控制台事件**：`EVT SCAN` / `EVT SCAN_END` / `EVT STATE` / `EVT PAIR`。

> 本 README 只声明已经实测的状态：SBC、AAC-LC 在 AirPods Pro 2 上已完成长期测试。
> LDAC 已在 WF-1000XM4 上验证：96k/24 输入下 330/660/990 均可稳定；990 由 core0
> 独立编码任务支撑（CPU0 约 67%），BTstack 只在 core1 发送。远距离 330 最稳。
> LHDC / aptX / Apple AAC-ELD 尚未接入，见文末“后续待办”。

---

## 1. 硬件

| 项目 | 配置 |
| --- | --- |
| 模组 | ESP32-S31-WROOM-3 N32R16：32 MB Flash + 16 MB PSRAM，双核 RISC-V 320 MHz |
| 产品 USB | USB 2.0 HS OTG（HUSB／产品 Type-C）：UAC2 声卡 + CDC ACM 控制台 + HID |
| 调试/烧录 | 独立 USB Serial/JTAG（另一个 Type-C）：`303a:1001`，枚举为 `/dev/ttyACM*` |
| 板载灯 | WS2812，GPIO37，1 颗 |
| 其他 | SD 卡槽、BOOT / RST 按键、排针 |

两个 USB 口**不要混用**：

| 口 | VID:PID | 用途 | 控制台命令 |
| --- | --- | --- | --- |
| 产品口（HUSB） | `cafe:7015` | UAC2 播放、CDC 控制台、HID | 可用（CDC 控制台） |
| 调试口（USB Serial/JTAG） | `303a:1001` | `idf.py monitor`、烧录 | 不可用（只是 ESP 日志） |

设备编号会随插拔顺序变化，按 VID:PID 识别，不要硬编码 `/dev/ttyACM0`。

---

## 2. 快速开始

```bash
cd /home/rh/usbpods_s31
. ./env_idf.sh            # IDF 6.1.1，riscv32-esp-elf 15.2.0，target esp32s31
idf.py build
idf.py -p /dev/ttyACM1 flash   # 用调试口 303a:1001，按实际枚举修改
```

启动 TUI：

```bash
python3 tools/usbpods_tui/usbpods_tui.py            # 自动发现 cafe:7015
python3 tools/usbpods_tui/usbpods_tui.py --list     # 只列串口
python3 tools/usbpods_tui/usbpods_tui.py --port /dev/ttyACM0
```

TUI 需要终端（curses），Python ≥ 3.10，**不需要 pyserial/textual/rich**。串口权限不足时：

```bash
sudo usermod -aG dialout,plugdev "$USER"   # 重新登录
```

当前构建产物约 1.26 MB，4 MB factory 分区剩余约 70%。

---

## 3. 4 槽位耳机管理

### 3.1 模型

- 固定槽位 **1 ~ 4**，每个槽位保存一副耳机：MAC + 名称 + “上次使用”标记；
- 链路密钥由 BTstack TLV 保存在 NVS `BTstack` namespace，槽位表不复制密钥；
- **同一时间只连接 1 副耳机**（`MAX_NR_AVDTP_CONNECTIONS = 1`）；
- 开机只自动连接“上次使用的槽位”（`cur`）；失败就停在 idle，不擅自连别的耳机；
- 切换槽位：先断开当前耳机，收到断开事件后延迟 500 ms 再连接目标槽位；
- 用户主动 `disconnect`：断开后不自动重连；
- 耳机侧主动断开：重连当前槽位最多 3 次，失败后停在 idle；
- 同一 MAC 配对到新槽位时自动搬移，旧槽位清空，名称保留；
- 首次升级：槽位表为空时，自动把旧 `settings.saved[]` 的前 4 条导入槽位 1~4，
  现有 AirPods 配对直接变成槽位 1，链路密钥继续可用。

### 3.2 开机流程

```text
app_main
  system_init
  settings_init            NVS "usbpods"/"cfg"（原有配置 blob）
  pair_slots_init          NVS "usbpods"/"slots"（4 槽位表）
  board_init -> app_init -> system_start
        │
        └─ btstack_task（core 1）
             HCI_STATE_WORKING
               pair_slots_cur() 有效 -> 500 ms 后直连槽位 MAC
               失败重试最多 6 次 -> emit EVT STATE idle（不扫描）
```

### 3.3 切换流程

```text
connect <n>
  ├─ 已连接同一槽位：no-op
  ├─ 已连接其他槽位：
  │    pending_slot = n
  │    gap_disconnect(handle)
  │    HCI_EVENT_DISCONNECTION_COMPLETE
  │      -> 500 ms 后 slot_connect_handler
  │      -> a2dp_source_connect_addr(slot.mac)
  └─ 未连接：500 ms 后直接连接
        │
        ACL -> SSP/认证/加密（保留 AirPods workaround）
        -> AVDTP signaling -> SEP 发现 -> 配置 codec
        -> 媒体 L2CAP -> START -> 编码泵
```

切换过程中的“断开等待”有 3 秒兜底；连接失败重试 3 次；都失败则 idle，不自动扫描。

### 3.4 控制台协议

控制台位于**产品口 CDC ACM**，115200 只是名义波特率；输入以 `\n` 结尾，单行 ≤128 B，
输出 `\r\n`。命令大小写敏感。

| 命令 | 说明 |
| --- | --- |
| `help` | 命令列表 |
| `status` | `status: connected=.. handle=.. slot=.. mac=.. codec=.. vol=.. stream=.. playing=..` |
| `stats` | `tx_pkts` / `push_drops` |
| `metrics` | CPU0/CPU1、USB 采样率/位深、编码采样率、实时 kbps、LDAC 模式、TX 功率 |
| `store` | NVS 统计与槽位/链路密钥占用估算 |
| `slots` | 4 行 `SLOT <n> used=.. cur=.. mac=.. name=..` |
| `scan` | 手动扫描约 13 秒；只上报，不自动连接/保存 |
| `connect <1-4>` | 连接槽位（自动断开当前）；空槽返回 `ERR slot` |
| `pair <1-4> <mac>` | 配对到槽位；成功点 = AVDTP signaling up，异步 `EVT PAIR n ok/err` |
| `pair <mac>` | 旧格式，兼容；直接连接指定 MAC |
| `forget <1-4>` | 清槽位 + 删除链路密钥；当前连接会断开 |
| `forget <mac>` | 旧格式，兼容 |
| `rename <1-4> <name>` | 修改槽位显示名 |
| `list` | 原有 MRU 列表（`settings.saved[]`） |
| `codec aac on\|off` | 下一次连接是否启用 AAC-LC；SBC 永远可用 |
| `codec ldac on\|off` | 下一次连接是否启用 LDAC；SBC 永远可用 |
| `ldac auto\|330\|660\|990` | 设置 LDAC 码率；`auto` 为 ABR 自动码率；运行中的流实时切换，下次连接也沿用 |
| `txpower auto\|<dBm>` | 设置新 ACL 的 TX 功率；`auto` 使用芯片全范围 |
| `disconnect` | 用户主动断开，之后不自动重连 |
| `vol <0-127>` | AVRCP 绝对音量 |
| `factory` | 擦除整个 NVS 分区并重启（无确认，TUI 默认不提供） |
| `reboot` | 保存设置并重启 |

异步事件：

```text
EVT SCAN <mac> major=<n> <name>
EVT SCAN_BEGIN
EVT SCAN_END
EVT STATE state=<idle|connecting|connected|disconnecting> slot=<n> mac=<mac> codec=<SBC|AAC|none> vol=<n>
EVT PAIR <n> connecting|ok|err
```

名称字段在行末，允许空格；TUI 按 `name=` 后的剩余部分解析。控制台任务的 BTstack
调用目前沿用原有“控制台任务直接调用”的方式；后续如需更高并发稳定性，可改为
`btstack_run_loop_execute_on_main_thread()` 投递（见“已知限制”）。

### 3.5 TUI

启动：

```bash
python3 tools/usbpods_tui/usbpods_tui.py
```

界面（全中文）：

```text
USBPods S31  /dev/ttyACM0  [已连接]
槽位 2  MAC AC:80:0A:32:37:A7  编码 LDAC  LDAC 660  音量 100  码流 1
USB 96k/24bit/2ch  编码 96k  流 660kbps / 上限 990  CPU0 30%  CPU1 48%  TX 12dBm
配对槽位（焦点）              扫描结果
> 1   AirPods Pro 2 ...        （按 s 开始扫描）
  2 * WF-1000XM4 ...
  3   （空）
  4   （空）
存储：NVS 已用 110/2016 条，空闲 1906；槽位表 164 B；链路密钥约 134 B
日志
[Tab]切换 [↑↓]选择 [1-4]槽位 [Enter]选槽/配对 [g]连接 [d]断开 [f]忘记 [r]改名 [c]AAC [l]LDAC [k]LDAC开关 [t]TX功率 [s]扫描 [h]帮助 [q]退出
```

**首次配对一副新耳机（先选槽位，再选扫描结果）**

1. 让耳机进入配对模式（长按耳机/充电盒按键，指示灯快闪）；
2. 启动 TUI，按 `s` 开始扫描（约 13 秒），扫描结果出现在右侧；
3. 按 `1`~`4` 选择要保存的槽位；
4. 在槽位上按 `Enter`：左侧标题变成“配对槽位（目标 n）”，焦点自动跳到右侧扫描结果；
5. 用 `↑/↓` 在扫描结果里选中耳机；
6. 按 `Enter` 配对；如果该槽位已有耳机，会提示“按 y 确认覆盖”；
7. 成功后日志显示“配对到槽位 n 成功”，槽位保存名称/MAC，并自动连接；
8. 名称不对时按 `r` 重命名；想取消配对选择按 `Esc`。

**切换耳机**

1. 按 `1`~`4` 选中目标槽位；
2. 按 `g` 连接；固件自动断开当前耳机，再连接目标耳机；
3. 状态栏依次显示“断开中 / 连接中 / 已连接”。

**日常操作**

| 按键 | 作用 |
| --- | --- |
| `1`~`4` | 选择槽位 |
| `↑` / `↓` | 移动选择 |
| `Tab` | 在槽位 / 扫描结果之间切换焦点 |
| `Enter` | 在槽位：选定配对槽位并跳到扫描结果；在扫描结果：配对到已选槽位 |
| `g` | 连接当前槽位（切换已配对耳机） |
| `s` | 扫描约 13 秒 |
| `p` | 快捷配对：当前槽位 + 选中的扫描设备 |
| `Esc` | 取消配对选择 |
| `d` | 断开当前耳机（之后不自动重连） |
| `f` | 忘记当前槽位（按 `y` 确认，会删除链路密钥） |
| `r` | 重命名当前槽位 |
| `c` | 切换 AAC 开/关（下次连接生效） |
| `l` | 切换 LDAC 码率 自动/330/660/990（运行中生效） |
| `k` | 开关 LDAC（下次连接生效） |
| `t` | 切换 TX 功率 自动/18/12/8/4 dBm（下次连接生效） |
| `i` | 立即刷新 |
| `h` | 打开中文帮助 |
| `q` | 退出 |

说明：

- 自动发现 `cafe:7015` 产品口，打开后显式拉高 DTR（否则固件会清空 CDC TX 环）；
- 中文名称按显示宽度截断/补齐（`unicodedata.east_asian_width`）;
- 串口拔出/重枚举时显示“离线”并每 2 秒尝试重连；
- `factory` 等破坏性命令不在 TUI 提供快捷入口。

---

## 4. 配对信息存储成本

### 4.1 NVS 布局

NVS 分区：`partitions.csv` 中 `nvs`，偏移 `0x9000`，大小 `0x10000` = **64 KB**（16 个 4 KB 页，
约 2016 个 entry）。

| 数据 | NVS namespace / key | 有效负载 |
| --- | --- | --- |
| USB/用户配置（原有） | `usbpods` / `cfg` | `user_settings_t` 单 blob（约 458 B） |
| 4 槽位配对表（新增） | `usbpods` / `slots` | `pair_slot_table_t` = **164 B** |
| 链路密钥（BTstack） | `BTstack` / `42544Cxx` | 每条 `link_key_nvm_t` = 27 B |

槽位表结构（packed）：

```c
magic(4) + version(1) + cur(1) + count(1) + reserved(1) = 8 B
slot[4] × { mac(6) + name(32) + used(1) } = 4 × 39 = 156 B
合计 164 B
```

### 4.2 实际占用估算

| 项目 | 有效数据 | NVS 实际（含 32 B entry 头 + key） |
| --- | ---: | ---: |
| 4 槽位表 | 164 B | 约 205 B |
| 4 条链路密钥 | 4 × 27 = 108 B | 约 4 × 67 = 268 B |
| **合计** | **约 272 B** | **< 1 KB** |

- 占 64 KB NVS 分区 **< 1.6%**；
- NVS 页 4 KB（有效约 3836 B/页）；槽位/密钥只在配对、切换、重命名、忘记时写入；
- NVS 页擦写寿命按 100k 次估算，每日 100 次切换也可用数十年；
- 实测（当前 1 个槽位 + 1 条密钥 + 原有配置）：`store` 输出
  `nvs_used=104 nvs_free=1912 nvs_total=2016 entries=25 slots=164 linkkeys_est=67`。

`store` 的 `entries` 是 `usbpods` namespace 已用 entry 数；`slots` 是槽位表 blob 大小；
`linkkeys_est = 已用槽位数 × 67 B`（27 B 数据 + NVS 开销的保守估算）。

---

## 5. 代码地图

### 5.1 根目录

| 路径 | 作用 | 参与构建 |
| --- | --- | --- |
| `CMakeLists.txt` | ESP-IDF 工程入口 | 是 |
| `main/` | 宿主入口、任务创建、板级配置 | 是 |
| `code/` | 固件库源码（BSP/service/device/tasks/algorithm） | 是（部分文件） |
| `components/` | IDF 组件：`btstack`、`btstack_config`、`fdk-aac` | 是 |
| `third_party/` | 上游源码：BTstack、FDK-AAC、ldacBT、lhdcv5、补丁、RP2350 参考 | 部分（GLOB） |
| `managed_components/` | IDF 组件管理器下载的 TinyUSB、led_strip | 是（构建时自动管理） |
| `docs/` | 移植方案、bring-up、调试记录、RP2350 原始文档 | 否 |
| `experiments/` | Bluedroid 对照实验工程（独立） | 否 |
| `tools/canary/` | USB UAC2 金丝雀工程（独立） | 否 |
| `tools/usbpods_tui/` | Linux TUI | 否（主机侧） |
| `partitions.csv` | 32 MB Flash 分区表 | 是 |
| `sdkconfig.defaults*` | 构建默认配置 | 是（首次配置） |
| `sdkconfig` | 本地生成配置（`.gitignore`） | 是（本地） |
| `env_idf.sh` | 导入 ESP-IDF 环境 | 否 |
| `dependencies.lock` | IDF 组件依赖锁定 | 是 |
| `.clang-format` / `.clangd` / `.vscode/` | 格式化、clangd、VS Code | 否 |
| `build/` | 构建产物（`.gitignore`） | 生成物 |

更完整的“根目录每一项是什么 + 合并/重组建议”见
[docs/00-根目录与整理方案.md](docs/00-根目录与整理方案.md)。

### 5.2 `main/`

| 文件 | 作用 |
| --- | --- |
| `main/app_main.cpp` | 启动顺序：`system_init → settings_init → pair_slots_init → board_init → app_init → system_start` |
| `main/app/app.cpp` | 创建 status_led / usb / btstack（core1）/ console / settings 任务 |
| `main/board/board_cfg.hpp` | 板级实例（LED 等） |
| `main/board/board_init.cpp` | 板级初始化 |
| `main/CMakeLists.txt` | 显式 SRCS 列表（新增/删除源文件必须改这里） |
| `main/Kconfig.projbuild` | 工程 Kconfig |
| `main/idf_component.yml` | 组件依赖声明 |

### 5.3 `code/`（库源码，包含路径只有 `code/`）

| 文件 | 作用 | 参与 S31 构建 |
| --- | --- | --- |
| `bsp/bsp_led.cpp/.hpp` | WS2812 状态灯 | 是 |
| `bsp/legacy/pico_w_led_stub.c` | RP2350 LED/settings shim 的 S31 空实现 | 是 |
| `bsp/legacy/pico_w_led.c/.h` | RP2350 CYW43 LED 原实现 | 否 |
| `service/console/console.c/.h` | S31 CDC 行命令控制台 + 槽位命令/事件 | 是 |
| `service/console/console_rp2350.c` | RP2350 单键菜单控制台 | 否 |
| `service/settings/settings.c/.h` | NVS `usbpods/cfg` 单 blob，200 ms 防抖 | 是 |
| `service/settings/pair_slots.c/.h` | **新增**：NVS `usbpods/slots` 4 槽位表 | 是 |
| `service/settings/settings_rp2350.c` | RP2350 Flash journal 原实现 | 否 |
| `service/system/system.cpp/.hpp` | 系统初始化/启动 | 是 |
| `service/system/status_code.hpp` | `Status` 返回码 | 是 |
| `service/system/version.h` | 版本号 | 是 |
| `service/system/pico_compat.c/.h` | FreeRTOS 下的 pico-sdk 兼容层（queue 等） | 是 |
| `device/bt/btstack_avdtp_source.c/.h` | **S31 A2DP Source 引擎**：AVDTP/RTP/编码泵/槽位状态机 | 是 |
| `device/bt/btstack_avdtp_source_rp2350.c` | RP2350 完整引擎参考（4411 行） | 否 |
| `device/bt/btstack_hci.c/.h` | RP2350 HCI/扫描列表/配对参考 | 否 |
| `device/bt/btstack_port.c/.h` | `btstack_init()` + `btstack_main()` 包装 | 是 |
| `device/bt/a2dp_engine.h` | 编码器/传输共享上下文 | 是 |
| `device/bt/codec/codec.h` | `codec_ops_t` 统一接口 | 是 |
| `device/bt/codec/codec_registry.c` | 优先级注册表（当前 AAC → SBC） | 是 |
| `device/bt/codec/codec_sbc.c` | SBC 编码器 | 是 |
| `device/bt/codec/codec_aac.c` | AAC-LC（FDK-AAC） | 是 |
| `device/bt/codec/codec_aaceld.c` | Apple AAC-ELD（未注册） | 否 |
| `device/bt/codec/codec_ldac.c` | Sony LDAC（已接入，依赖 ldacBT） | 是 |
| `device/bt/codec/codec_lhdc.c` | LHDC V5（未编译） | 否 |
| `device/bt/codec/codec_fdk.h` | FDK 辅助接口 | 是 |
| `device/bt/aosp/a2dp_vendor_ldac_constants.h` | AOSP LDAC 常量 | 否 |
| `device/bt/future/btstack_hfp_battery.c/.h` | HFP 电池 SLC（未编译） | 否 |
| `device/bt/stubs/usbpods_stubs.c` | Full 功能空实现（AAP/relay/WebHID/HCI shim） | 是 |
| `device/bt/stubs/btstack_aap.h` 等 | 未启用功能的接口声明 | 头文件 |
| `device/usb/uac2.c/.h` | UAC2 声卡、音量/静音、USB 回调 | 是 |
| `device/usb/usb_descriptors.c/.h` | USB 设备/配置/字符串描述符，`cafe:7015` | 是 |
| `device/usb/usb_serial.c/.h` | CDC 非阻塞 TX/RX 环 | 是 |
| `device/usb/tusb_config.h` | TinyUSB 配置（UAC2+CDC+HID） | 是 |
| `device/usb/rp2350/` | RP2350 TinyUSB UAC 原实现 | 否 |
| `device/usb/future/uac1_*` | UAC1 personality（未编译） | 否 |
| `tasks/btstack_task.cpp` | BTstack run loop（core1，优先级 10） | 是 |
| `tasks/usb_task.cpp` | TinyUSB `tud_task_ext` 轮询 | 是 |
| `tasks/console_task.c` | CDC RX 字符交给 console | 是 |
| `tasks/settings_task.c` | 每 50 ms `settings_tick()` | 是 |
| `tasks/status_led_task.cpp` | 状态灯任务 | 是 |
| `tasks/task.hpp` | 任务声明 | 是 |
| `algorithm/legacy/resamp44.*` | 44.1 kHz 重采样（未编译） | 否 |

### 5.4 `components/`

| 目录 | 作用 |
| --- | --- |
| `components/btstack` | GLOB 编译 `third_party/btstack` 的 Classic 源；S31 VHCI 传输、ESP32 TLV、桩 |
| `components/btstack_config` | `btstack_config.h`：HCI/AVDTP/L2CAP/AVRCP 连接池、链路密钥数 |
| `components/fdk-aac` | GLOB 编译 FDK-AAC 编码器子集（`HAVE_AAC_FDK=1`） |
| `components/ldac` | 编译 `third_party/ldacBT` 的 `ldaclib.c` + `ldacBT.c`（`HAVE_LDAC=1`） |

### 5.5 `third_party/`

| 目录 | 作用 | 许可 |
| --- | --- | --- |
| `btstack/` | BlueKitchen BTstack **v1.8.3**（git submodule，commit `51e11ce`） | 见 `btstack/LICENSE` |
| `fdk-aac/` | Fraunhofer FDK AAC 编码器子集 | Fraunhofer FDK AAC License + `NOTICE` |
| `ldacBT/` | Sony libldac + ldacBT（由 `components/ldac` 编译） | Apache-2.0 |
| `lhdcv5/` | LHDC V5 Rust 编码器（未编译，`target/` 不入库） | Apache-2.0 |
| `patches/` | **RP2350 参考补丁**（flush/SSRC/L2CAP/HFP/AVDTP 诊断）；S31 工作树未应用 | 随上游 |
| `rp2350-reference/` | RP2350 板级文件与旧 main（不参与构建） | 随上游 |

### 5.6 `experiments/`、`tools/`、`docs/`

| 路径 | 作用 |
| --- | --- |
| `experiments/bluedroid_a2dp_source/` | ESP-IDF 官方 Bluedroid A2DP Source 示例；用于 `docs/S31-BT-debug.md` 的对照实验，独立工程 |
| `tools/canary/usb_uac/` | M0 USB HS UAC2 金丝雀工程，独立构建 |
| `tools/usbpods_tui/` | 本版本新增的 Linux TUI |
| `docs/11-S31移植方案.md` | 4151 行完整移植方案（与 `docs/rp2350/11-S31移植方案.md` 重复） |
| `docs/M0-bringup.md` | 板级 bring-up、USB HS 金丝雀 |
| `docs/M1-usb-composite.md` | USB 复合设备枚举/描述符/CDC/HID |
| `docs/M3-M5-status.md` | SBC/AAC/控制台里程碑状态 |
| `docs/S31-BT-debug.md` | AirPods 连接失败排查全过程与最终 workaround |
| `docs/codec-support-plan.md` | 多编解码器接入计划 |
| `docs/编码规范评审.md` | 编码风格评审 |
| `docs/00-根目录与整理方案.md` | 根目录逐项说明与后续合并/重组建议 |
| `docs/rp2350/` | RP2350 原始工程文档（参考） |

---

## 6. 运行时数据流

```text
USB 主机 96 kHz/24 bit/立体声（S24_3LE，612 B/ms）
  │  1 ms 等时 OUT
  ▼
TinyUSB UAC2 回调（usb_task）
  ▼
usbpods_usb_pcm_rx_s24()
  ├─ LDAC：原样进入 24-bit slot（128 samples/slot）
  └─ SBC/AAC：2:1 降到 48k + 24→16 bit，再进 16-bit slot
  ▼
BTstack 任务 audio_pump
  ▼
codec_registry（LDAC → AAC-LC → SBC）
  ├─ LDAC：core0 编码任务（S24、96k、128 samples/encode LSU、RTP timestamp += 256/帧）
  │        编码包队列 → core1 BTstack 发送；ABR 可 990→660→492→396→330
  ├─ SBC：BTstack SBC encoder → RTP timestamp += 128/帧，10 ms 泵
  └─ AAC：FDK-AAC CBR/LATM → RTP timestamp += 1024/帧，5 ms 泵
  ▼
a2dp_source_stream_send_media_payload_rtp()
  ▼
AVDTP media L2CAP → HCI ACL → 控制器 → 耳机
```

槽位/控制路径：

```text
console/TUI 命令
  → console.c（解析）
  → a2dp_source_connect_slot / pair_slot / forget_slot / scan_manual
  → 槽位状态机（btstack_avdtp_source.c）
  → HCI/AVDTP 事件
  → EVT 事件回调（console_event_callback）
  → CDC → TUI
```

---

## 7. 构建、烧录与分区

```text
分区（partitions.csv）
  nvs        0x9000    64 KB
  phy_init   0x19000    4 KB
  factory    0x20000    4 MB   ← 当前 app 约 1.25 MB，70% 空闲
  coredump   0x420000  64 KB
  storage    0x430000  ≈27.8 MB（预留，未挂载）
```

- 目标 `esp32s31`，ESP-IDF 6.1.1，`CONFIG_BT_CONTROLLER_ONLY=y`（主机协议栈是 BTstack）；
- 控制器 BR/EDR ACL 上限当前为 2；本版本只需要 1 条 A2DP 链路；
- 烧录必须用调试口 `303a:1001`；产品口 `cafe:7015` 是设备模式，不能烧录。

---

## 8. git 分支

仓库根目录已初始化 git；`third_party/btstack` 作为 submodule 保留上游历史。

| 分支 | 内容 | 状态 |
| --- | --- | --- |
| `main` | 文档 + 基线 + 4 槽位 + TUI（当前工作分支） | 已合并 |
| `feature/multi-slot` | 4 槽位存储、连接/切换状态机、控制台事件协议 | 已实现并实机验证，已合并 |
| `feature/tui` | Linux TUI + README/根目录文档 | 已实现并验证，已合并 |

合并顺序：`feature/multi-slot` → `feature/tui` → `main`。克隆：

```bash
git clone --recursive <repo>
# 或已克隆后：
git submodule update --init --recursive
```

工作副本说明：

- `third_party/btstack` 是 detached HEAD，tag `v1.8.3`，commit
  `51e11ce3692abfe31b4ee3d66cffdeb1ae1626f2`，remote
  `https://github.com/bluekitchen/btstack.git`；
- `sdkconfig` / `build/` / `managed_components/` / `third_party/lhdcv5/target/` 不入库；
- 本工作副本沿用上游 USBPods 的 **GPL-3.0-only + 第 7 条链接例外**。上游根目录的
  `LICENSE.txt` / `LICENSE-EXCEPTIONS.md` 在早期整理中被删除，分发源码或二进制前请先从
  上游恢复完整许可证文本：<https://github.com/wasdwasd0105/USBPods-Pico2W>。

---

## 9. 第三方代码与许可证

| 组件 | 版本/来源 | 许可证 | 位置 |
| --- | --- | --- | --- |
| BlueKitchen BTstack | v1.8.3，commit `51e11ce`，`bluekitchen/btstack` | BlueKitchen 许可（见 LICENSE） | `third_party/btstack`（submodule） |
| Fraunhofer FDK AAC | 随 RP2350 USBPods 引入 | Fraunhofer FDK AAC Codec Library for Android License | `third_party/fdk-aac/NOTICE` |
| Sony libldac / ldacBT | 随 RP2350 USBPods 引入 | Apache-2.0 | `third_party/ldacBT/LICENSE`、`libldac/LICENSE` |
| LHDC V5 encoder (Rust) | 随 RP2350 USBPods 引入 | Apache-2.0 | `third_party/lhdcv5/LICENSE` |
| TinyUSB | 0.19.0~3（IDF 组件管理器） | MIT | `managed_components/`（不入库） |
| led_strip | 3.1.1（IDF 组件管理器） | Apache-2.0 | `managed_components/`（不入库） |
| USBPods S31 固件 | 本工程 | GPL-3.0-only + 第 7 条链接例外 | 见上节说明 |

---

## 10. 已知限制

1. **同一时间只连接 1 副耳机**；4 个是配对槽位，不是 4 路并发音频。
2. **UAC2 固定 96k/24**：SBC/AAC 在固件里降采样到 48k/16；不再提供 48k/16 的 USB 输入。
   原 44.1 kHz 路径未打通（`configure_sample_rate(sc.sampling_frequency)` 的 `sc` 未赋值）；
   当前编码泵信用已按 `s_current_sample_rate` 计算。
3. **AVRCP 音量通知未启用**：耳机侧调音量的回传没有调用
   `avrcp_controller_enable_notification(VOLUME_CHANGED)`；USB 主机音量也不联动 AVRCP。
   控制台/TUI 的 `vol` 仍可下发。
4. **USB 关闭 alt 时无 flush 钩子**：S31 引擎没有提供 `usbpods_usb_stream_stop` 强符号。
5. **AVDTP delay report 事件未处理**。
6. **`third_party/patches/` 的 RP2350 补丁未应用到 S31 工作树**：当前 SSRC 仍是
   `0x11223344`，flush/PB 补丁未生效。S31 的适配在 `components/btstack` 配置/VHCI 层。
7. **控制台任务直接调用 BTstack API**：与 `btstack_task.cpp` 的线程约定不完全一致；
   高频并发命令时建议改为 `btstack_run_loop_execute_on_main_thread()` 投递。
8. **断开后 `status` 的 `codec` 字段可能保留上次值**（TUI 以 `connected` 为准）。
9. 扫描结果无 RSSI（inquiry 已开 RSSI/EIR，但回调暂未取）。
10. **LDAC 需要耳机侧开启**：WF-1000XM4 等 Sony 耳机必须在 Headphones Connect 里把
    “蓝牙连接质量”设为“音质优先/LDAC”，耳机才会通告 LDAC SEP；否则只通告 SBC/AAC。
    LDAC 330/660/990 可在运行中切换；96k/24 下 990 由 core0 独立编码任务支撑，
    稳态 `push_drops=0`，但 CPU0 会升到约 67%；远距离 330 最稳。日常建议 660。
11. **固件不发送 HFP/电池数据**：`get_avrcp_battery()` 固定返回 -1，S31 构建也没有
    HFP 电池 SLC。耳机播报“电池已充满”来自耳机/充电盒自身状态（常见于某只耳机在盒中
    充电），不是适配器发错数据。
12. **LDAC 左耳偶发断续/单耳（WF-1000XM4）**：同一位置切 AAC 时两耳正常；LDAC 下
    右耳持续、左耳偶发断续或无声。已排除 PCM 声道（AAC 正常）、LDAC 输出缓冲对齐和
    发送门控问题；剩余怀疑耳机 TWS 中继/左耳状态，或 LDAC 解码负载。建议用手机 LDAC
    做对照、左右耳单独测试。换更好的天线主要改善“远距离两耳一起断”，不一定修复
    “近距离只有左耳断”。
13. LHDC/aptX/AAC-ELD 仍未接入。

---

## 11. 编解码器状态与后续待办

**已接入：LDAC（Sony）**。`codec_ldac.c` + `components/ldac` 编译 libldac/ldacBT 与
ABR，AVDTP vendor `0x012D` / codec `0x00AA`；输入为 UAC2 **96k/24（S24_3LE）**，
LDAC 原生 96 kHz；330/660/990 可在运行中通过 EQMID 切换，`auto` 走 Sony ABR。

为避免 990@96k 与 HCI 争抢 CPU，LDAC 编码已移到 **core0 独立任务**：
编码结果进入包队列，BTstack（core1）只负责 RTP/AVDTP/HCI 发送；PCM 池 64 槽、
多帧打包、发送后补编码。实测（WF-1000XM4）：

- **330 / 660 / 990 均可稳定**，稳态 `push_drops=0`、`send_fails=0`；
- 990 时 CPU0约 67%（编码）、CPU1约 13%（BTstack）；660/330 更低；
- 距离表现：660/330 在 3 m 以上仍比较稳定，990 对链路要求最高；日常建议 660，
  极限距离 330。

调试中还修复/加强了：

- LDAC 只有帧数头、没有编码帧的 `frames=0 len=1` 空包已丢弃，正常包统一为
  `frames=2 len=661`（330 kbps）；
- BR/EDR ACL 默认 TX 功率从配置的 `-13..+4 dBm` 强制到芯片支持的 **+18 dBm**
  （`esp_bredr_acl_dft_tx_power_range_set()`，新连接生效），用于改善 1 m 级距离的链路余量。

当前已支持 **标准 A2DP AAC-LC**；RP2350 项目的第二条 AAC 途径是 **Apple 专用 AAC-ELD**
（vendor `0x004C` / codec `0x8001`，AOT=39，480 samples/10 ms，4 字节 Apple 帧头）。
用户要求两条 AAC 途径都支持。

| 编解码器 | 现有基础 | 难度 | 可实现性 | 前置条件 |
| --- | --- | --- | --- | --- |
| AAC-ELD（Apple） | `codec_aaceld.c` 已有，FDK-AAC 已编译，未注册；需接 AVDTP `OTHER_CAPABILITY/CONFIGURATION` | 中等 | 可以 | AirPods Pro 2 实测 ELD 协商 |
| LHDC V5 | `codec_lhdc.c` + Rust `lhdcv5` 已有，未编译 | 中高 | 可以 | riscv32-esp Rust 交叉编译；LHDC 耳机 |
| aptX / HD / Adaptive | 无开源编码器 | 高/受许可限制 | 只有 Qualcomm 授权 SDK 才能实现 | 授权 SDK + aptX 耳机 |

接入顺序建议：AAC-ELD → LHDC → aptX（有授权才做）。详细步骤见
[docs/codec-support-plan.md](docs/codec-support-plan.md)。所有 codec 都通过现有
`codec_ops_t` + `codec_registry.c` 接入，单链路一次只选一个。

---

## 12. 文档索引

| 文档 | 内容 |
| --- | --- |
| [docs/00-根目录与整理方案.md](docs/00-根目录与整理方案.md) | 根目录逐项说明、合并/重组建议（后续任务） |
| [docs/M0-bringup.md](docs/M0-bringup.md) | M0 板级 bring-up |
| [docs/M1-usb-composite.md](docs/M1-usb-composite.md) | M1 USB 复合设备 |
| [docs/M3-M5-status.md](docs/M3-M5-status.md) | M3/M4/M5 状态 |
| [docs/S31-BT-debug.md](docs/S31-BT-debug.md) | AirPods 连接失败排查与 workaround |
| [docs/codec-support-plan.md](docs/codec-support-plan.md) | 多编解码器计划 |
| [docs/编码规范评审.md](docs/编码规范评审.md) | 编码规范 |
| [docs/11-S31移植方案.md](docs/11-S31移植方案.md) | 完整移植方案（4151 行） |
| [docs/rp2350/](docs/rp2350/) | RP2350 原始工程文档 |

---

## 13. 许可证

沿用上游 USBPods：**GPL-3.0-only + GNU GPL v3 第 7 条链接例外**。BTstack、FDK-AAC、
ldacBT、LHDC V5、TinyUSB 等第三方组件有各自许可证，详见第 9 节与各目录下的
`LICENSE` / `NOTICE`。分发二进制前请从上游恢复完整 GPL 文本与链接例外文本。
