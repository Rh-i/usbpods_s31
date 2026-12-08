idf_component_register(
    SRCS
        "app_main.cpp"
        "app/app.cpp"
        "board/board_init.cpp"
        "../src/bsp/bsp_led.cpp"
        "../src/bsp/led_mode.c"
        "../src/device/bt/btstack_avdtp_source.c"
        "../src/device/bt/btstack_port.c"
        "../src/device/bt/hci_transport_esp32_vhci_s31.c"
        "../src/device/bt/codec/codec_aac.c"
        "../src/device/bt/codec/codec_aaceld.c"
        "../src/device/bt/codec/codec_ldac.c"
        "../src/device/bt/codec/codec_lhdc.c"
        "../src/device/bt/codec/codec_registry.c"
        "../src/device/bt/codec/codec_sbc.c"
        "../src/device/usb/uac2.c"
        "../src/device/usb/usb_descriptors.c"
        "../src/device/usb/usb_serial.c"
        "../src/usbpods_console/console.c"
        "../src/service/mode/input_mode.c"
        "../src/service/mode/bt_core_mode.c"
        "../src/service/settings/bt_volume.c"
        "../src/service/settings/pair_slots.c"
        "../src/service/settings/settings.c"
        "../src/service/settings/tx_power.c"
        "../src/service/system/cpu_stats.c"
        "../src/service/system/pico_compat.c"
        "../src/service/system/system.cpp"
        "../src/tasks/btstack_task.cpp"
        "../src/tasks/console_task.c"
        "../src/tasks/settings_task.c"
        "../src/tasks/status_led_task.cpp"
        "../src/tasks/usb_task.cpp"
    INCLUDE_DIRS
        "."
        "../src"
        "../src/device/usb"
    REQUIRES
        btstack
        btstack_config
        bt
        fdk-aac
        ldac
        lhdc
        esp_driver_rmt
        esp_hw_support
        esp_psram
        esp_timer
        efuse
        espressif__tinyusb
        nvs_flash
        spi_flash
    WHOLE_ARCHIVE
)

# 编解码：SBC 永远启用；AAC-LC 由 FDK-AAC 提供；LDAC 由 ldacBT、LHDC 由 lhdcv5 组件提供
target_compile_definitions(${COMPONENT_LIB} PRIVATE HAVE_AAC_FDK=1 HAVE_AACELD=1 HAVE_LDAC=1 HAVE_LHDC=1)

# TinyUSB 的源码在 espressif__tinyusb 组件里编译，tusb_config.h 必须出现在
# 该组件的包含路径上（usb_device_uac 也用同样的做法）。
idf_component_get_property(tusb_lib espressif__tinyusb COMPONENT_LIB)
target_include_directories(${tusb_lib} PUBLIC "${CMAKE_CURRENT_LIST_DIR}/../src/device/usb")
