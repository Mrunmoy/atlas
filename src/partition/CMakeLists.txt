# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_partition
    ALIAS atlas::partition
    SOURCES
        mbr.cpp
        gpt.cpp
    PUBLIC_DEPS
        atlas::block
        atlas::core
)

atlas_add_tests(partition)
