# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

add_executable(bench_atlas bench_atlas.cpp)
target_compile_features(bench_atlas PRIVATE cxx_std_20)
atlas_apply_warnings(bench_atlas)
target_link_libraries(bench_atlas PRIVATE
    atlas::adapters
    atlas::api
    atlas::vfs
    atlas::cache
    atlas::littlefs
    atlas::fat
    atlas::hfsplus
    atlas::sim
)
