idf_component_register(
    SRCS
        "app_main.cpp"
        "app/app.cpp"
        "board/board_init.cpp"
        "../code/bsp/bsp_led.cpp"
        "../code/bsp/legacy/pico_w_led_stub.c"
        "../code/device/bt/btstack_avdtp_source.c"
        "../code/device/bt/btstack_port.c"
        "../code/device/bt/codec/codec_aac.c"
        "../code/device/bt/codec/codec_aaceld.c"
        "../code/device/bt/codec/codec_ldac.c"
        "../code/device/bt/codec/codec_lhdc.c"
        "../code/device/bt/codec/codec_registry.c"
        "../code/device/bt/codec/codec_sbc.c"
        "../code/device/bt/stubs/usbpods_stubs.c"
        "../code/device/usb/uac2.c"
        "../code/device/usb/usb_descriptors.c"
        "../code/device/usb/usb_serial.c"
        "../code/service/console/console.c"
        "../code/service/mode/input_mode.c"
        "../code/service/mode/bt_core_mode.c"
        "../code/service/settings/bt_volume.c"
        "../code/service/settings/pair_slots.c"
        "../code/service/settings/settings.c"
        "../code/service/settings/tx_power.c"
        "../code/service/system/cpu_stats.c"
        "../code/service/system/pico_compat.c"
        "../code/service/system/system.cpp"
        "../code/tasks/btstack_task.cpp"
        "../code/tasks/console_task.c"
        "../code/tasks/settings_task.c"
        "../code/tasks/status_led_task.cpp"
        "../code/tasks/usb_task.cpp"
    INCLUDE_DIRS
        "."
        "../code"
        "../code/device/usb"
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
target_include_directories(${tusb_lib} PUBLIC "${CMAKE_CURRENT_LIST_DIR}/../code/device/usb")
