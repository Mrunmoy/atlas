# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_ext
    ALIAS atlas::ext
    SOURCES
        ext_volume.cpp
    PUBLIC_DEPS
        atlas::fs_common
        atlas::block
        atlas::core
        atlas::partition
)

atlas_add_tests(ext)
