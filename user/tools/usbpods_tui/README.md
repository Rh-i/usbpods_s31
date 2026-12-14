# USBPods S31 TUI

Python 3.10+ 终端界面，通过产品 USB CDC（`cafe:7015`）控制四个配对槽位、编码/格式、TX 功率和音量，并显示 USB/编码格式、CPU、RAM、NVS 和丢包计数。

## Linux

```sh
# 可选：装了 pyserial 会优先使用；没有则自动退回 termios
python3 -m pip install pyserial

python3 user/tools/usbpods_tui/usbpods_tui.py
python3 user/tools/usbpods_tui/usbpods_tui.py --list
```

- 主机格式切换和音量同步依赖 PipeWire 的 `pw-cli` / `pw-metadata` / `wpctl`。
- 找不到设备时用 `--list`，或指定产品口稳定路径（`/dev/serial/by-id/usb-USBPods_*`）；`ttyACM` 编号会随枚举变化。
- 调试口 `303a:1001` 也会出现在列表里，但 TUI 只应连接 `cafe:7015` 产品口。

## Windows 10 / 11

Windows 推荐使用零依赖的 [WebUI](../usbpods_webui/README.md)。如果仍要用
TUI，需要 pyserial 和 windows-curses：

```powershell
py -m pip install -r user\tools\usbpods_tui\requirements.txt
py user\tools\usbpods_tui\usbpods_tui.py
py user\tools\usbpods_tui\usbpods_tui.py --list
py user\tools\usbpods_tui\usbpods_tui.py --port COM5
```

- 需要 `pyserial` 和 `windows-curses`；用 Windows Terminal（推荐）或新版 conhost，终端字体选支持中文的等宽字体。
- TUI 会自动找 `cafe:7015` 对应的 COM 口；设备管理器里看不到时先确认 USB 复合设备正常。
- **Windows 没有 PipeWire**：TUI 不会自动切主机格式。收到固件 `EVT USBREQ` 时会在日志里提示到“声音设置 → USBPods S31 → 高级”把采样率/位深设为提示值。
  - SBC / AAC / AAC-ELD：固件从 USB 收 48k/16，需要 44.1k 时内部重采样，Windows 侧格式不匹配通常也能出声。
  - LDAC / LHDC 24-bit：Windows 侧采样率必须与编码器一致，否则采样率不匹配的 PCM 会触发重连；同采样率 16-bit 主机 PCM 会走位深扩展兜底，建议优先选择 24-bit。
- 主机音量同步在 Windows 上不可用；TUI 的 `+/-` 仍然通过 AVRCP 调耳机音量。
- 如果 `import curses` 失败，说明没装 `windows-curses`；`--list` 不依赖 curses。

## 按键

方向键选择，`Tab` 编码/TX 面板，`Enter` 配对/开关，`g` 连接，`s` 扫描，`d` 断开，`f` 忘记，`r` 改名，`+/-` 音量，`h` 帮助，`q` 退出。详细说明见根目录 [README.md](../../README.md)。
