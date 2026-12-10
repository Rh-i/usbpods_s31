# ============================================================================
# Locked configuration guard.
#
# Used twice:
#   1. include() after project(): verifies the generated sdkconfig.json.
#   2. cmake -P from the usbpods_config_guard target on every build: catches
#      sdkconfig drift introduced by the extension's menuconfig without CMake
#      re-running, and catches a hw_profile.json changed after configure.
# ============================================================================

if(NOT DEFINED USBPODS_HW_FLASH_MB)
    message(FATAL_ERROR "USBPODS_HW_FLASH_MB is not defined")
endif()

if(DEFINED USBPODS_SDKCONFIG_JSON)
    set(_usbpods_cfg "${USBPODS_SDKCONFIG_JSON}")
else()
    set(_usbpods_cfg "${CMAKE_BINARY_DIR}/config/sdkconfig.json")
endif()

if(NOT EXISTS "${_usbpods_cfg}")
    message(FATAL_ERROR "Missing ${_usbpods_cfg}; configuration did not complete.")
endif()
file(READ "${_usbpods_cfg}" _usbpods_cfg_json)

# If hw_profile.json changed after configure, the current binary is still
# configured for the old flash size. Fail until the user reconfigures.
if(DEFINED USBPODS_HW_JSON AND EXISTS "${USBPODS_HW_JSON}")
    file(READ "${USBPODS_HW_JSON}" _usbpods_profile_text)
    string(JSON _usbpods_profile_flash ERROR_VARIABLE _usbpods_profile_err
           GET "${_usbpods_profile_text}" flash_mb)
    if(NOT _usbpods_profile_err AND
       NOT "${_usbpods_profile_flash}" STREQUAL "${USBPODS_HW_FLASH_MB}")
        message(FATAL_ERROR
            "hw_profile.json says ${_usbpods_profile_flash} MB, but this build was "
            "configured for ${USBPODS_HW_FLASH_MB} MB. Run 'idf.py reconfigure'.")
    endif()
endif()

function(usbpods_expect key expected)
    string(JSON _val ERROR_VARIABLE _err GET "${_usbpods_cfg_json}" "${key}")
    if(_err)
        message(FATAL_ERROR "Locked config: ${key} missing (${_err})")
    endif()
    if(NOT "${_val}" STREQUAL "${expected}")
        message(FATAL_ERROR
            "Locked config mismatch: ${key}='${_val}', expected '${expected}'.\n"
            "The generated sdkconfig drifted from sdkconfig.defaults / hw_profile.json.\n"
            "Delete the stale sdkconfig and rebuild from defaults.")
    endif()
endfunction()

usbpods_expect(IDF_TARGET "esp32s31")
usbpods_expect(ESPTOOLPY_FLASHSIZE "${USBPODS_HW_FLASH_MB}MB")
usbpods_expect(ESPTOOLPY_FLASHMODE "dio")
usbpods_expect(ESPTOOLPY_FLASHFREQ "80m")
usbpods_expect(SPIRAM "ON")
usbpods_expect(SPIRAM_MODE_OCT "ON")
usbpods_expect(SPIRAM_SPEED "200")
usbpods_expect(SPIRAM_USE_MALLOC "ON")
usbpods_expect(SPIRAM_BOOT_HW_INIT "ON")
usbpods_expect(SPIRAM_BOOT_INIT "ON")
usbpods_expect(SPIRAM_IGNORE_NOTFOUND "OFF")
usbpods_expect(BT_ENABLED "ON")
usbpods_expect(BT_CONTROLLER_ONLY "ON")
usbpods_expect(BT_CONTROLLER_ENABLED "ON")
usbpods_expect(BTDM_CTRL_MODE_BR_EDR_ONLY "ON")
usbpods_expect(BT_CTRL_BR_EDR_ACLU_TX_BUF_NB "10")
usbpods_expect(PARTITION_TABLE_CUSTOM "ON")
usbpods_expect(PARTITION_TABLE_CUSTOM_FILENAME "partitions.csv")
usbpods_expect(ESP_CONSOLE_USB_SERIAL_JTAG "ON")
usbpods_expect(FREERTOS_HZ "1000")
usbpods_expect(ESP_DEFAULT_CPU_FREQ_MHZ "320")
usbpods_expect(FREERTOS_UNICORE "OFF")
