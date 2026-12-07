# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

cmake_minimum_required(VERSION 3.20)

project(atlas_package_consumer
    VERSION 0.1.0
    DESCRIPTION "Standalone find_package(atlas) consumer validation project"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(atlas REQUIRED)

add_executable(atlas_package_consumer main.cpp)
target_compile_features(atlas_package_consumer PRIVATE cxx_std_20)
target_compile_options(atlas_package_consumer PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wsign-conversion
    -Wshadow
    -Werror
    -fno-exceptions
    -fno-rtti
)

target_link_libraries(atlas_package_consumer PRIVATE
    atlas::vfs
    atlas::littlefs
    atlas::exfat
    atlas::ext
    atlas::mmc
    atlas::nvme
    atlas::sim
)
