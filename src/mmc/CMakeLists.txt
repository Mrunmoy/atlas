# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_mmc
    ALIAS atlas::mmc
    SOURCES
        emmc_protocol.cpp
    PUBLIC_DEPS
        atlas::block
        atlas::core
)

atlas_add_tests(mmc)
