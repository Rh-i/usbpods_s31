idf_component_register(
    SRCS
        "console.c"
        "console_util.c"
        "console_cmd_core.c"
        "console_cmd_slots.c"
        "console_cmd_tail.c"
    INCLUDE_DIRS
        "${CMAKE_CURRENT_LIST_DIR}/.."
    REQUIRES
        device
        service
        btstack
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    HAVE_AAC_FDK=1
    HAVE_AACELD=1
    HAVE_LDAC=1
    HAVE_LHDC=1
)
