# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_acceptance
    SOURCES test_chaos_acceptance.cpp
    DEPS
        atlas::adapters
        atlas::api
        atlas::vfs
        atlas::cache
        atlas::littlefs
        atlas::fat
        atlas::hfsplus
        atlas::partition
        atlas::sim
)
