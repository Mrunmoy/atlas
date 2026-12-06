# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_sd
    SOURCES
        mock_sd_host_controller.cpp
        test_csd.cpp
        test_card_protocol.cpp
    DEPS atlas::sd
)
