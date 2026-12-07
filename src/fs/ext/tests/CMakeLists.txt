# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_ext
    SOURCES test_ext.cpp
    DEPS atlas::ext atlas::sim
)
