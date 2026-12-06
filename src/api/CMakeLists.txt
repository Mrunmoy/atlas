# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_api
    ALIAS atlas::api
    INTERFACE
    PUBLIC_DEPS
        atlas::vfs
        atlas::core
)

atlas_add_tests(api)
