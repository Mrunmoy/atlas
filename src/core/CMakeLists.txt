# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_core
    ALIAS atlas::core
    SOURCES
        crc.cpp
)

atlas_add_tests(core)
