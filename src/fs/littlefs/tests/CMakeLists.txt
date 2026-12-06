# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_littlefs
    SOURCES test_littlefs.cpp
    DEPS atlas::littlefs atlas::sim
)
