# ==============================================================================
# USBPods S31 —— ESP32-S31 USB 蓝牙声卡
#
# 目录分层参考 M0BSP / ICBSP：
#   src/bsp        ESP-IDF 外设封装（LED、USB PHY、…）
#   src/service    系统/控制台/设置/诊断等基础服务
#   src/device     协议与设备逻辑（BTstack 传输、codec、UAC2）
#   src/tasks      FreeRTOS 任务体
#   main/           ESP-IDF 宿主入口（app_main、board_cfg、board_init）
# ==============================================================================
cmake_minimum_required(VERSION 3.22)

# 自定义 IDF 组件统一放在 components；根目录不再保留 components/。
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/components")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(usbpods_s31)
