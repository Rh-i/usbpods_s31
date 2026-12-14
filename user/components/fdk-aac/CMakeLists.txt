# ==============================================================================
# FDK-AAC 2.0.3 IDF 组件（编码器子集）
#
# 直接编译 user/third_party/fdk-aac 的源文件，不调用 add_subdirectory：
# IDF 6.1 的组件依赖扫描以 script 模式执行 CMakeLists，add_subdirectory
# 在该模式下不可用。
#
# 只编译 AAC-LC 编码器需要的目录；decoder/SAC/DRC 不进入固件。
# ==============================================================================
set(FDK_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../third_party/fdk-aac")

file(GLOB fdk_srcs
    "${FDK_ROOT}/libAACenc/src/*.cpp"
    "${FDK_ROOT}/libArithCoding/src/*.cpp"
    "${FDK_ROOT}/libFDK/src/*.cpp"
    "${FDK_ROOT}/libMpegTPEnc/src/*.cpp"
    "${FDK_ROOT}/libPCMutils/src/*.cpp"
    "${FDK_ROOT}/libSBRenc/src/*.cpp"
    "${FDK_ROOT}/libSACenc/src/*.cpp"
    "${FDK_ROOT}/libSYS/src/*.cpp"
)

idf_component_register(
    SRCS ${fdk_srcs}
    INCLUDE_DIRS
        "${FDK_ROOT}/libAACenc/include"
        "${FDK_ROOT}/libSYS/include"
    PRIV_INCLUDE_DIRS
        "${FDK_ROOT}/libArithCoding/include"
        "${FDK_ROOT}/libFDK/include"
        "${FDK_ROOT}/libMpegTPEnc/include"
        "${FDK_ROOT}/libSBRenc/include"
        "${FDK_ROOT}/libSACenc/include"
        "${FDK_ROOT}/libPCMutils/include"
)

# FDK 是 C++98 代码；用 gnu++11 编译，关闭异常/RTTI。-O2 优先实时性/I-cache。
target_compile_options(${COMPONENT_LIB} PRIVATE
    -std=gnu++11
    -O2
    -ffunction-sections
    -fdata-sections
    -fno-exceptions
    -fno-rtti
    -Wno-error
)
