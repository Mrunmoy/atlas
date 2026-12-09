# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

cmake_minimum_required(VERSION 3.20)

if(NOT TARGET atlas::core)
    project(atlas_examples
        VERSION 0.1.0
        DESCRIPTION "Atlas embedded storage subsystem user examples"
        LANGUAGES CXX
    )
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    find_package(atlas REQUIRED)
endif()

find_package(Threads REQUIRED)

function(atlas_add_example name source)
    add_executable(${name} ${source})
    target_compile_features(${name} PRIVATE cxx_std_20)
    if(COMMAND atlas_apply_warnings)
        atlas_apply_warnings(${name})
    else()
        target_compile_options(${name} PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Wconversion
            -Wsign-conversion
            -Wshadow
            -Werror
        )
    endif()
    target_link_libraries(${name} PRIVATE ${ARGN})
    if(ATLAS_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING)
        add_test(NAME "${name}" COMMAND ${name})
    endif()
endfunction()

# ── Core VFS & Filesystem Examples ───────────────────────────────────────────
atlas_add_example(example_minimal_mount_crud
    minimal_mount_crud/main.cpp
    atlas::littlefs atlas::vfs atlas::sim
)

set(_all_fs_deps atlas::fat atlas::littlefs atlas::vfs atlas::sim)
set(_atlas_use_hfsplus FALSE)
if(TARGET atlas::hfsplus)
    set(_atlas_use_hfsplus TRUE)
    if(TARGET atlas::atlas_vendor_lzfse)
        get_target_property(_lzfse_imported atlas::atlas_vendor_lzfse IMPORTED)
        if(_lzfse_imported)
            get_target_property(_lzfse_inc atlas::atlas_vendor_lzfse INTERFACE_INCLUDE_DIRECTORIES)
            foreach(_dir IN LISTS _lzfse_inc)
                if(NOT EXISTS "${_dir}")
                    message(STATUS "Skipping atlas::hfsplus in example_all_filesystems: missing installed include dir '${_dir}'")
                    set(_atlas_use_hfsplus FALSE)
                endif()
            endforeach()
        endif()
    endif()
endif()
if(_atlas_use_hfsplus)
    list(APPEND _all_fs_deps atlas::hfsplus)
endif()
if(TARGET atlas::exfat)
    list(APPEND _all_fs_deps atlas::exfat)
endif()
if(TARGET atlas::ext)
    list(APPEND _all_fs_deps atlas::ext)
endif()
atlas_add_example(example_all_filesystems
    all_filesystems/main.cpp
    ${_all_fs_deps}
)
if(_atlas_use_hfsplus)
    target_compile_definitions(example_all_filesystems PRIVATE ATLAS_EXAMPLE_HAS_HFSPLUS=1)
endif()
if(TARGET atlas::exfat)
    target_compile_definitions(example_all_filesystems PRIVATE ATLAS_EXAMPLE_HAS_EXFAT=1)
endif()
if(TARGET atlas::ext)
    target_compile_definitions(example_all_filesystems PRIVATE ATLAS_EXAMPLE_HAS_EXT=1)
endif()

atlas_add_example(example_strict_bare_metal
    strict_bare_metal/main.cpp
    atlas::api atlas::cache atlas::littlefs atlas::sim
)

atlas_add_example(example_multi_volume_concurrent
    multi_volume_concurrent/main.cpp
    atlas::adapters atlas::api atlas::cache atlas::littlefs atlas::fat atlas::sim Threads::Threads
)

# ── API Profiles & Standard C/C++ Interop ────────────────────────────────────
set(_hybrid_deps atlas::api atlas::littlefs atlas::sim)
if(TARGET atlas::compat_syscalls)
    list(APPEND _hybrid_deps atlas::compat_syscalls)
endif()
atlas_add_example(example_hybrid_posix_and_strict
    hybrid_posix_and_strict/main.cpp
    ${_hybrid_deps}
)
if(TARGET atlas::compat_syscalls)
    target_compile_definitions(example_hybrid_posix_and_strict PRIVATE ATLAS_EXAMPLE_HAS_COMPAT_SYSCALLS=1)
endif()

atlas_add_example(example_api_switching
    api_switching/main.cpp
    atlas::api atlas::littlefs atlas::sim
)

# ── VFS Page Caching & Durability ────────────────────────────────────────────
if(TARGET atlas::ext)
    atlas_add_example(example_page_cache_durability
        page_cache_durability/main.cpp
        atlas::ext atlas::vfs atlas::sim
    )
endif()

# ── Asynchronous Block, Extent-File & Bare-Metal DAQ ─────────────────────────
atlas_add_example(example_async_block_and_file
    async_block_and_file/main.cpp
    atlas::vfs atlas::block atlas::core
)

atlas_add_example(example_bare_metal_daq_stalls
    bare_metal_daq_stalls/main.cpp
    atlas::vfs atlas::block atlas::core
)

atlas_add_example(example_async_scheduler
    async_scheduler/main.cpp
    atlas::adapters atlas::scheduler atlas::littlefs atlas::sim Threads::Threads
)

# ── Storage Protocols (Simulated Controllers) ────────────────────────────────
set(_proto_deps atlas::sd atlas::block atlas::core)
if(TARGET atlas::mmc)
    list(APPEND _proto_deps atlas::mmc)
endif()
if(TARGET atlas::nvme)
    list(APPEND _proto_deps atlas::nvme)
endif()
atlas_add_example(example_protocols_sd_mmc_nvme
    protocols_sd_mmc_nvme/main.cpp
    ${_proto_deps}
)
if(TARGET atlas::mmc)
    target_compile_definitions(example_protocols_sd_mmc_nvme PRIVATE ATLAS_EXAMPLE_HAS_MMC=1)
endif()
if(TARGET atlas::nvme)
    target_compile_definitions(example_protocols_sd_mmc_nvme PRIVATE ATLAS_EXAMPLE_HAS_NVME=1)
endif()

# ── RTOS & POSIX/Linux Integration ───────────────────────────────────────────
atlas_add_example(example_rtos_and_posix_integration
    rtos_and_posix_integration/main.cpp
    atlas::adapters atlas::api atlas::scheduler atlas::littlefs atlas::sim Threads::Threads
)
