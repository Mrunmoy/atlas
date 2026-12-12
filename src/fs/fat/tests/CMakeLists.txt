# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_fat
    SOURCES
        test_fat.cpp
        test_fat_perf.cpp
        test_fat_regressions.cpp
    DEPS atlas::fat atlas::sim
)
