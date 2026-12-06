# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

find_package(PkgConfig REQUIRED)
pkg_check_modules(FUSE3 REQUIRED IMPORTED_TARGET fuse3)

add_library(atlas_fuse STATIC fuse_mount.cpp)
add_library(atlas::fuse ALIAS atlas_fuse)
target_include_directories(atlas_fuse PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(atlas_fuse PUBLIC atlas::api atlas::compat_syscalls PkgConfig::FUSE3)
target_compile_options(atlas_fuse PRIVATE -Wall -Wextra -Werror)

if(ATLAS_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING)
    atlas_add_test_executable(test_atlas_fuse
        SOURCES tests/test_fuse.cpp
        DEPS atlas::fuse atlas::adapters atlas::littlefs atlas::fat atlas::sim
    )
endif()
