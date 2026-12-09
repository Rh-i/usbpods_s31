# 目录与构建

## 根目录

```text
README.md              项目入口
LICENSE                GPL-3.0 正文
LICENSES/              第三方许可、GPL 链接例外、第三方声明
docs/                  当前文档；历史资料在 docs/old/
tools/                 TUI、零依赖 WebUI、环境脚本
firmware/              ESP-IDF 工程
```

## firmware

```text
firmware/
├── CMakeLists.txt
├── partitions.csv
├── sdkconfig.defaults
├── sdkconfig.defaults.esp32s31
├── dependencies.lock
├── main/              入口、app、板级初始化
├── components/        BTstack、FDK-AAC、LDAC、LHDC 的 IDF 包装
├── src/
│   ├── bsp/           状态灯、LED 模式接口
│   ├── service/       日志、模式、设置、系统
│   ├── device/        A2DP/BTstack 引擎、codec、UAC2、CDC
│   ├── usbpods_console/ 控制台命令
│   ├── tasks/         FreeRTOS 任务体
│   └── algorithm/     未参与构建的 legacy 44.1k→48k 重采样源码
├── third_party/       BTstack 子模块、FDK-AAC、ldacBT、lhdcv5
├── build/             IDF 生成，不入库
└── managed_components/ 组件管理器生成，不入库
```

`src/bsp`、`src/service`、`src/device`、`src/usbpods_console`、`src/tasks` 各自包含 `CMakeLists.txt`，是 IDF 组件。`src/algorithm` 没有 CMakeLists，不参与构建。

`third_party/btstack`、`third_party/fdk-aac`、`third_party/ldacBT` 是 git submodule；`ldacBT` 内的 `libldac` 也是上游 submodule。`third_party/lhdcv5` 是为 S31 做的 no_std 移植（`#![no_std]`、自有分配器/FFI、IRAM 链接段），不是 submodule：上游在 AOSP Bluetooth 仓库里，且本工程需要的结构性改动无法作为上游补丁维护。克隆时使用 `git clone --recursive` 或 `git submodule update --init --recursive`。

`build/`、`managed_components/`、`sdkconfig` 由 ESP-IDF 和组件管理器在 `firmware/` 下重新生成，不搬运、不入库。

## 构建

```sh
git submodule update --init --recursive
rustup target add riscv32imafc-unknown-none-elf
export IDF_PATH=/path/to/esp-idf
. "$IDF_PATH/export.sh"
cd firmware
idf.py set-target esp32s31
idf.py build
```

本机环境脚本在 `tools/env/`。`env_idf.sh` 是本机文件，已被 `.gitignore` 忽略。

## 编辑器

ESP-IDF 的 Build/Flash 按钮要求 VS Code 的当前工作区文件夹就是 IDF 工程根目录。仓库提供 `usbpods_s31.code-workspace`，其中 `firmware/` 是第一个工作区文件夹，`usbpods_s31/` 是第二个。用 VS Code 打开这个 workspace 文件，ESP-IDF 按钮就会指向 `firmware/`。

如果只打开仓库根目录，Build/Flash 按钮不可用；也可以直接打开 `firmware/` 文件夹。

仓库提交了 `.vscode/settings.json`，让 clangd 从 `firmware/build/compile_commands.json` 读取编译数据库。`.clangd` 去掉 ESP-IDF GCC 的 `-m/-f`、响应文件和 picolibc specs 参数，补上 rv32 目标和 picolibc 系统头路径。路径对应 ESP-IDF 6.1.1 / GCC 15.2.0，升级工具链后需要同步修改。

## 模块和核心

- 统一双核布局：Controller、BTstack 与 SBC/AAC/AAC-ELD/LDAC 编码任务都在 CPU1；LHDC @192k（16/24bit，所有码率）的编码任务自动单独放在 CPU0；96k/48k 的 LHDC（含 900/1000）与 Controller、BTstack 同在 CPU1；USB、控制台、设置和 LED 在 CPU0。
- LHDC 192k/24、900/1000 kbps 在统一布局下始终可用，不再区分 normal / lhdc-high 模式；`btmode` 只报告 `unified`。
- 普通编码任务：`sbc_enc`、`aac_enc`、`eld_enc`、`ldac_enc`、`lhdc_enc`，优先级 6；LHDC 192k 在 CPU0 时优先级 8。
- 工具：`tools/usbpods_tui/` 是 curses TUI；`tools/usbpods_webui/` 是
  零第三方依赖的浏览器界面（Linux termios / Windows ctypes），两者二选一运行。
- LHDC 的码率控制、比特估计、熵编码和 FFT 热函数放在 IRAM 段 `.iram1.lhdc`（约 16.9 KB），内部 RAM 相应减少。
- BTstack 任务优先级 10；USB 任务优先级 7。
