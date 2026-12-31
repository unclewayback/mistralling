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

find_package(Threads QUIET)
find_path(PD_INCLUDE_DIR m_pd.h PATHS /usr/include /usr/include/pd /usr/local/include/pd)
find_path(SAMPLERATE_INCLUDE_DIR samplerate.h)
find_library(SAMPLERATE_LIBRARY NAMES samplerate)

# --- Audio pipe: lock-free rings, sample rate conversion, event queues ---
# Required by the Pd external. Debian: apt install libsamplerate0-dev
if(SAMPLERATE_INCLUDE_DIR AND SAMPLERATE_LIBRARY AND Threads_FOUND)
    add_library(rfm1_pipe STATIC src/rfm1_pipe.c)
    target_include_directories(rfm1_pipe PUBLIC src ${SAMPLERATE_INCLUDE_DIR})
    target_link_libraries(rfm1_pipe PUBLIC ${SAMPLERATE_LIBRARY})

    add_executable(test_rfm1_pipe tests/test_rfm1_pipe.c)
    target_link_libraries(test_rfm1_pipe PRIVATE rfm1_pipe Threads::Threads m)
else()
    message(WARNING "libsamplerate or Threads not found: audio pipe and Pd external disabled (Debian: apt install libsamplerate0-dev)")
endif()

# --- Pure Data externals ---
function(add_pd_external TARGET_NAME OUTPUT_NAME)
    add_library(${TARGET_NAME} MODULE ${ARGN})
    set_target_properties(${TARGET_NAME} PROPERTIES PREFIX "" SUFFIX ".pd_linux" OUTPUT_NAME "${OUTPUT_NAME}")
    target_include_directories(${TARGET_NAME} PRIVATE ${PD_INCLUDE_DIR})
    target_link_libraries(${TARGET_NAME} PRIVATE rfm1_core)
    target_link_options(${TARGET_NAME} PRIVATE "-Wl,--allow-shlib-undefined")
endfunction()

# [fm1_core~] Milestone 1: one core thread per instance, audio via rfm1_pipe
if(PD_INCLUDE_DIR AND TARGET rfm1_pipe AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/pd_fm1_core.c")
    add_pd_external(fm1_core fm1_core~ src/pd_fm1_core.c)
    target_link_libraries(fm1_core PRIVATE rfm1_pipe Threads::Threads)
else()
    message(STATUS "fm1_core~ external not configured (needs m_pd.h, libsamplerate and src/pd_fm1_core.c)")
endif()

# --- Milestones 2-3: Linux hardware transport [fm1_hardware] ---
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(ALSA IMPORTED_TARGET alsa)
    pkg_check_modules(LIBUSB IMPORTED_TARGET libusb-1.0)
endif()

if(ALSA_FOUND AND LIBUSB_FOUND AND Threads_FOUND
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/pd_fm1_hardware.c"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/rfm1_registry.c"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/rfm1_protocol.c"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/rfm1_transport.c")

    add_library(rfm1_engine STATIC
        src/rfm1_registry.c
        src/rfm1_protocol.c
        src/rfm1_transport.c
    )
    target_include_directories(rfm1_engine PUBLIC src ${PD_INCLUDE_DIR})
    target_link_libraries(rfm1_engine PUBLIC rfm1_core PkgConfig::ALSA PkgConfig::LIBUSB Threads::Threads)

    add_pd_external(fm1_hardware fm1_hardware src/pd_fm1_hardware.c)
    target_link_libraries(fm1_hardware PRIVATE rfm1_engine)

endif()
