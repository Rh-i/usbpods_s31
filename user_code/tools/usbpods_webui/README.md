# USBPods S31 WebUI

Python 3.10+ 标准库实现的浏览器控制台，通过产品 USB CDC（`cafe:7015`）
管理四个配对槽位、编码/格式、TX 功率、音量，并实时显示 USB/编码格式、
CPU、MEM2/IRAM/PSRAM/NVS、流码率、丢包计数和 64 条音频事件 trace。

**零第三方依赖**：

- Linux：`termios` + `select`，扫描 `/dev/ttyACM*` 并用 sysfs 查 VID/PID。
- Windows：`ctypes` 调 Win32 API（`CreateFileW` / `SetCommState` /
  `ReadFile`），SetupAPI 枚举串口并匹配 `VID_CAFE&PID_7015`。
- HTTP：`http.server.ThreadingHTTPServer`；前端是单个 `index.html`，
  不加载任何 CDN 资源，离线可用。

## 运行

Linux：

```sh
python3 user_code/tools/usbpods_webui/usbpods_webui.py
python3 user_code/tools/usbpods_webui/usbpods_webui.py --list
python3 user_code/tools/usbpods_webui/usbpods_webui.py --port /dev/ttyACM1
```

Windows：

```powershell
py user_code\tools\usbpods_webui\usbpods_webui.py
py user_code\tools\usbpods_webui\usbpods_webui.py --list
py user_code\tools\usbpods_webui\usbpods_webui.py --port COM5
```

启动后浏览器会自动打开 `http://127.0.0.1:8765/`。常用参数：

| 参数 | 说明 |
|---|---|
| `--port` | 串口设备；默认自动发现 `cafe:7015` |
| `--http-port` | HTTP 端口，默认 `8765` |
| `--listen` | 监听地址，默认仅本机 `127.0.0.1` |
| `--no-browser` | 不自动打开浏览器 |
| `--demo` | 演示模式，不连接设备，使用模拟数据 |
| `--list` | 列出串口后退出 |

没有找到设备时 WebUI 仍会启动，并每 2 秒自动重试；页面会显示串口离线提示。

## 功能

- **界面**：普通使用 / 详细参数双视图；详细参数只有概览、诊断、编码设置三页。
- **串口**：工具栏下拉或弹窗选择；自动发现、产品 CDC、稳定 by-id，调试口禁用。
- **槽位**：4 个槽位选择、扫描、配对、连接、断开、一键重连、忘记、改名。
- **编码**：SBC / AAC / AAC-ELD / LDAC / LHDC 开关；LDAC 330/660/990，
  LHDC 256/400/500/900/1000；采样率与位深（auto 或手动）。
  LHDC 96k/192k 固定 24-bit，16-bit 只用于 44.1/48k；耳机只在高采样率
  报 16-bit 时，固件会请求主机降采样到 48k/16（源侧重采样，固件不转换）。
- **TX 功率**：自动 / 4 / 8 / 12 / 14 / 18 dBm。
- **音量**：0–100%，AVRCP 绝对音量，Linux 下与 PipeWire 主机音量同步。
- **主机格式**：Linux 收到 `EVT USBREQ` 后自动调用 `pw-cli` /
  `pw-metadata`；也可以手动点 48k/16、48k/24、96k/24、192k/24。
- **普通使用**：耳机槽位、音质预设、音量 0–100%（界面/AVRCP/主机三同步）、
  连接与设备信息；顶部和连接操作行都有断开/一键重连。
- **详细参数**：
  - **概览**：信号链、CPU、编码耗时/超时、丢样、PCM 槽位、传输速率。
  - **诊断**：SRAM/IRAM/PSRAM/NVS 和音频 trace；支持标记、暂停、导出、清空。
  - **编码设置**：编码开关、LDAC/LHDC 码率与格式、TX 功率、主机格式、设备管理。
- **实时指标**：USB 速率/位深/声道、编码格式、流 kbps 或 SBC bitpool、
  CPU0/CPU1、SRAM/IRAM/PSRAM/NVS、`tx_pkts` / `push_drops` / `send_fails`。
- **诊断**：`tasks`（核心/优先级/CPU/栈）、`stats`、`store`、`btinfo`、
  `rssi`、`codec`、`slots`、`metrics`、`rates`、`trace`。
- **事件 trace**：固件环形 64 条；覆盖 USB、AVDTP、PCM slot、编码超预算、
  静音、心跳和用户标记；WebUI 可在诊断页查看。
- **界面**：深/浅色主题、窄屏自适应、1 秒自动刷新、操作提示。

## Windows 说明

- WebUI 用 SetupAPI 自动识别 `cafe:7015` 对应的 COM 口；如果系统里
  找不到，可以用 `--list` 查看或 `--port COM5` 手动指定。
- Windows 没有 PipeWire：收到 `EVT USBREQ` 时 WebUI 会在日志里提示到
  “声音设置 → USBPods S31 → 高级”手动选择采样率/位深。
  - SBC / AAC / AAC-ELD：固件从 USB 收 48k/16，44.1k 由固件内部重采样，
    Windows 侧格式不匹配通常也能出声。
  - LDAC / LHDC 24-bit：Windows 侧采样率必须与编码器一致，否则固件会
    丢掉不匹配的 PCM 并触发重连。
- 主机音量同步在 Windows 上不可用；页面的 `+/-` 仍通过 AVRCP 调耳机。

## 与 TUI 共存

WebUI 与 TUI 使用同一套 CDC 控制台协议，操作和状态含义一致。两者是
**二选一**运行的关系：CDC 的输入流在 Linux 上由所有打开者竞争消费，
同时运行会互相抢走命令响应。需要切换时先退出一个，再启动另一个。

TUI 仍保留 Linux 版本；Windows 推荐使用 WebUI。

## HTTP API

页面只轮询 `GET /api/state`，动作走 `POST /api/action`。服务端启动时生成
随机令牌并写进首页；API 请求必须带 `X-USBPods-Token` 头，默认只监听
`127.0.0.1`。如果确实需要局域网访问，用 `--listen 0.0.0.0`，并自行承担
访问控制风险（不要暴露到公网）。

动作示例：

```json
{"action": "select_slot", "slot": 3}
{"action": "slotcfg", "slot": 3, "field": "lhdc", "value": 1000}
{"action": "slotcfg", "slot": 3, "field": "lhdc_hz", "value": 96000}
{"action": "volume", "pct": 65}
{"action": "connect", "slot": 3}
{"action": "disconnect"}
{"action": "trace_mark"}
{"action": "trace_clear"}
{"action": "host_format", "rate": 96000, "bits": 24}
{"action": "select_port", "port": "/dev/serial/by-id/..."}
```

`field` 支持 `codec`、`ldac`、`ldac_hz`、`ldac_bits`、`lhdc`、`lhdc_hz`、
`lhdc_bits`、`tx`。`quality_preset` 提供 `auto` / `high` / `stable` 预设；
`trace_mark` / `trace_clear` 操作固件事件记录。所有值都会在服务端校验，
非法值不会写到设备。

## 文件

```text
usbpods_webui.py   串口状态机、CDC 协议解析、HTTP 服务、动作校验
web_serial.py      Linux termios / Windows ctypes 串口层与端口发现
index.html         单文件前端（CSS/JS 内联，无 CDN）
```

## 故障排查

- **页面显示串口离线**：确认产品口 `cafe:7015` 存在；用 `--list` 查看；
  Linux 调试口 `303a:1001` 不是产品控制台。
- **Windows 打不开 COM 口**：确认设备管理器里 USB 复合设备正常；关闭其他
  占用该 COM 口的终端工具。
- **没有声音**：查看顶部“USB → 编码”和“流”；LDAC/LHDC 24-bit 需要主机
  采样率与编码器一致。Linux 可手动点主机格式按钮。
- **`tasks` 很慢**：这是预期行为，固件会阻塞控制台约 1 秒采样各任务 CPU。
- **诊断页没有 IRAM/MEM2 或事件**：说明当前固件是旧版；v1.0.5 及以上固件会提供
  MEM2/IRAM/PSRAM 和 64 条 trace。
