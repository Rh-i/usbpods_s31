# user

这里放**除 ESP-IDF 之外的应用代码、第三方源码、文档、工具和本机配置**。根目录只保留 ESP-IDF 工程入口和构建输入。

```text
user/
├── main/                 入口、app、板级初始化（由根 main/ 薄壳注册）
├── components/           BTstack、FDK-AAC、LDAC、LHDC 的 IDF 包装
├── src/                  bsp/service/device/console/tasks/algorithm
├── third_party/          BTstack、FDK-AAC、ldacBT 子模块与 lhdcv5
├── docs/                 布局、开发环境、测试、路线图、引脚图、代码审查
├── tools/                WebUI、curses TUI、环境脚本、udev 规则、板型检测
├── config/hw_profile.json  本机检测到的板型（被 .gitignore 忽略）
└── TODO.md               副机设计笔记
```

根目录保留：

```text
CMakeLists.txt, sdkconfig*, partitions.csv, dependencies.lock
main/                     IDF main 组件薄壳（CMake/Kconfig/manifest）
cmake/, managed_components/, build/
LICENSES/
```

`main/` 必须留在 ESP-IDF 工程根：IDF 把 `<project>/main` 当作项目入口组件。根 `main/CMakeLists.txt` 只注册 `user/main/` 里的源文件，因此 VS Code ESP-IDF 扩展和 `idf.py build` 都保持原工作方式。

## 常用命令

从仓库根目录运行：

```sh
cp user/tools/env/env_idf.example.sh user/tools/env/env_idf.sh   # 首次
. user/tools/env/env_idf.sh
idf.py build

python3 user/tools/usbpods_webui/usbpods_webui.py
python3 user/tools/usbpods_tui/usbpods_tui.py
python3 user/tools/hw_detect.py --profile N16R32
```

更详细的目录说明见 [docs/layout.md](docs/layout.md)，开发环境与权限见 [docs/development.md](docs/development.md)，硬件方案与引脚见 [docs/companion-board-plan.md](docs/companion-board-plan.md) / [docs/pinout.html](docs/pinout.html)，代码审查与待办见 [docs/review.md](docs/review.md)。
