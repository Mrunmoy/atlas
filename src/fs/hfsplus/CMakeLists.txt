# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

# Vendor LZFSE / LZVN decode-only subset (Apple BSD-3-Clause)
add_library(atlas_vendor_lzfse STATIC
    ${CMAKE_SOURCE_DIR}/vendor/lzfse/lzfse_decode_base.c
    ${CMAKE_SOURCE_DIR}/vendor/lzfse/lzfse_fse.c
    ${CMAKE_SOURCE_DIR}/vendor/lzfse/lzvn_decode_base.c
    ${CMAKE_SOURCE_DIR}/vendor/lzfse/atlas_lzfse_inflate.c
    ${CMAKE_SOURCE_DIR}/vendor/lzfse/atlas_lzvn_inflate.c
)
target_include_directories(atlas_vendor_lzfse SYSTEM PUBLIC
    $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/vendor/lzfse>
    $<INSTALL_INTERFACE:include/atlas_vendor/lzfse>
)
install(DIRECTORY ${CMAKE_SOURCE_DIR}/vendor/lzfse/
    DESTINATION include/atlas_vendor/lzfse
    FILES_MATCHING PATTERN "*.h"
)
set_property(GLOBAL APPEND PROPERTY ATLAS_INSTALL_TARGETS atlas_vendor_lzfse)
target_compile_options(atlas_vendor_lzfse PRIVATE -ffunction-sections -fdata-sections)
if(ATLAS_ENABLE_SANITIZERS AND NOT CMAKE_CROSSCOMPILING)
    target_compile_options(atlas_vendor_lzfse PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
elseif(ATLAS_ENABLE_TSAN AND NOT CMAKE_CROSSCOMPILING)
    target_compile_options(atlas_vendor_lzfse PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
endif()
set_property(GLOBAL APPEND PROPERTY ATLAS_CORE_LIBRARY_TARGETS atlas_vendor_lzfse)

# Vendor miniz inflate-only subset (MIT)
add_library(atlas_vendor_miniz STATIC
    ${CMAKE_SOURCE_DIR}/vendor/miniz/miniz.c
    ${CMAKE_SOURCE_DIR}/vendor/miniz/atlas_zlib_inflate.c
)
target_include_directories(atlas_vendor_miniz SYSTEM PUBLIC
    $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/vendor/miniz>
    $<INSTALL_INTERFACE:include/atlas_vendor/miniz>
)
install(DIRECTORY ${CMAKE_SOURCE_DIR}/vendor/miniz/
    DESTINATION include/atlas_vendor/miniz
    FILES_MATCHING PATTERN "*.h"
)
set_property(GLOBAL APPEND PROPERTY ATLAS_INSTALL_TARGETS atlas_vendor_miniz)
target_compile_definitions(atlas_vendor_miniz PRIVATE
    MINIZ_NO_STDIO
    MINIZ_NO_TIME
    MINIZ_NO_ARCHIVE_APIS
    MINIZ_NO_ARCHIVE_WRITING_APIS
    MINIZ_NO_ZLIB_APIS
    MINIZ_NO_MALLOC
)
target_compile_options(atlas_vendor_miniz PRIVATE -ffunction-sections -fdata-sections)
if(ATLAS_ENABLE_SANITIZERS AND NOT CMAKE_CROSSCOMPILING)
    target_compile_options(atlas_vendor_miniz PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
elseif(ATLAS_ENABLE_TSAN AND NOT CMAKE_CROSSCOMPILING)
    target_compile_options(atlas_vendor_miniz PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
endif()
set_property(GLOBAL APPEND PROPERTY ATLAS_CORE_LIBRARY_TARGETS atlas_vendor_miniz)

# Salvaged HFS+/HFSX TN1150 engine (caller-owned, zero globals, zero alloc)
atlas_add_module(atlas_hfsplus
    ALIAS atlas::hfsplus
    NO_WARNINGS
    SOURCES
        allocation.cpp
        attributes.cpp
        b_tree.cpp
        block_io.cpp
        catalog.cpp
        decmpfs.cpp
        extents.cpp
        fsck.cpp
        hfs_plus_volume.cpp
        hfsplus_backend.cpp
        hot_files.cpp
        journal.cpp
        mac_time.cpp
        unicode.cpp
    PUBLIC_DEPS
        atlas::fs_common
        atlas_vendor_lzfse
        atlas_vendor_miniz
)
target_compile_options(atlas_hfsplus PRIVATE -Wall -Wextra)

atlas_add_tests(hfsplus)
