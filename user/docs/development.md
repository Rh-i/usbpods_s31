# 开发环境、权限与配置

本工程仓库根目录就是 ESP-IDF 工程根：`CMakeLists.txt`、`main/` 薄壳和 `sdkconfig.defaults*`
在根目录；应用源码、组件、第三方库和工具都在 `user/` 下。VS Code 的 ESP-IDF 扩展直接打开
仓库根即可 Build/Flash/Debug。

## 1. 必需工具

| 工具 | 要求 |
|---|---|
| ESP-IDF | 6.1.x，`IDF_PATH` 指向安装目录 |
| Python | 3.10+；WebUI/TUI/脚本使用标准库或 `requirements.txt` |
| Rust | `cargo` 在 PATH；执行 `rustup target add riscv32imafc-unknown-none-elf` |
| Git | 支持 submodule，首次克隆用 `git clone --recursive` |
| 串口驱动 | Linux 内核 `cdc_acm`；Windows 使用系统 `usbser` / Espressif USB-JTAG 驱动 |
| PipeWire（Linux，可选） | 主机格式切换和音量同步使用 `pw-dump`/`pw-cli`/`pw-metadata`/`wpctl` |

一次性准备：

```sh
git submodule update --init --recursive
rustup target add riscv32imafc-unknown-none-elf
```

## 2. 环境脚本

```sh
cp user/tools/env/env_idf.example.sh user/tools/env/env_idf.sh   # 首次
# 按本机安装位置修改 env_idf.sh 里的 IDF_PATH/工具路径，然后：
. user/tools/env/env_idf.sh
```

`env_idf.sh` 只存在于本机并被 `.gitignore` 忽略。没有安装入口 `idf.py` 的 EIM 环境由脚本里
的 `idf.py()` shell 函数转发到 `$IDF_PATH/tools/idf.py`。

## 3. 构建与烧录

在仓库根目录：

```sh
idf.py build
# 烧录用 Espressif USB Serial/JTAG 调试口（303a:1001），不要用产品 CDC 口。
# Linux 用 by-id 路径避免 ACM 编号交换；Windows 用调试口 COMx：
idf.py -p /dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_*-if00 flash monitor
```

- 调试口：USB Serial/JTAG，`303a:1001`（GPIO33/34 复用为 USB Serial/JTAG）。
  副机规划若复用 33/34，调试/烧录只走 UART0（GPIO58/59）+ CH343P 或 HUSB ROM OTG；
  pad JTAG 54–57 已被 I2C1/背光/TCA INT 占用，不再作为备选调试口。
- 产品口：`cafe:7015`，承载 UAC2 + CDC 控制台 + HID + HID 媒体键；控制台命令只能走产品口。
- UART0（GPIO58/59）+ 外部 CH343P 是另一条独立烧录/日志路径；HUSB 的 ROM USB-OTG
  也可作为第二路径（见 `companion-board-plan.md`）。

## 4. 配置与板型锁定

顶层 `CMakeLists.txt` 把目标锁定为 `esp32s31`；`cmake/verify_locked_config.cmake` 在每次
构建时校验关键 sdkconfig 项，防止 menuconfig/IDE 误切换目标或 Flash 容量。

- Flash 容量来自 `user/config/hw_profile.json`（不存在时保守回退 16 MB）或
  `-DUSBPODS_HW_PROFILE=N16R32|N32R16V`。
- 首次连接板子/更换模组后检测板型（会复位芯片，先关闭 monitor/WebUI）：

```sh
python3 user/tools/hw_detect.py --port /dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_*-if00
# 没有板子/CI 时手动指定：
python3 user/tools/hw_detect.py --profile N16R32
python3 user/tools/hw_detect.py --profile N32R16V
idf.py reconfigure
```

- 本工程只支持 `esp32s31`；`user/tools/target_switch.py` 现在仅允许确认
  `esp32s31`（用于清理旧 override），传入其他目标会直接拒绝，避免与 locked-config
  guard 冲突。不要用 `idf.py set-target` 或 IDF 扩展的 Set Target 切到其它芯片。
- 显式 `-DUSBPODS_HW_PROFILE=N16R32|N32R16V` 会优先于磁盘上的
  `user/config/hw_profile.json`；此时构建守卫不再拿旧 JSON 比较，但损坏/缺少
  `flash_mb` 的 profile 在 auto 模式下仍会报错。
- `sdkconfig.defaults.esp32s31` 固定了关键板级项，包括 `CONFIG_BT_CTRL_PINNED_TO_CORE_CHOICE_1=y`
  （Controller 任务和控制器中断都在 CPU1）、ACL TX buffer 10、PSRAM 200 MHz oct、USB
  Serial/JTAG 控制台等。改动 `sdkconfig.defaults*` 后旧 `sdkconfig` 会被 CMake 删除重建。
- 个人临时配置可写 `sdkconfig.defaults.local`（gitignored）；首次创建该文件后请运行一次
  `idf.py reconfigure`（之后修改会自动触发重配）；不要设置 `idf.sdkconfigDefaults`。

## 5. Linux 串口权限

```sh
# Debian / Ubuntu
sudo usermod -aG dialout "$USER"
# Arch / Manjaro
sudo usermod -aG uucp "$USER"
# 注销并重新登录，然后检查 groups
```

或安装 udev 规则（对 `cafe:7015` 和 `303a:1001` 设置 `TAG+="uaccess"` 并忽略 ModemManager）：

```sh
sudo cp user/tools/udev/99-usbpods.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
sudo udevadm trigger
```

常见问题：

- `Permission denied`：用户不在 `dialout`/`uucp`、未重新登录或 udev 未生效。
- `brltty` 抢占 CDC 导致 `/dev/ttyACM*` 消失：停止/卸载 `brltty-udev.service`。
- ACM 编号变化：工具默认按 VID/PID 发现并优先使用 `/dev/serial/by-id/...`；脚本中不要写死
  `/dev/ttyACM0`。
- 产品口与调试口不要混用：WebUI/TUI 拒绝调试口，调试口只用于日志/烧录。

## 6. Windows 10/11

- 安装 ESP-IDF 6.1.x（官方安装器或 VS Code 扩展），确认 `idf.py`/`cargo` 在 PATH；
  执行 `rustup target add riscv32imafc-unknown-none-elf`。
- 调试口 `303a:1001` 需要 Espressif USB-JTAG 驱动；产品口 `cafe:7015` 使用系统 `usbser.sys`。
- WebUI 零第三方依赖：

```powershell
py user\tools\usbpods_webui\usbpods_webui.py
py user\tools\usbpods_webui\usbpods_webui.py --list
py user\tools\usbpods_webui\usbpods_webui.py --port COM5
```

- TUI 需要 `pyserial` 和 `windows-curses`：

```powershell
py -m pip install -r user\tools\usbpods_tui\requirements.txt
py user\tools\usbpods_tui\usbpods_tui.py --port COM5
```

Windows 没有 PipeWire：WebUI/TUI 收到 `EVT USBREQ` 时只提示到系统声音设置里手动切换格式，
音量通过 AVRCP 调节。WebUI 默认只监听 `127.0.0.1:8765`；页面内嵌随机令牌只用于保护
`POST /api/action` 免受跨站提交，页面本身和只读 GET API 不鉴权。因此 `--listen 0.0.0.0`
没有访问控制，只应在可信局域网临时使用，不要暴露到公网。

## 7. VS Code / clangd

1. 用 VS Code 打开仓库根目录；用 ESP-IDF 扩展 Setup 选择 IDF 6.1.x、工具链、Python 和
   `esp32s31`。这些路径保存在本机用户设置或扩展状态，不提交。
2. 完整构建一次生成 `build/compile_commands.json`：

```sh
. user/tools/env/env_idf.sh
idf.py build
python3 user/tools/env/gen_clangd.py
```

`gen_clangd.py` 会读取本机工具链的 GCC 头文件目录（`lib/gcc/riscv32-esp-elf/*/include`
和 `include-fixed`）写入 `.clangd`，修复 `float.h` 找不到的问题。`.clangd` 被 gitignore。

`.vscode/settings.json` 由扩展写入本机路径，不提交；仓库有 `.vscode/settings.example.json`
模板。`CMakePresets.json` 固定 `default` preset 使用仓库根 `sdkconfig` 和 `build/`；不要
用 CMake Tools 的 Configure/Build（工作区已关闭 `cmake.configureOnOpen` 并隔离其构建目录）。

## 8. 不提交的本机文件

以下路径已在 `.gitignore` 中忽略：`build/`、`managed_components/`、`sdkconfig`、
`sdkconfig.old`、`sdkconfig.defaults.local`、`target_override.cmake`、`user/config/hw_profile.json`、
`.usbpods_defaults.sha256`、`.clangd`、`user/tools/env/env_idf.sh`、`.vscode/settings*.json`、
`.cache/`、`__pycache__/`、`*.pyc`、`user/third_party/lhdcv5/target/`、`CMakeUserPresets.json`。

## 9. 常见问题

- **CMake 报找不到 `tools/cmake/project.cmake`**：CMake Tools 未带 `IDF_PATH` 配置；请禁用
  CMake Tools 工作区配置，改用 ESP-IDF 扩展或 `idf.py`。
- **`cargo` 未找到**：把 `~/.cargo/bin` 加入 PATH；LHDC 组件构建会调用 cargo。
- **clangd 红波浪线**：先完整构建 + 运行 `gen_clangd.py`，并确认打开的是仓库根。
- **组件管理器下载失败**：需要访问 ESP Registry；`dependencies.lock` 已锁定版本。
- **WebUI/TUI 同时运行**：两者共用同一 CDC 控制台输入流，必须二选一；否则响应互相抢。
- **WebUI 页面卡住/离线**：检查产品口 `cafe:7015` 是否被占用；WebUI/TUI 的自检会在
  10 秒无 CDC 输出后重连，重新枚举时优先使用 by-id 路径。
