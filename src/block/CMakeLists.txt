# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_block
    ALIAS atlas::block
    INTERFACE
    PUBLIC_DEPS atlas::core
)

atlas_add_tests(block)
