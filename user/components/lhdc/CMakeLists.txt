# Savitech LHDC V5 encoder: Rust staticlib (user/third_party/lhdcv5) + its C wrapper.
#
# The Rust crate is no_std and allocates through newlib malloc/free (see
# src/rt.rs), so the archive links directly into the IDF firmware.  The
# staticlib is built here, at IDF build time, for the S31's rv32imafc core.
set(LHDC_RUST_DIR "${CMAKE_CURRENT_LIST_DIR}/../../third_party/lhdcv5")
set(LHDC_RUST_TARGET "riscv32imafc-unknown-none-elf")
set(LHDC_RUST_LIB "${LHDC_RUST_DIR}/target/${LHDC_RUST_TARGET}/release/liblhdcv5.a")

idf_component_register(
    SRCS
        "${LHDC_RUST_DIR}/src/lhdcv5BT_enc.c"
    INCLUDE_DIRS
        "${LHDC_RUST_DIR}/include"
)

find_program(CARGO_EXECUTABLE cargo)
if(NOT CARGO_EXECUTABLE)
    message(FATAL_ERROR "cargo not found: install Rust and 'rustup target add ${LHDC_RUST_TARGET}'")
endif()

file(GLOB_RECURSE LHDC_RUST_SOURCES CONFIGURE_DEPENDS
     "${LHDC_RUST_DIR}/src/*.rs")

# S31 是 rv32imafcb；默认 Rust target 只到 C。把 B 扩展交给 LLVM，
# 让位域/符号处理走 zbb/zbs（FFT/熵编码热路径）。
set(LHDC_RUSTFLAGS "-C target-feature=+zbb,+zbs,+zba")

add_custom_command(
    OUTPUT "${LHDC_RUST_LIB}"
    COMMAND "${CMAKE_COMMAND}" -E env "RUSTFLAGS=${LHDC_RUSTFLAGS}"
            "${CARGO_EXECUTABLE}" build --release --lib --target "${LHDC_RUST_TARGET}"
    WORKING_DIRECTORY "${LHDC_RUST_DIR}"
    DEPENDS
        "${LHDC_RUST_DIR}/Cargo.toml"
        "${LHDC_RUST_DIR}/Cargo.lock"
        ${LHDC_RUST_SOURCES}
    COMMENT "Building lhdcv5 Rust staticlib (${LHDC_RUST_TARGET})"
    VERBATIM
)

add_custom_target(lhdcv5_rust DEPENDS "${LHDC_RUST_LIB}")
add_dependencies(${COMPONENT_LIB} lhdcv5_rust)

# The C wrapper references the Rust FFI; the archive is pulled in at final link.
target_link_libraries(${COMPONENT_LIB} INTERFACE "${LHDC_RUST_LIB}")

# Upstream Android code is not written to this project's -Werror standard.
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error -O2)
