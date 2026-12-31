cmake_minimum_required(VERSION 3.20)
project(pd-remotefm1 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# --- Embedded WAMR (wasm-micro-runtime) ---
# Interpreter only. WASI libc is required: .rfm1 modules import
# wasi_snapshot_preview1 (fd_write, clock_time_get, proc_exit, ..).
set(WAMR_BUILD_PLATFORM "linux")
set(WAMR_BUILD_INTERP 1)
set(WAMR_BUILD_FAST_INTERP 1)
set(WAMR_BUILD_AOT 0)
set(WAMR_BUILD_JIT 0)
set(WAMR_BUILD_LIBC_BUILTIN 1)
set(WAMR_BUILD_LIBC_WASI 1)
set(WAMR_BUILD_MULTI_MODULE 0)
set(WAMR_BUILD_THREAD_MGR 0)

set(WAMR_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/wasm-micro-runtime")
include("${WAMR_ROOT_DIR}/build-scripts/runtime_lib.cmake")
add_library(vmlib STATIC ${WAMR_RUNTIME_LIB_SOURCE})
target_include_directories(vmlib PUBLIC ${WAMR_ROOT_DIR}/core/iwasm/include)

# --- .rfm1 core loader (shared by the headless test and the Pd external) ---
add_library(rfm1_core STATIC src/rfm1_loader.c)
target_include_directories(rfm1_core PUBLIC src "${CMAKE_CURRENT_SOURCE_DIR}/vendor/FM1VST/core-api")
target_link_libraries(rfm1_core PUBLIC vmlib dl m)

# --- Milestone 1 headless verification CLI ---
add_executable(test_rfm1_headless tests/test_rfm1_headless.c)
target_link_libraries(test_rfm1_headless PRIVATE rfm1_core)

# --- Milestones 2-3: Pd externals and Linux hardware transport ---
# Built only once their sources exist and the system dependencies are installed.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(ALSA IMPORTED_TARGET alsa)
    pkg_check_modules(LIBUSB IMPORTED_TARGET libusb-1.0)
endif()
find_package(Threads QUIET)
find_path(PD_INCLUDE_DIR m_pd.h PATHS /usr/include /usr/include/pd /usr/local/include/pd)

if(PD_INCLUDE_DIR AND ALSA_FOUND AND LIBUSB_FOUND AND Threads_FOUND
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/pd_fm1_core.c"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/pd_fm1_hardware.c")

    add_library(rfm1_engine STATIC
        src/rfm1_registry.c
        src/rfm1_protocol.c
        src/rfm1_transport.c
    )
    target_include_directories(rfm1_engine PUBLIC src ${PD_INCLUDE_DIR})
    target_link_libraries(rfm1_engine PUBLIC rfm1_core PkgConfig::ALSA PkgConfig::LIBUSB Threads::Threads)

    function(add_pd_external TARGET_NAME)
        add_library(${TARGET_NAME} MODULE ${ARGN})
        set_target_properties(${TARGET_NAME} PROPERTIES PREFIX "" SUFFIX ".pd_linux")
        target_link_libraries(${TARGET_NAME} PRIVATE rfm1_engine)
        target_link_options(${TARGET_NAME} PRIVATE "-Wl,--allow-shlib-undefined")
    endfunction()

    add_pd_external(fm1_core~ src/pd_fm1_core.c)
    add_pd_external(fm1_hardware src/pd_fm1_hardware.c)

endif()
