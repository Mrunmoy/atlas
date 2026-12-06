# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_hfsplus
    SOURCES
        test_hfsplus.cpp
        test_endian.cpp
        test_unicode.cpp
        test_allocation.cpp
        test_b_tree.cpp
        test_catalog.cpp
        test_extents.cpp
        test_journal.cpp
        test_tn1150_conformance.cpp
    DEPS atlas::hfsplus atlas::sim
)
