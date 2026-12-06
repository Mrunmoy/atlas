# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_sd
    ALIAS atlas::sd
    SOURCES
        csd.cpp
        card_protocol.cpp
        spi_card_protocol.cpp
    PUBLIC_DEPS
        atlas::block
        atlas::core
)

atlas_add_tests(sd)
