# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_vfs
    SOURCES
        test_vfs.cpp
        test_vfs_concurrency_edge.cpp
        test_vfs_page_cache.cpp
        test_async_vfs.cpp
    DEPS atlas::adapters atlas::vfs atlas::scheduler atlas::littlefs atlas::fat atlas::hfsplus atlas::cache atlas::sim
)
