# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_observability
    ALIAS atlas::observability
    INTERFACE
    PUBLIC_DEPS
        atlas::block
        atlas::core
)
