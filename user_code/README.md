# user_code

这里放**用户侧的代码、文档和本机配置**，避免根目录被非构建内容塞满。固件与 ESP-IDF 工程结构仍保持在仓库根目录。

```text
user_code/
├── docs/                 布局、开发环境、测试、路线图、引脚图
├── tools/                WebUI、curses TUI、环境脚本、udev 规则、板型检测
├── config/hw_profile.json  本机检测到的板型（被 .gitignore 忽略）
└── TODO.md               副机设计笔记
```

仓库根目录保留 ESP-IDF / 构建需要的内容：

```text
CMakeLists.txt, sdkconfig*, partitions.csv, dependencies.lock
main/, components/, src/, third_party/, cmake/, managed_components/, build/
```

## 常用命令

从仓库根目录运行：

```sh
cp user_code/tools/env/env_idf.example.sh user_code/tools/env/env_idf.sh   # 首次
. user_code/tools/env/env_idf.sh
idf.py build

python3 user_code/tools/usbpods_webui/usbpods_webui.py
python3 user_code/tools/usbpods_tui/usbpods_tui.py
python3 user_code/tools/hw_detect.py --profile N16R32
```

更详细的目录说明见 [docs/layout.md](docs/layout.md)，开发环境与权限见 [docs/development.md](docs/development.md)。
