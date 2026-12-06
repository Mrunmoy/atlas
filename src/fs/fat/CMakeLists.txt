# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_fat
    ALIAS atlas::fat
    SOURCES
        fat_volume.cpp
    PUBLIC_DEPS
        atlas::fs_common
)

atlas_add_tests(fat)
