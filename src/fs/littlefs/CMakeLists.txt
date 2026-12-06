# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

# Upstream LittleFS v2.11.2 C library (BSD-3-Clause, LFS_NO_MALLOC)
add_library(atlas_vendor_littlefs STATIC
    ${CMAKE_SOURCE_DIR}/vendor/littlefs/lfs.c
    ${CMAKE_SOURCE_DIR}/vendor/littlefs/lfs_util.c
)
target_include_directories(atlas_vendor_littlefs SYSTEM PUBLIC
    $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/vendor/littlefs>
    $<INSTALL_INTERFACE:include/atlas_vendor/littlefs>
)
install(FILES
    ${CMAKE_SOURCE_DIR}/vendor/littlefs/lfs.h
    ${CMAKE_SOURCE_DIR}/vendor/littlefs/lfs_util.h
    DESTINATION include/atlas_vendor/littlefs
)
set_property(GLOBAL APPEND PROPERTY ATLAS_INSTALL_TARGETS atlas_vendor_littlefs)
target_compile_definitions(atlas_vendor_littlefs PUBLIC
    LFS_NO_MALLOC
    LFS_NO_DEBUG
    LFS_NO_WARN
    LFS_NO_ERROR
    LFS_NO_ASSERT
    LFS_NAME_MAX=63
)
target_compile_options(atlas_vendor_littlefs PRIVATE
    -ffunction-sections
    -fdata-sections
)
if(ATLAS_ENABLE_SANITIZERS AND NOT CMAKE_CROSSCOMPILING)
    target_compile_options(atlas_vendor_littlefs PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
elseif(ATLAS_ENABLE_TSAN AND NOT CMAKE_CROSSCOMPILING)
    target_compile_options(atlas_vendor_littlefs PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
endif()
set_property(GLOBAL APPEND PROPERTY ATLAS_CORE_LIBRARY_TARGETS atlas_vendor_littlefs)

atlas_add_module(atlas_littlefs
    ALIAS atlas::littlefs
    SOURCES
        littlefs_volume.cpp
    PUBLIC_DEPS
        atlas::fs_common
        atlas_vendor_littlefs
)

atlas_add_tests(littlefs)
