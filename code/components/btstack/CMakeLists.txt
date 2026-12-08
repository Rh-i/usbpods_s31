# ==============================================================================
# BTstack v1.8.3 ESP32-S31 接入组件
#
# 只引用 third_party/btstack 的上游源码，不改上游仓库：
#   - Classic-only 源目录 + FreeRTOS/embedded 平台层
#   - ESP32 VHCI 传输、NVS TLV
#   - 配置头来自 components/btstack_config
#
# 上游 port/esp32/components/btstack/CMakeLists.txt 用 CONFIG_BTDM_CTRL_MODE_BTDM
# 作为 Classic 源的门控；S31 是 BR/EDR only，所以这里直接显式加入 src/classic，
# 不修改上游文件。
# ==============================================================================
set(BTSTACK_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../third_party/btstack")

if(NOT EXISTS "${BTSTACK_ROOT}/src/btstack.h")
    message(FATAL_ERROR "BTstack source not found at ${BTSTACK_ROOT}")
endif()

set(btstack_include_dirs
    ${BTSTACK_ROOT}/3rd-party/bluedroid/decoder/include
    ${BTSTACK_ROOT}/3rd-party/bluedroid/encoder/include
    ${BTSTACK_ROOT}/3rd-party/md5
    ${BTSTACK_ROOT}/3rd-party/yxml
    ${BTSTACK_ROOT}/3rd-party/lc3-google/include
    ${BTSTACK_ROOT}/chipset/zephyr
    ${BTSTACK_ROOT}/src/classic
    ${BTSTACK_ROOT}/src
    ${BTSTACK_ROOT}/platform/embedded
    ${BTSTACK_ROOT}/platform/freertos
    ${BTSTACK_ROOT}/port/esp32/components/btstack/include
)

# IDF 6.1 的 SRC_DIRS 只可靠地处理组件内相对路径；这里用 GLOB 显式收集
# 上游源文件，效果等价于上游 CMake 的 src_dirs + exclude_srcs。
file(GLOB btstack_srcs
    ${BTSTACK_ROOT}/src/*.c
    ${BTSTACK_ROOT}/src/classic/*.c
    ${BTSTACK_ROOT}/platform/embedded/*.c
    ${BTSTACK_ROOT}/platform/freertos/*.c
    ${BTSTACK_ROOT}/chipset/zephyr/*.c
    ${BTSTACK_ROOT}/3rd-party/bluedroid/decoder/srce/*.c
    ${BTSTACK_ROOT}/3rd-party/bluedroid/encoder/srce/*.c
    ${BTSTACK_ROOT}/3rd-party/md5/*.c
    ${BTSTACK_ROOT}/3rd-party/yxml/*.c
)

# 与上游一致：排除 embedded run loop / audio / stdin / flash TLV / RTT dump。
list(FILTER btstack_srcs EXCLUDE REGEX
    "platform/embedded/(btstack_audio_embedded|btstack_run_loop_embedded|btstack_stdin_embedded|btstack_tlv_flash_bank|hci_dump_segger_rtt_binary|hci_dump_segger_rtt_stdout)\\.c$")
list(FILTER btstack_srcs EXCLUDE REGEX
    "platform/freertos/btstack_uart_block_freertos\\.c$")

set(btstack_port_srcs
    ${BTSTACK_ROOT}/port/esp32/components/btstack/btstack_port_esp32.c
    ${BTSTACK_ROOT}/port/esp32/components/btstack/btstack_tlv_esp32.c
    # S31 专用 VHCI：发送前检查 esp_vhci_host_check_send_available()
    ${CMAKE_CURRENT_LIST_DIR}/hci_transport_esp32_vhci_s31.c
)

idf_component_register(
    SRCS "${btstack_srcs}" "${btstack_port_srcs}" "${CMAKE_CURRENT_LIST_DIR}/btstack_stubs.c"
    INCLUDE_DIRS "${btstack_include_dirs}"
    REQUIRES btstack_config freertos
    PRIV_REQUIRES bt nvs_flash log
)

# 上游 port 用 Kconfig 的 CONFIG_BTSTACK_INTERNAL_BT 选 VHCI；这里不复制
# 上游 Kconfig，直接用编译定义，避免动上游文件。
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    CONFIG_BTSTACK_INTERNAL_BT=1
    # ESP-IDF 把 FreeRTOS 头放在 freertos/ 子目录，上游为此提供的前缀开关
    HAVE_FREERTOS_INCLUDE_PREFIX=1
)
