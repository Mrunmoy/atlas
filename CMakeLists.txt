# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

cmake_minimum_required(VERSION 3.20)

project(atlas
    VERSION 0.2.0
    DESCRIPTION "Modular OS-independent C++20 embedded storage subsystem"
    LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Deployment profile: STRICT (zero-alloc freestanding), STANDARD (POSIX/libc/std::filesystem), HYBRID (both)
set(ATLAS_PROFILE "STRICT" CACHE STRING "Deployment profile: STRICT, STANDARD, or HYBRID")
set_property(CACHE ATLAS_PROFILE PROPERTY STRINGS STRICT STANDARD HYBRID)

option(ATLAS_BUILD_TESTS "Build Atlas unit, conformance, and integration tests" ON)
option(ATLAS_BUILD_EXAMPLES "Build Atlas examples" OFF)
option(ATLAS_BUILD_BENCHMARKS "Build Atlas benchmarks" OFF)
option(ATLAS_ENABLE_SANITIZERS "Enable ASan + UBSan on host builds" OFF)
option(ATLAS_ENABLE_TSAN "Enable ThreadSanitizer on host builds" OFF)
option(ATLAS_ENABLE_LIBFUZZER "Build Clang libFuzzer targets" OFF)
option(ATLAS_ENABLE_FUSE "Build optional Linux FUSE adapter" OFF)
option(ATLAS_BUILD_INTEGRATIONS "Build optional third-party RTOS/FS integrations and head-to-head benchmarks" OFF)
option(ATLAS_BUILD_MMC "Build portable MMC/eMMC protocol layer" ON)
option(ATLAS_BUILD_NVME "Build portable NVMe protocol layer" ON)
option(ATLAS_BUILD_EXFAT "Build native Microsoft exFAT filesystem" ON)
option(ATLAS_BUILD_EXT "Build native ext2/ext4 filesystem family" ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(atlas)

if(ATLAS_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING)
    enable_testing()
    include(GoogleTest)
    find_package(GTest QUIET)
    if(NOT GTest_FOUND)
        include(FetchContent)
        FetchContent_Declare(
            googletest
            GIT_REPOSITORY https://github.com/google/googletest.git
            GIT_TAG v1.14.0
            GIT_SHALLOW TRUE
        )
        set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
        set(BUILD_GMOCK ON CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(googletest)
    endif()
endif()

# Core and subsystems
add_subdirectory(src/core)
add_subdirectory(src/block)
add_subdirectory(src/sim)
add_subdirectory(src/partition)
add_subdirectory(src/sd)
if(ATLAS_BUILD_MMC)
    add_subdirectory(src/mmc)
endif()
if(ATLAS_BUILD_NVME)
    add_subdirectory(src/nvme)
endif()
add_subdirectory(src/fs/common)
add_subdirectory(src/fs/littlefs)
add_subdirectory(src/fs/fat)
add_subdirectory(src/fs/hfsplus)
if(ATLAS_BUILD_EXFAT)
    add_subdirectory(src/fs/exfat)
endif()
if(ATLAS_BUILD_EXT)
    add_subdirectory(src/fs/ext)
endif()
add_subdirectory(src/observability)
add_subdirectory(src/cache)
add_subdirectory(src/vfs)
add_subdirectory(src/scheduler)
add_subdirectory(src/api)
add_subdirectory(src/adapters)
if(ATLAS_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING)
    add_subdirectory(src/vfs/tests)
    add_subdirectory(tests/acceptance)
endif()
if(ATLAS_BUILD_BENCHMARKS AND NOT CMAKE_CROSSCOMPILING)
    add_subdirectory(benchmarks)
endif()
if(ATLAS_BUILD_EXAMPLES AND NOT CMAKE_CROSSCOMPILING)
    add_subdirectory(examples)
endif()
if(ATLAS_ENABLE_LIBFUZZER AND NOT CMAKE_CROSSCOMPILING)
    add_subdirectory(fuzz)
endif()
if(ATLAS_BUILD_INTEGRATIONS AND NOT CMAKE_CROSSCOMPILING)
    add_subdirectory(integrations)
endif()

# Instantiate all header-only Strict templates into a static archive checked by atlas_verify_no_alloc
add_library(atlas_strict_instantiation_check STATIC tests/strict_no_alloc_instantiation.cpp)
target_link_libraries(atlas_strict_instantiation_check PRIVATE
    atlas::adapters
    atlas::api
    atlas::cache
    atlas::observability
    atlas::scheduler
    atlas::sim
    atlas::vfs
)
target_compile_options(atlas_strict_instantiation_check PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Werror)
set_property(GLOBAL APPEND PROPERTY ATLAS_CORE_LIBRARY_TARGETS atlas_strict_instantiation_check)

# Verification targets for all zero-alloc core static archives
get_property(_atlas_core_libs GLOBAL PROPERTY ATLAS_CORE_LIBRARY_TARGETS)
if(_atlas_core_libs)
    set(_atlas_core_files "")
    foreach(_lib IN LISTS _atlas_core_libs)
        list(APPEND _atlas_core_files "$<TARGET_FILE:${_lib}>")
    endforeach()

    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_FOUND)
        set(_nm_tool "${CMAKE_NM}")
        if(NOT _nm_tool)
            set(_nm_tool "nm")
        endif()

        set(_size_tool "${CMAKE_SIZE}")
        if(NOT _size_tool)
            set(_size_tool "size")
        endif()

        if(CMAKE_CROSSCOMPILING)
            add_custom_target(atlas_verify_no_alloc ALL
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_no_alloc.py"
                        --nm "${_nm_tool}" ${_atlas_core_files}
                DEPENDS ${_atlas_core_libs}
                COMMENT "Verifying zero dynamic allocation / exception / RTTI symbols in Atlas core archives"
            )
        else()
            add_custom_target(atlas_verify_no_alloc
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_no_alloc.py"
                        --nm "${_nm_tool}" ${_atlas_core_files}
                DEPENDS ${_atlas_core_libs}
                COMMENT "Verifying zero dynamic allocation / exception / RTTI symbols in Atlas core archives"
            )
        endif()

        add_custom_target(atlas_report_footprint
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/report_footprint.py"
                    --size "${_size_tool}" --arch "${CMAKE_SYSTEM_PROCESSOR}" ${_atlas_core_files}
            DEPENDS ${_atlas_core_libs}
            COMMENT "Reporting Atlas static Flash and RAM footprint"
        )

        if(ATLAS_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING)
            add_test(
                NAME atlas_no_dynamic_allocation
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_no_alloc.py"
                        --nm "${_nm_tool}" ${_atlas_core_files}
            )
        endif()
    endif()
endif()

# Installable CMake package (find_package(atlas REQUIRED))
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

get_property(_atlas_install_targets GLOBAL PROPERTY ATLAS_INSTALL_TARGETS)
if(_atlas_install_targets)
    install(TARGETS ${_atlas_install_targets}
        EXPORT atlasTargets
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
        INCLUDES DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
    )

    install(EXPORT atlasTargets
        FILE atlasTargets.cmake
        NAMESPACE atlas::
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/atlas"
    )

    configure_package_config_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/atlasConfig.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/atlasConfig.cmake"
        INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/atlas"
    )

    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/atlasConfigVersion.cmake"
        VERSION "${PROJECT_VERSION}"
        COMPATIBILITY SameMajorVersion
    )

    install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/atlasConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/atlasConfigVersion.cmake"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/atlas"
    )
endif()
