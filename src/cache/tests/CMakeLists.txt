# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_cache
    SOURCES test_cache.cpp
    DEPS atlas::cache atlas::sim
)
