# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_acceptance
    SOURCES test_chaos_acceptance.cpp
    DEPS
        atlas::adapters
        atlas::api
        atlas::vfs
        atlas::cache
        atlas::littlefs
        atlas::fat
        atlas::hfsplus
        atlas::partition
        atlas::sim
)

add_executable(atlas_soak ../soak/atlas_soak.cpp)
target_link_libraries(atlas_soak PRIVATE
    atlas::adapters
    atlas::vfs
    atlas::cache
    atlas::littlefs
    atlas::fat
    atlas::sim
)
target_compile_options(atlas_soak PRIVATE -Wall -Wextra -Werror)
