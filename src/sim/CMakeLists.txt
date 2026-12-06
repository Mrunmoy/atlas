# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_sim
    ALIAS atlas::sim
    INTERFACE
    PUBLIC_DEPS atlas::block atlas::core
)

atlas_add_tests(sim)
