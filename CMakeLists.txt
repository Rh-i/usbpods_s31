# ==============================================================================
# USBPods S31 —— ESP32-S31 USB 蓝牙声卡
#
# 目录分层：
#   user/src/bsp        外设封装（LED、LED 模式）
#   user/src/service    日志、模式、设置、系统
#   user/src/device     BTstack/A2DP、codec、UAC2、CDC
#   user/src/usbpods_console 行命令控制台
#   user/src/tasks      FreeRTOS 任务体
#   user/main/         宿主入口和板级初始化
#   main/              IDF main 组件薄壳（CMake/Kconfig/manifest）
#
# 构建锁定：
#   - IDF_TARGET 固定为 esp32s31；普通 Build 不允许切换。
#   - Flash 容量由 user/config/hw_profile.json / USBPODS_HW_PROFILE 决定，
#     生成 build/sdkconfig.defaults.hw 注入本次构建。
#   - sdkconfig 只是可抛弃缓存；defaults/profile 变化时会自动重建。
# ==============================================================================
cmake_minimum_required(VERSION 3.22)

# ==============================================================================
# 1) IDF_TARGET 锁
# ==============================================================================
set(USBPODS_LOCKED_TARGET "esp32s31")
set(_usbpods_override_file "${CMAKE_CURRENT_LIST_DIR}/target_override.cmake")
set(USBPODS_TARGET "${USBPODS_LOCKED_TARGET}")

# 只有 user/tools/target_switch.py 在用户键入目标名后才会创建这个文件。
if(EXISTS "${_usbpods_override_file}")
    include("${_usbpods_override_file}")
    if(NOT USBPODS_TARGET)
        set(USBPODS_TARGET "${USBPODS_LOCKED_TARGET}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                 "${_usbpods_override_file}")
endif()

if(NOT USBPODS_TARGET MATCHES "^esp32[a-z0-9]*$")
    message(FATAL_ERROR
        "[usbpods] invalid USBPODS_TARGET='${USBPODS_TARGET}' in ${_usbpods_override_file}")
endif()

set(_usbpods_requested_target "")
if(DEFINED IDF_TARGET)
    set(_usbpods_requested_target "${IDF_TARGET}")
endif()

# idf.py set-target 会传 -DIDF_TARGET=<目标> 并设置
# _IDF_PY_SET_TARGET_ACTION=1。必须在这里失败，才能赶在
# project.cmake 把 sdkconfig 改名之前保住配置。
if("$ENV{_IDF_PY_SET_TARGET_ACTION}" STREQUAL "1")
    if(_usbpods_requested_target AND
       NOT "${_usbpods_requested_target}" STREQUAL "${USBPODS_TARGET}")
        message(FATAL_ERROR
            "[usbpods] BLOCKED: idf.py set-target '${_usbpods_requested_target}' != "
            "effective target '${USBPODS_TARGET}'. sdkconfig was NOT renamed.\n"
            "Intentional switch: python3 user/tools/target_switch.py ${_usbpods_requested_target}")
    endif()
elseif(_usbpods_requested_target AND
       NOT "${_usbpods_requested_target}" STREQUAL "${USBPODS_TARGET}")
    # 插件 preset / 上次误操作留下的 CMakeCache / -DIDF_TARGET：
    # 普通 Build 不报错，直接纠正回锁定目标，保证扩展 Build 按钮可用。
    message(WARNING
        "[usbpods] ignoring IDF_TARGET='${_usbpods_requested_target}'; "
        "locking '${USBPODS_TARGET}'. Remove IDF_TARGET from the selected CMake preset.")
endif()

# targets.cmake 先读 ENV，再用 CACHE 做一致性检查，两者都必须设置。
# 这样 Kconfig 的 CONFIG_IDF_TARGET 默认值也会是锁定目标。
set(ENV{IDF_TARGET} "${USBPODS_TARGET}")
set(IDF_TARGET "${USBPODS_TARGET}" CACHE STRING "IDF Build Target" FORCE)
message(STATUS
    "[usbpods] target lock: effective=${USBPODS_TARGET} locked=${USBPODS_LOCKED_TARGET}")

# ==============================================================================
# 2) 硬件 profile：决定本次构建的 Flash 容量
# ==============================================================================
set(USBPODS_HW_PROFILE "auto" CACHE STRING "Board profile: auto, N16R32, N32R16V")
set_property(CACHE USBPODS_HW_PROFILE PROPERTY STRINGS auto N16R32 N32R16V)
if(DEFINED ENV{USBPODS_HW_PROFILE} AND USBPODS_HW_PROFILE STREQUAL "auto")
    set(USBPODS_HW_PROFILE "$ENV{USBPODS_HW_PROFILE}")
endif()

set(_usbpods_hw_json "${CMAKE_CURRENT_LIST_DIR}/user/config/hw_profile.json")

# 可选：没有 profile 时在 CMake configure 阶段跑一次 esptool。
# 会复位板子，默认关闭；推荐用 user/tools/hw_detect.py 一次性生成 profile。
option(USBPODS_HW_AUTODETECT
       "Run esptool at configure time if user/config/hw_profile.json is absent" OFF)
if(USBPODS_HW_AUTODETECT AND NOT EXISTS "${_usbpods_hw_json}")
    if(DEFINED PYTHON)
        set(_usbpods_python "${PYTHON}")
    else()
        find_program(_usbpods_python NAMES python3 python REQUIRED)
    endif()
    execute_process(
        COMMAND "${_usbpods_python}" "${CMAKE_CURRENT_LIST_DIR}/user/tools/hw_detect.py"
                --port "$ENV{ESPPORT}" --output "${_usbpods_hw_json}"
        RESULT_VARIABLE _usbpods_detect_rc
        OUTPUT_VARIABLE _usbpods_detect_out
        ERROR_VARIABLE _usbpods_detect_err)
    if(NOT _usbpods_detect_rc EQUAL 0)
        message(WARNING "[usbpods] hardware detect failed: ${_usbpods_detect_err}")
    else()
        message(STATUS "[usbpods] ${_usbpods_detect_out}")
    endif()
endif()

set(_usbpods_flash_mb "")

if(NOT USBPODS_HW_PROFILE STREQUAL "auto")
    if(USBPODS_HW_PROFILE STREQUAL "N16R32")
        set(_usbpods_flash_mb 16)
    elseif(USBPODS_HW_PROFILE STREQUAL "N32R16V")
        set(_usbpods_flash_mb 32)
    else()
        message(FATAL_ERROR "Unknown USBPODS_HW_PROFILE='${USBPODS_HW_PROFILE}'")
    endif()
elseif(EXISTS "${_usbpods_hw_json}")
    file(READ "${_usbpods_hw_json}" _usbpods_hw_text)
    string(JSON _usbpods_flash_mb ERROR_VARIABLE _usbpods_hw_error
           GET "${_usbpods_hw_text}" flash_mb)
    if(_usbpods_hw_error)
        message(FATAL_ERROR "Invalid ${_usbpods_hw_json}: ${_usbpods_hw_error}")
    endif()
else()
    # 保守回退：16 MB header 在两种模组上都能启动；32 MB 模组只会
    # 告警并按 16 MB 使用（esp_flash_spi_init.c:586）。
    set(_usbpods_flash_mb 16)
    message(WARNING
        "[usbpods] no user/config/hw_profile.json: using conservative 16 MB flash. "
        "It boots on N16R32 and N32R16V, but N32R16V cannot use its upper 16 MB. "
        "Run user/tools/hw_detect.py --port <debug-port>, or --profile N32R16V.")
endif()

if(NOT _usbpods_flash_mb MATCHES "^(16|32)$")
    message(FATAL_ERROR
        "Unsupported flash size '${_usbpods_flash_mb}' MB; supported: 16, 32")
endif()
set(USBPODS_HW_FLASH_MB "${_usbpods_flash_mb}" CACHE INTERNAL
    "Locked flash size (MB)" FORCE)

# 本次构建的 Flash 选择写成 build/ 下的 defaults 片段；不污染受版本控制的配置。
set(_usbpods_hw_defaults "${CMAKE_BINARY_DIR}/sdkconfig.defaults.hw")
if(USBPODS_HW_FLASH_MB EQUAL 32)
    file(WRITE "${_usbpods_hw_defaults}"
        "# Generated by CMake for N32R16V (32 MB flash); do not edit.\n"
        "CONFIG_ESPTOOLPY_FLASHSIZE_32MB=y\n"
        "# CONFIG_ESPTOOLPY_FLASHSIZE_16MB is not set\n")
else()
    file(WRITE "${_usbpods_hw_defaults}"
        "# Generated by CMake for N16R32 (16 MB flash); do not edit.\n"
        "CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y\n"
        "# CONFIG_ESPTOOLPY_FLASHSIZE_32MB is not set\n")
endif()

# kconfig.cmake 会自动为每个 defaults 文件追加 .${IDF_TARGET}，所以
# sdkconfig.defaults.esp32s31 在 sdkconfig.defaults 之后加载；生成的
# hw 片段放在最后，因此 32MB 选择会覆盖前面的 16MB 回退项。
set(SDKCONFIG_DEFAULTS
    "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults"
    "${_usbpods_hw_defaults}")

# 可选：本地非关键覆盖，文件被 gitignore。始终把路径加入 configure
# 依赖（含不存在时），这样首次创建该文件也能触发 CMake 重新配置。
set(_usbpods_local_defaults "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults.local")
if(EXISTS "${_usbpods_local_defaults}")
    list(APPEND SDKCONFIG_DEFAULTS "${_usbpods_local_defaults}")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${_usbpods_local_defaults}")

# ==============================================================================
# 3) 让 defaults 真正成为权威：输入变化时丢弃旧 sdkconfig
# ==============================================================================
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults"
    "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults.esp32s31")
if(EXISTS "${_usbpods_hw_json}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                 "${_usbpods_hw_json}")
endif()

file(SHA256 "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults" _usbpods_h1)
file(SHA256 "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults.esp32s31" _usbpods_h2)
file(SHA256 "${_usbpods_hw_defaults}" _usbpods_h3)
set(_usbpods_defaults_hash "${_usbpods_h1}${_usbpods_h2}${_usbpods_h3}")

if(EXISTS "${_usbpods_local_defaults}")
    file(SHA256 "${_usbpods_local_defaults}" _usbpods_h4)
    string(APPEND _usbpods_defaults_hash "${_usbpods_h4}")
endif()

# 放在工程根，避免 idf.py fullclean 删掉 build/ 后丢失上次 defaults 哈希。
set(_usbpods_hash_stamp "${CMAKE_CURRENT_LIST_DIR}/.usbpods_defaults.sha256")

if(SDKCONFIG)
    set(_usbpods_sdkconfig "${SDKCONFIG}")
else()
    set(_usbpods_sdkconfig "${CMAKE_CURRENT_LIST_DIR}/sdkconfig")
endif()
get_filename_component(_usbpods_sdkconfig "${_usbpods_sdkconfig}" ABSOLUTE
                       BASE_DIR "${CMAKE_CURRENT_LIST_DIR}")

if(EXISTS "${_usbpods_hash_stamp}")
    file(READ "${_usbpods_hash_stamp}" _usbpods_old_hash)
    if(NOT _usbpods_old_hash STREQUAL _usbpods_defaults_hash
       AND EXISTS "${_usbpods_sdkconfig}")
        file(REMOVE "${_usbpods_sdkconfig}")
        message(STATUS
            "[usbpods] locked defaults changed: removed ${_usbpods_sdkconfig}; "
            "kconfgen will regenerate it.")
    endif()
endif()
file(WRITE "${_usbpods_hash_stamp}" "${_usbpods_defaults_hash}")

# ==============================================================================
# 4) IDF project + 构建期配置守卫
# ==============================================================================
# user/components 是第三方包装组件；user/src 下的子目录是应用层组件。
# 应用代码已移到 user/ 下，EXTRA_COMPONENT_DIRS 继续给 IDF 组件系统提供路径。
set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/user/components"
    "${CMAKE_CURRENT_LIST_DIR}/user/src")

# ESP-IDF 6.1's component_validation.cmake checks its own wpa_supplicant /
# esp_wifi private include directories and emits CMake warnings. Those are
# IDF-internal findings, not project errors and not fixable from this tree.
# Raise the message threshold while IDF configures; restore it afterwards so
# project warnings still show. This hides CMake warnings/status only, never
# compiler errors or FATAL_ERROR.
option(USBPODS_QUIET_IDF_CMAKE
       "Suppress ESP-IDF-internal CMake validation warnings" ON)
if(USBPODS_QUIET_IDF_CMAKE)
    set(_usbpods_saved_cmake_log_level "${CMAKE_MESSAGE_LOG_LEVEL}")
    set(CMAKE_MESSAGE_LOG_LEVEL ERROR)
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(usbpods_s31)

if(USBPODS_QUIET_IDF_CMAKE)
    if(DEFINED _usbpods_saved_cmake_log_level)
        set(CMAKE_MESSAGE_LOG_LEVEL "${_usbpods_saved_cmake_log_level}")
    else()
        unset(CMAKE_MESSAGE_LOG_LEVEL)
    endif()
endif()

set(USBPODS_HW_PROFILE_SELECTED "${USBPODS_HW_PROFILE}" CACHE INTERNAL
    "Selected hardware profile (auto or explicit override)")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/verify_locked_config.cmake")

add_custom_target(usbpods_config_guard ALL
    COMMAND "${CMAKE_COMMAND}"
            "-DUSBPODS_SDKCONFIG_JSON=${CMAKE_BINARY_DIR}/config/sdkconfig.json"
            "-DUSBPODS_HW_FLASH_MB=${USBPODS_HW_FLASH_MB}"
            "-DUSBPODS_HW_JSON=${_usbpods_hw_json}"
            "-DUSBPODS_HW_PROFILE_SELECTED=${USBPODS_HW_PROFILE_SELECTED}"
            -P "${CMAKE_CURRENT_LIST_DIR}/cmake/verify_locked_config.cmake"
    VERBATIM)

if(TARGET ${CMAKE_PROJECT_NAME}.elf)
    add_dependencies(${CMAKE_PROJECT_NAME}.elf usbpods_config_guard)
endif()
