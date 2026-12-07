#!/bin/sh
# ESP-IDF v6.1.1 (EIM install) environment for this project.
# Usage: . /home/rh/usbpods_s31/env_idf.sh
export IDF_TOOLS_PATH=/home/rh/.espressif/tools
export IDF_PATH=/home/rh/.espressif/v6.1.1/esp-idf
export IDF_PYTHON_ENV_PATH=/home/rh/.espressif/tools/python/v6.1.1/venv
export ESP_IDF_VERSION=6.1
export IDF_VERSION=6.1.1
export ESP_ROM_ELF_DIR=/home/rh/.espressif/tools/esp-rom-elfs/20260528/
export OPENOCD_SCRIPTS=/home/rh/.espressif/tools/openocd-esp32/v0.12.0-esp32-20260831/openocd-esp32/share/openocd/scripts
export PATH=/home/rh/.espressif/tools/cmake/4.0.3/bin:/home/rh/.espressif/tools/ninja/1.12.1:/home/rh/.espressif/tools/riscv32-esp-elf/esp-15.2.0_20251204/riscv32-esp-elf/bin:/home/rh/.espressif/tools/riscv32-esp-elf-gdb/17.1_20260402/riscv32-esp-elf-gdb/bin:/home/rh/.espressif/tools/openocd-esp32/v0.12.0-esp32-20260831/openocd-esp32/bin:/home/rh/.espressif/tools/esp-rom-elfs/20260528:/home/rh/.espressif/tools/python/v6.1.1/venv/bin:$PATH

# 该 EIM 安装没有 idf.py 入口，转发到 ESP-IDF tools/idf.py，
# 保证 README 里的 `idf.py build/flash/monitor` 可以直接用。
idf.py() {
    python "$IDF_PATH/tools/idf.py" "$@"
}

