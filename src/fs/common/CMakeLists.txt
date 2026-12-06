# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_fs_common
    ALIAS atlas::fs_common
    INTERFACE
    PUBLIC_DEPS
        atlas::block
        atlas::partition
        atlas::core
)
