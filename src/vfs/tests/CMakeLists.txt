# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_vfs
    SOURCES test_vfs.cpp
    DEPS atlas::vfs atlas::scheduler atlas::littlefs atlas::fat atlas::cache atlas::sim
)
