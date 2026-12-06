# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_adapters
    SOURCES test_adapters.cpp
    DEPS atlas::adapters atlas::compat_syscalls atlas::littlefs atlas::sim
)
