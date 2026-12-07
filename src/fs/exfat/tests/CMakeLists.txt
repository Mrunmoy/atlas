# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_exfat
    SOURCES test_exfat.cpp
    DEPS atlas::exfat atlas::sim
)
