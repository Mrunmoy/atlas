# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_mmc
    SOURCES
        test_mmc.cpp
    DEPS atlas::mmc
)
