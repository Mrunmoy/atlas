# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_adapters
    ALIAS atlas::adapters
    INTERFACE
    PUBLIC_DEPS
        atlas::api
        atlas::vfs
        atlas::scheduler
        atlas::block
        atlas::core
)

atlas_add_tests(adapters)

if(ATLAS_ENABLE_FUSE AND NOT CMAKE_CROSSCOMPILING)
    add_subdirectory(fuse)
endif()
