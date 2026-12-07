# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
#
# Opt-in reproducible third-party integration and head-to-head benchmark suite.
# Enable with `-DATLAS_BUILD_INTEGRATIONS=ON`.

include(FetchContent)

# 1. ChaN FatFs R0.16 (external_fs_backend validation + head-to-head benchmark)
FetchContent_Declare(
    chan_fatfs
    GIT_REPOSITORY https://github.com/abbrev/fatfs.git
    GIT_TAG        R0.16
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(chan_fatfs)

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fatfs_src")
configure_file("${chan_fatfs_SOURCE_DIR}/source/ff.c" "${CMAKE_CURRENT_BINARY_DIR}/fatfs_src/ff.c" COPYONLY)
configure_file("${chan_fatfs_SOURCE_DIR}/source/ff.h" "${CMAKE_CURRENT_BINARY_DIR}/fatfs_src/ff.h" COPYONLY)
configure_file("${chan_fatfs_SOURCE_DIR}/source/diskio.h" "${CMAKE_CURRENT_BINARY_DIR}/fatfs_src/diskio.h" COPYONLY)
configure_file("${chan_fatfs_SOURCE_DIR}/source/ffunicode.c" "${CMAKE_CURRENT_BINARY_DIR}/fatfs_src/ffunicode.c" COPYONLY)
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/fatfs/ffconf.h" "${CMAKE_CURRENT_BINARY_DIR}/fatfs_src/ffconf.h" COPYONLY)

add_library(atlas_ext_fatfs STATIC
    "${CMAKE_CURRENT_BINARY_DIR}/fatfs_src/ff.c"
    "${CMAKE_CURRENT_BINARY_DIR}/fatfs_src/ffunicode.c"
    fatfs/fatfs_diskio_bridge.cpp
)
target_include_directories(atlas_ext_fatfs PUBLIC
    "${CMAKE_CURRENT_BINARY_DIR}/fatfs_src"
    "${CMAKE_CURRENT_SOURCE_DIR}/fatfs"
)
target_link_libraries(atlas_ext_fatfs PUBLIC atlas::block atlas::core)

add_executable(atlas_integration_fatfs_bench fatfs/test_fatfs_bench.cpp)
target_link_libraries(atlas_integration_fatfs_bench PRIVATE
    atlas_ext_fatfs
    atlas::adapters
    atlas::cache
    atlas::fat
    atlas::littlefs
    atlas::sim
    atlas::vfs
)
target_compile_options(atlas_integration_fatfs_bench PRIVATE -O2 -Wall -Wextra)
add_test(NAME IntegrationFatFsAndBench COMMAND atlas_integration_fatfs_bench)

# 2. FreeRTOS-Kernel V11.3.3 (Linux GCC/Posix port + real multi-task freertos_mutex test)
add_library(freertos_config INTERFACE)
target_include_directories(freertos_config SYSTEM INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/freertos")
target_compile_definitions(freertos_config INTERFACE projCOVERAGE_TEST=0)
set(FREERTOS_PORT GCC_POSIX CACHE STRING "" FORCE)

FetchContent_Declare(
    freertos_kernel
    GIT_REPOSITORY https://github.com/FreeRTOS/FreeRTOS-Kernel.git
    GIT_TAG        V11.3.3
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(freertos_kernel)

add_executable(atlas_integration_freertos freertos/test_freertos_posix.cpp)
target_link_libraries(atlas_integration_freertos PRIVATE
    freertos_kernel
    atlas::adapters
    atlas::compat_syscalls
    atlas::littlefs
    atlas::sim
    atlas::vfs
)
target_compile_options(atlas_integration_freertos PRIVATE -O2 -Wall -Wextra)
add_test(NAME IntegrationFreeRTOSPosix COMMAND atlas_integration_freertos)

# 3. Eclipse FileX v6.5.2 (FX_STANDALONE_ENABLE on Linux + external_fs_backend + benchmark)
set(FX_STANDALONE_ENABLE ON CACHE BOOL "" FORCE)
set(THREADX_ARCH "linux" CACHE STRING "" FORCE)
set(THREADX_TOOLCHAIN "gnu" CACHE STRING "" FORCE)

FetchContent_Declare(
    eclipse_filex
    GIT_REPOSITORY https://github.com/eclipse-threadx/filex.git
    GIT_TAG        v6.5.2.202603_rel
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(eclipse_filex)

add_executable(atlas_integration_filex_bench filex/test_filex_bench.cpp)
target_link_libraries(atlas_integration_filex_bench PRIVATE
    azrtos::filex
    atlas::adapters
    atlas::sim
    atlas::vfs
)
target_compile_options(atlas_integration_filex_bench PRIVATE -O2 -Wall -Wextra)
add_test(NAME IntegrationFileXAndBench COMMAND atlas_integration_filex_bench)

# 4. Eclipse ThreadX v6.5.2 (Linux POSIX port — requires 32-bit x86 toolchain, e.g. `nix develop .#threadx`)
set(_atlas_default_threadx OFF)
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(_atlas_default_threadx ON)
endif()
option(ATLAS_BUILD_THREADX_INTEGRATION "Build Eclipse ThreadX Linux POSIX integration (requires 32-bit x86)" ${_atlas_default_threadx})

if(ATLAS_BUILD_THREADX_INTEGRATION)
    set(THREADX_ARCH "linux" CACHE STRING "" FORCE)
    set(THREADX_TOOLCHAIN "gnu" CACHE STRING "" FORCE)

    FetchContent_Declare(
        eclipse_threadx
        GIT_REPOSITORY https://github.com/eclipse-threadx/threadx.git
        GIT_TAG        v6.5.2.202603_rel
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(eclipse_threadx)

    add_executable(atlas_integration_threadx threadx/test_threadx_posix.cpp)
    target_link_libraries(atlas_integration_threadx PRIVATE
        azrtos::threadx
        atlas::adapters
        atlas::compat_syscalls
        atlas::littlefs
        atlas::sim
        atlas::vfs
        pthread
    )
    target_compile_options(atlas_integration_threadx PRIVATE -O2 -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Werror)
    add_test(NAME IntegrationThreadXPosix COMMAND atlas_integration_threadx)
endif()
