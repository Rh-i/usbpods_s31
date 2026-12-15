file(GLOB device_srcs
    "${CMAKE_CURRENT_LIST_DIR}/bt/*.c"
    "${CMAKE_CURRENT_LIST_DIR}/bt/codec/*.c"
    "${CMAKE_CURRENT_LIST_DIR}/usb/*.c"
)

idf_component_register(
    SRCS ${device_srcs}
    INCLUDE_DIRS
        "${CMAKE_CURRENT_LIST_DIR}/.."
    REQUIRES
        bsp
        service
        btstack
        btstack_config
        bt
        fdk-aac
        ldac
        lhdc
        espressif__tinyusb
        espressif__esp_asrc
        nvs_flash
        esp_timer
        spi_flash
    WHOLE_ARCHIVE
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    HAVE_AAC_FDK=1
    HAVE_AACELD=1
    HAVE_LDAC=1
    HAVE_LHDC=1
)

idf_component_get_property(tusb_lib espressif__tinyusb COMPONENT_LIB)
target_include_directories(${tusb_lib} PUBLIC "${CMAKE_CURRENT_LIST_DIR}/usb")
