# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_scheduler
    ALIAS atlas::scheduler
    INTERFACE
    PUBLIC_DEPS
        atlas::vfs
        atlas::observability
        atlas::core
)
