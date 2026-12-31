cmake_minimum_required(VERSION 3.20)
project(pd-remotefm1 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# --- System Dependencies (Debian 13) ---
find_package(PkgConfig REQUIRED)
pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)
pkg_check_modules(LIBUSB REQUIRED IMPORTED_TARGET libusb-1.0)
find_package(Threads REQUIRED)

# Pure Data headers (from `puredata-dev` package)
find_path(PD_INCLUDE_DIR m_pd.h
    PATHS /usr/include /usr/include/pd /usr/local/include/pd
    REQUIRED
)

# --- Embedded WAMR (wasm-micro-runtime) ---
# Configure WAMR as a lightweight, single-threaded interpreter (no JIT overhead)
set(WAMR_BUILD_PLATFORM "linux")
set(WAMR_BUILD_INTERP 1)
set(WAMR_BUILD_FAST_INTERP 1)
set(WAMR_BUILD_AOT 0)
set(WAMR_BUILD_JIT 0)
set(WAMR_BUILD_LIBC_BUILTIN 1)
set(WAMR_BUILD_LIBC_WASI 0)
set(WAMR_BUILD_MULTI_MODULE 0)
set(WAMR_BUILD_THREAD_MGR 0)

set(WAMR_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/wasm-micro-runtime")
include("${WAMR_ROOT_DIR}/build-scripts/runtime_lib.cmake")
add_library(vmlib STATIC ${WAMR_RUNTIME_LIB_SOURCE})
target_include_directories(vmlib PUBLIC ${WAMR_ROOT_DIR}/core/iwasm/include)

# --- Shared Core & Protocol Library ---
add_library(rfm1_engine STATIC
    src/rfm1_loader.c       # WAMR + native .so ABI 6 loader
    src/rfm1_registry.c     # Thread-safe instance focus registry
    src/rfm1_protocol.c     # PROTOCOL.md HELLO & TILES RLE encoder
    src/rfm1_transport.c    # Linux ALSA rawmidi + libusb bulk transport
)

target_include_directories(rfm1_engine PUBLIC
    src
    ${PD_INCLUDE_DIR}
    "${CMAKE_CURRENT_SOURCE_DIR}/vendor/FM1VST/core-api"
)

target_link_libraries(rfm1_engine PUBLIC
    vmlib
    PkgConfig::ALSA
    PkgConfig::LIBUSB
    Threads::Threads
    dl
    m
)

# Helper function to configure Pure Data `.pd_linux` externals
function(add_pd_external TARGET_NAME)
    add_library(${TARGET_NAME} MODULE ${ARGN})
    set_target_properties(${TARGET_NAME} PROPERTIES
        PREFIX ""
        SUFFIX ".pd_linux"
    )
    target_link_libraries(${TARGET_NAME} PRIVATE rfm1_engine)
    # Allow undefined Pd symbols (resolved by the pd host binary at dlopen time)
    target_link_options(${TARGET_NAME} PRIVATE "-Wl,--allow-shlib-undefined")
endfunction()

# --- Pure Data Externals ---
add_pd_external(fm1_core~ src/pd_fm1_core.c)
add_pd_external(fm1_hardware src/pd_fm1_hardware.c)

# --- Milestone 1 Headless Verification CLI ---
add_executable(test_rfm1_headless tests/test_rfm1_headless.c)
target_link_libraries(test_rfm1_headless PRIVATE rfm1_engine)
