# ==============================================================================
# USBPods S31 —— ESP32-S31 USB 蓝牙声卡
#
# 目录分层：
#   src/bsp            外设封装（LED、LED 模式）
#   src/service        日志、模式、设置、系统
#   src/device         BTstack/A2DP、codec、UAC2、CDC
#   src/usbpods_console 行命令控制台
#   src/tasks          FreeRTOS 任务体
#   main/              宿主入口和板级初始化
# ==============================================================================
cmake_minimum_required(VERSION 3.22)

# components/ 是第三方包装组件；src/ 下的子目录是应用层组件。
set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/components"
    "${CMAKE_CURRENT_LIST_DIR}/src")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(usbpods_s31)
