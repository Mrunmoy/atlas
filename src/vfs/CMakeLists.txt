# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_vfs
    ALIAS atlas::vfs
    INTERFACE
    PUBLIC_DEPS
        atlas::fs_common
        atlas::observability
        atlas::core
)
