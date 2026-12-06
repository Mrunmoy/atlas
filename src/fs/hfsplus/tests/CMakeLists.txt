# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_hfsplus
    SOURCES test_hfsplus.cpp
    DEPS atlas::hfsplus atlas::sim
)
