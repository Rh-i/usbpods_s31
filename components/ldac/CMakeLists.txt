# Sony libldac / ldacBT：只编译 CMakeLists 中列出的两个聚合源文件。
# 上游用 CMake 生成共享库；这里作为 IDF 静态组件编进固件，不改上游源码。
idf_component_register(
    SRCS
        "${CMAKE_CURRENT_LIST_DIR}/../../third_party/ldacBT/libldac/src/ldaclib.c"
        "${CMAKE_CURRENT_LIST_DIR}/../../third_party/ldacBT/libldac/src/ldacBT.c"
        "${CMAKE_CURRENT_LIST_DIR}/../../third_party/ldacBT/libldac/abr/src/ldacBT_abr.c"
    INCLUDE_DIRS
        "${CMAKE_CURRENT_LIST_DIR}/../../third_party/ldacBT/libldac/inc"
        "${CMAKE_CURRENT_LIST_DIR}/../../third_party/ldacBT/libldac/src"
        "${CMAKE_CURRENT_LIST_DIR}/../../third_party/ldacBT/libldac/abr/inc"
)

# 与上游 LDAC_SOFT_FLOAT=ON 对齐：S31 是 RISC-V，固定点实现最稳。
target_compile_definitions(${COMPONENT_LIB} PRIVATE _32BIT_FIXED_POINT)

# 第三方源码不按本工程的 -Werror 标准要求。
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error)
