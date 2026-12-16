file(GLOB service_srcs
    "${CMAKE_CURRENT_LIST_DIR}/mode/*.c"
    "${CMAKE_CURRENT_LIST_DIR}/settings/*.c"
    "${CMAKE_CURRENT_LIST_DIR}/system/*.c"
    "${CMAKE_CURRENT_LIST_DIR}/system/*.cpp"
)

idf_component_register(
    SRCS ${service_srcs}
    INCLUDE_DIRS
        "${CMAKE_CURRENT_LIST_DIR}/.."
    REQUIRES
        bt
        nvs_flash
        esp_timer
        esp_hw_support
        esp_psram
        spi_flash
        esp_driver_tsens
)
