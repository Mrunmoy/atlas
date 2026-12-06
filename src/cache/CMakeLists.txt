# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_cache
    ALIAS atlas::cache
    INTERFACE
    PUBLIC_DEPS
        atlas::block
        atlas::observability
        atlas::core
)

atlas_add_tests(cache)
