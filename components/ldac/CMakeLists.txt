# Sony libldac / ldacBT：编译上游源码，不改 submodule 工作树。
#
# ldacBT 上游要求 MTU >= 679；项目的 1 字节帧数头 + 672 字节 L2CAP 链路
# 需要允许更小的 MTU，否则 LDAC 初始化失败。这里在构建目录生成一份
# ldacBT.c/internal 的本地副本并降低检查下限，submodule 保持干净。
set(LDAC_SRC_DIR "${CMAKE_CURRENT_LIST_DIR}/../../third_party/ldacBT/libldac/src")
set(LDAC_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/ldac_gen")
file(MAKE_DIRECTORY "${LDAC_GEN_DIR}")

foreach(ldac_file ldacBT.c ldacBT_internal.c ldacBT_internal.h ldacBT_api.c)
    configure_file("${LDAC_SRC_DIR}/${ldac_file}" "${LDAC_GEN_DIR}/${ldac_file}" COPYONLY)
endforeach()

file(READ "${LDAC_GEN_DIR}/ldacBT_internal.h" LDAC_HEADER)
string(REPLACE
    "#define LDACBT_MTU_REQUIRED  679"
    "#define LDACBT_MTU_REQUIRED  679\n#define LDACBT_MTU_MIN_USBPODS 200"
    LDAC_HEADER "${LDAC_HEADER}")
file(WRITE "${LDAC_GEN_DIR}/ldacBT_internal.h" "${LDAC_HEADER}")

file(READ "${LDAC_GEN_DIR}/ldacBT_internal.c" LDAC_INTERNAL)
string(REPLACE
    "if( mtu < LDACBT_MTU_REQUIRED ){"
    "if( mtu < LDACBT_MTU_MIN_USBPODS ){"
    LDAC_INTERNAL "${LDAC_INTERNAL}")
file(WRITE "${LDAC_GEN_DIR}/ldacBT_internal.c" "${LDAC_INTERNAL}")

idf_component_register(
    SRCS
        "${LDAC_SRC_DIR}/ldaclib.c"
        "${LDAC_GEN_DIR}/ldacBT.c"
        "${CMAKE_CURRENT_LIST_DIR}/../../third_party/ldacBT/libldac/abr/src/ldacBT_abr.c"
    INCLUDE_DIRS
        "${LDAC_GEN_DIR}"
        "${CMAKE_CURRENT_LIST_DIR}/../../third_party/ldacBT/libldac/inc"
        "${CMAKE_CURRENT_LIST_DIR}/../../third_party/ldacBT/libldac/src"
        "${CMAKE_CURRENT_LIST_DIR}/../../third_party/ldacBT/libldac/abr/inc"
    PRIV_INCLUDE_DIRS
        "${LDAC_GEN_DIR}"
)

# S31 上固定点比 float 快（实测 96k/990 float 丢帧更多），保持固定点。
target_compile_definitions(${COMPONENT_LIB} PRIVATE _32BIT_FIXED_POINT)

# 第三方源码不按本工程的 -Werror 标准要求；-O3 给 96k/990 多留一点余量。
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error -O3)
