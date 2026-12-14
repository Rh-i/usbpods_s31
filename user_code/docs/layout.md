# 目录与构建

## 根目录

```text
CMakeLists.txt / main/ / components/ / src/ / third_party/   ESP-IDF 工程根
partitions.csv, sdkconfig.defaults*, dependencies.lock       构建配置
README.md, LICENSE, LICENSES/                                项目入口与许可
user_code/docs/                                                        当前目录/布局/开发环境/测试文档
user_code/tools/                                                       WebUI、curses TUI、环境脚本、udev 规则
build/, managed_components/, sdkconfig                       IDF/组件管理器生成，不入库
```

仓库根目录就是 ESP-IDF 工程根。VS Code 的 ESP-IDF 扩展直接打开仓库根即可检索、Build、Flash，不再进入 `firmware/`。

## 工程结构

```text
main/                  入口、app、板级初始化
components/            BTstack、FDK-AAC、LDAC、LHDC 的 IDF 包装
src/
├── bsp/               状态灯、LED 模式接口
├── service/           日志、模式、设置、系统
├── device/            A2DP/BTstack 引擎、codec、UAC2、CDC
├── usbpods_console/   控制台命令
├── tasks/             FreeRTOS 任务体
└── algorithm/         未参与构建的 legacy 44.1k→48k 重采样源码
third_party/           BTstack 子模块、FDK-AAC、ldacBT、lhdcv5
```

`src/bsp`、`src/service`、`src/device`、`src/usbpods_console`、`src/tasks` 各自包含 `CMakeLists.txt`，是 IDF 组件。`src/algorithm` 没有 CMakeLists，不参与构建。

`third_party/btstack`、`third_party/fdk-aac`、`third_party/ldacBT` 是 git submodule；`ldacBT` 内的 `libldac` 也是上游 submodule。`third_party/lhdcv5` 是为 S31 做的 no_std 移植（`#![no_std]`、自有分配器/FFI、IRAM 链接段），不是 submodule：上游在 AOSP Bluetooth 仓库里，且本工程需要的结构性改动无法作为上游补丁维护。克隆时使用 `git clone --recursive` 或 `git submodule update --init --recursive`。

`build/`、`managed_components/`、`sdkconfig` 由 ESP-IDF 和组件管理器在仓库根目录生成，不搬运、不入库。

## 构建

```sh
git submodule update --init --recursive
rustup target add riscv32imafc-unknown-none-elf
cp user_code/tools/env/env_idf.example.sh user_code/tools/env/env_idf.sh   # 首次；按需改 IDF_PATH
. user_code/tools/env/env_idf.sh
idf.py set-target esp32s31
idf.py build
```

本机环境脚本在 `user_code/tools/env/`。`env_idf.sh` 是本机文件，已被 `.gitignore` 忽略；模板是 `env_idf.example.sh`。串口权限、Windows 工具链、udev 和 VS Code/clangd 配置见 [development.md](development.md)。

## 编辑器

仓库根目录就是 IDEA 工程根，直接用 VS Code 打开仓库根。ESP-IDF 扩展的 `idf.currentSetup`、`idf.espIdfPath`、`idf.toolsPath`、`idf.pythonBinPath`、`idf.port`/`idf.monitorPort` 和 `clangd.path` 是每台机器自己的配置，放在 VS Code 用户设置里，不提交仓库。

.vscode/settings.json` 不提交（已忽略，ESP-IDF 扩展会写本机路径）。模板是 `.vscode/settings.example.json`；`idf.currentSetup`、串口、`clangd.path` 等放在 VS Code 用户设置里。第一次使用 clangd 前先完整构建一次，然后运行：

```sh
python3 user_code/tools/env/gen_clangd.py
```

它会按本机 ESP-IDF 工具链版本生成 `.clangd`（该文件已忽略，不提交）。编译数据库在 `build/compile_commands.json`。

## 模块和核心


- 统一双核布局：Controller、BTstack 与全部编码任务（含 LHDC）都在 CPU1；USB、控制台、设置和 LED 在 CPU0。
- LHDC 192k/24 支持 256/400/500/900/1000 kbps；192k 与 96k/48k 的所有 LHDC 编码任务都与 Controller、BTstack 同在 CPU1，不再单独占 CPU0；`btmode` 只报告 `unified`。192k/24/1000 稳态 CPU1 约 76–83%（事件唤醒后约 77%），连接/切格式后前 2–4 秒为启动排空。
- 编码任务：`sbc_enc`、`aac_enc`、`eld_enc`、`ldac_enc`、`lhdc_enc`，优先级 6。
- 工具：`user_code/tools/usbpods_tui/` 是 curses TUI；`user_code/tools/usbpods_webui/` 是
  零第三方依赖的浏览器界面（Linux termios / Windows ctypes），两者二选一运行。
- LHDC 的码率控制、比特估计、熵编码、FFT 热函数以及编码入口/环形缓冲放在 IRAM 段 `.iram1.lhdc`（当前 0x4fea，约 20.0 KiB），内部 RAM 相应减少。
- BTstack 任务优先级 10；USB 任务优先级 7。
