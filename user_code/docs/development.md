# 开发环境、权限与配置

仓库根目录就是 ESP-IDF 工程根：`CMakeLists.txt`、`main/`、`components/`、`src/`、`third_party/` 和 `sdkconfig.defaults*` 都在根目录。VS Code 的 ESP-IDF 扩展直接打开仓库根，即可检索、Build、Flash，不再进入 `firmware/`。

## 1. 必需工具

| 工具                    | 版本/说明                                                                   |
| ----------------------- | --------------------------------------------------------------------------- |
| ESP-IDF                 | 6.1.x；`IDF_PATH` 指向其 checkout                                         |
| Python                  | 3.10+（WebUI/TUI/生成脚本）；ESP-IDF 自带 Python 也可                       |
| Rust                    | `cargo` 在 PATH；`rustup target add riscv32imafc-unknown-none-elf`      |
| Git                     | 支持 submodule；克隆用 `git clone --recursive`                            |
| 串口驱动                | Linux 用内核 cdc_acm；Windows 用系统 usbser / Espressif USB-JTAG 驱动       |
| PipeWire（Linux，可选） | TUI/WebUI 的主机格式切换与音量同步使用 `pw-cli`/`pw-metadata`/`wpctl` |

一次性准备：

```sh
git submodule update --init --recursive
rustup target add riscv32imafc-unknown-none-elf
```

## 2. Linux 权限

### 2.1 串口访问

TUI/WebUI 打开 `/dev/ttyACM*` 需要串口权限。把当前用户加入发行版对应的组，然后注销/重新登录：

```sh
# Debian / Ubuntu
sudo usermod -aG dialout "$USER"

# Arch / Manjaro
sudo usermod -aG uucp "$USER"

groups
```

不想改组时，也可以用 `user_code/tools/udev/99-usbpods.rules`：

```sh
sudo cp user_code/tools/udev/99-usbpods.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
sudo udevadm trigger
```

规则对产品 CDC（`cafe:7015`）和 USB Serial/JTAG 调试口（`303a:1001`）设置 `TAG+="uaccess"`，并让 ModemManager 忽略它们。没有 systemd-logind 的环境把规则里的 `TAG+="uaccess"` 换成 `GROUP="dialout"` 或 `GROUP="uucp"`。

### 2.2 常见串口问题

- **`Permission denied: '/dev/ttyACM0'`**：用户不在 `dialout`/`uucp`，或 udev 规则未生效；重新登录后再试。
- **设备插上但 `/dev/ttyACM*` 消失**：Ubuntu 的 `brltty` 会抢某些 USB CDC。先 `sudo systemctl stop brltty-udev.service`，仍不行再卸载 `brltty`；也可以直接换用 WebUI/TUI 的 `--list` 查看设备是否被别的东西占用。
- **ttyACM 编号变化**：不要写死 `/dev/ttyACM0`。TUI/WebUI 默认按 `cafe:7015` 自动发现；脚本里用 `/dev/serial/by-id/...`。
- **调试口和产品口**：`303a:1001` 是 USB-JTAG 调试/日志口，`cafe:7015` 才是 UAC2+CDC+HID 产品口；控制台命令只能走产品口。

### 2.3 PipeWire（可选）

主机格式切换和 Linux 音量同步依赖 PipeWire 工具：

```sh
# 确认工具存在
command -v pw-cli pw-metadata wpctl
```

没有 PipeWire 也能使用固件和串口控制，只是 TUI/WebUI 需要在系统声音设置里手动选择采样率/位深。

## 3. Windows 10 / 11

- 安装 ESP-IDF 6.1.x（官方安装器或 VS Code ESP-IDF 扩展），Python 和 Git 随安装器配置。
- 安装 Rust 工具链，并把 `cargo` 加入 PATH；执行：

  ```powershell
  rustup target add riscv32imafc-unknown-none-elf
  ```
- USB Serial/JTAG 调试口（`303a:1001`）通常由 Windows 自动识别；设备管理器出现未知设备时，用 ESP-IDF 安装器附带的 Espressif USB-JTAG 驱动安装。产品 CDC（`cafe:7015`）使用系统 `usbser.sys`，正常会自动分配 `COMx`。
- 运行 WebUI 不需要管理员权限，也不需要 pyserial / windows-curses：

  ```powershell
  py user_code\tools\usbpods_webui\usbpods_webui.py
  ```
- 如果使用 TUI，需要 `py -m pip install -r user_code\tools\usbpods_tui\requirements.txt`（pyserial + windows-curses）。
- 串口被别的程序占用（厂商工具、旧 WebUI/TUI）时，先关闭占用者。`--list` 可以查看当前 COM 口，`--port COM5` 可手动指定。
- 浏览器 WebUI 默认只监听 `127.0.0.1:8765`；需要局域网访问时才用 `--listen 0.0.0.0`，并自行确认防火墙规则。

## 4. VS Code / clangd

1. 用 VS Code 打开**仓库根目录**（不是 `firmware/`）。
2. 用 ESP-IDF 扩展的 Setup 选择 ESP-IDF 6.1.x、工具链和 Python；目标选 `esp32s31`。这些路径是每台机器自己的，保存在 VS Code 用户设置或扩展状态里，不提交仓库。
3. 先生成一次编译数据库：

   ```sh
   cp user_code/tools/env/env_idf.example.sh user_code/tools/env/env_idf.sh   # 首次；按需改 IDF_PATH
   . user_code/tools/env/env_idf.sh
   idf.py build
   ```
4. 生成 clangd 配置（不同机器工具链版本不同，`.clangd` 不提交）：

   ```sh
   python3 user_code/tools/env/gen_clangd.py
   # 或指定工具链根目录：
   IDF_TOOLS_PATH=/opt/esp/tools python3 user_code/tools/env/gen_clangd.py
   ```

`.vscode/settings.json` 不提交（已忽略），因为 ESP-IDF 扩展会往里面写本机路径。仓库提供 `.vscode/settings.example.json`，复制成 `.vscode/settings.json` 使用；`idf.currentSetup`、`idf.espIdfPath`、`idf.toolsPath`、`idf.pythonBinPath`、`idf.port`、`idf.monitorPort`、`clangd.path` 等请放到 VS Code 用户设置（User Settings），不要提交。

仓库根目录的 `CMakePresets.json` 固定了一个 `default` 配置，构建目录是 `build/`，`sdkconfig` 在根目录。ESP-IDF 6.1 的 `idf.py` 和 VS Code ESP-IDF 扩展会自动使用它，因此扩展的 Build/Flash 与命令行构建保持一致。不要用扩展里 “Create starter presets” 生成的模板；那种模板把 `sdkconfig` 放到 `build/default/`，而扩展又同时传 `-B build`，会导致 `kconfgen` 找不到 `build/default/sdkconfig`。需要个人配置时用被忽略的 `CMakeUserPresets.json`。

## 5. 构建与烧录

在仓库根目录：

```sh
git submodule update --init --recursive
rustup target add riscv32imafc-unknown-none-elf
cp user_code/tools/env/env_idf.example.sh user_code/tools/env/env_idf.sh   # 首次；按需改 IDF_PATH
. user_code/tools/env/env_idf.sh
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

Windows 把端口换成 `-p COM5`。产品口和调试口的区别见 2.2。

### 5.1 目标与配置锁定

顶层 `CMakeLists.txt` 把 `IDF_TARGET` 锁为 `esp32s31`。普通 Build/Flash/Debug 不需要额外操作；扩展的 Set Target 或 `idf.py set-target` 切到别的芯片会在改名 `sdkconfig` 之前被拒绝。确实需要切换时，在 ESP-IDF 终端运行：

```sh
python3 user_code/tools/target_switch.py <target>   # 按提示键入目标名确认
python3 user_code/tools/target_switch.py esp32s31   # 恢复锁定
```

脚本会创建/删除根目录的 `target_override.cmake`（已忽略）。切换后扩展的 Build/Flash/Debug 直接使用新目标。

Flash 容量由 `hw_profile.json` 决定（不存在时保守使用 16 MB）。首次连接板子或换模组后运行：

```sh
python3 user_code/tools/hw_detect.py --port /dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_*-if00
# 没有板子/CI 时手动选择：
python3 user_code/tools/hw_detect.py --profile N16R32
python3 user_code/tools/hw_detect.py --profile N32R16V
idf.py reconfigure
```

`cmake/verify_locked_config.cmake` 在每次 Build 时校验 `IDF_TARGET`、Flash、PSRAM、BT 和分区表关键项；`sdkconfig` 被 menuconfig 改坏时会直接失败。`sdkconfig.defaults*` 或 profile 变化时，旧 `sdkconfig` 会被自动删除并从 defaults 重建。PSRAM 容量由运行时探测，不需要按模组配置。

不要设置 VS Code 的 `idf.sdkconfigDefaults`；defaults 链由 `CMakeLists.txt` 固定。个人非关键配置写 `sdkconfig.defaults.local`（已忽略）。`hw_detect.py` 会通过 esptool 复位芯片，运行前先关掉正在使用的 monitor/WebUI，端口优先用 `/dev/serial/by-id/` 下的调试口。

不建议在每次 Build 时自动探测：扩展 Build 不保证把 `idf.port` 传给 CMake，而且探测会复位板子。确实需要时可加 `-DUSBPODS_HW_AUTODETECT=ON`；失败会回退到 16 MB 保守 profile。

## 6. 不提交的内容

以下内容由开发者本机生成或因人而异，已在 `.gitignore` 中忽略：

| 路径/文件                                                                            | 原因                                                     |
| ------------------------------------------------------------------------------------ | -------------------------------------------------------- |
| `build/`                                                                           | ESP-IDF 构建产物                                         |
| `managed_components/`                                                              | 组件管理器按 `dependencies.lock` 生成                  |
| `sdkconfig`、`sdkconfig.old`                                                     | 可抛弃的生成配置；共享默认值在 `sdkconfig.defaults*`   |
| `hw_profile.json`、`.usbpods_defaults.sha256`                                    | 由检测脚本/CMake 生成的本机硬件 profile 与 defaults 哈希 |
| `target_override.cmake`                                                            | 仅由 `user_code/tools/target_switch.py` 在显式切换目标后生成     |
| `sdkconfig.defaults.local`                                                         | 本机非关键配置覆盖                                       |
| `.clangd`                                                                          | 由 `user_code/tools/env/gen_clangd.py` 按本机工具链生成          |
| `user_code/tools/env/env_idf.sh`                                                             | 本机 ESP-IDF 路径；模板是 `env_idf.example.sh`         |
| `.vscode/settings.json`、`.vscode/settings.local.json`、`.vscode/*.local.json` | 本机 IDE/ESP-IDF 扩展写入的路径和串口                    |
| `.cache/`、`__pycache__/`、`*.pyc`                                             | 语言服务器/Python 缓存                                   |
| `third_party/lhdcv5/target/`                                                       | Rust 构建产物                                            |
| `.idea/`、`CMakeUserPresets.json`                                                | 其他 IDE 的本机配置                                      |

## 7. 常见问题

- **CMakeLists 报 `include could not find ... /tools/cmake/project.cmake` 或 `/tools/cmake/toolchain.cmake`**：这是 VS Code 的 **CMake Tools** 在使用系统 CMake 配置 ESP-IDF 工程，进程环境里没有 `IDF_PATH`。本工程只由 ESP-IDF 扩展/`idf.py` 配置；工作区已设置 `cmake.configureOnOpen=false`、`cmake.automaticReconfigure=false`，并把 CMake Tools 的构建目录隔离到 `.cmake-tools/`。如果仍弹出，请在扩展面板里对 CMake Tools 选择“禁用（工作区）”，然后 Reload Window。不要用 CMake Tools 的 Configure/Build 按钮。
- **`cargo` 未找到**：确认 Rust 安装并把 `~/.cargo/bin` 加入 PATH；ESP-IDF 构建的 LHDC 组件会调用 `cargo`。
- **组件管理器下载失败**：需要网络访问 ESP Registry；`dependencies.lock` 固定版本，可重复构建。
- **clangd 大量红波浪线**：先完整构建一次生成 `build/compile_commands.json`，再执行 `gen_clangd.py`；确认 VS Code 打开的是仓库根。
- **Windows TUI 中文乱码**：用 Windows Terminal + 支持中文的等宽字体；TUI 会尝试切 UTF-8。更推荐直接用零依赖的 WebUI。
- **WebUI/TUI 同时运行**：两者共用 CDC 控制台输入，必须二选一，否则命令响应会互相抢。
