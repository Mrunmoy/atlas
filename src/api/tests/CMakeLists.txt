# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_api
    SOURCES test_api.cpp
    DEPS atlas::api atlas::littlefs atlas::sim
)
