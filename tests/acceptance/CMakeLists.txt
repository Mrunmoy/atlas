# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_test_executable(test_atlas_acceptance
    SOURCES
        test_chaos_acceptance.cpp
        test_daq_streaming.cpp
        test_stall_isolation.cpp
    DEPS
        atlas::adapters
        atlas::api
        atlas::compat_syscalls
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
    atlas::hfsplus
    atlas::exfat
    atlas::ext
    atlas::sim
)
target_compile_options(atlas_soak PRIVATE -Wall -Wextra -Werror)
if(ATLAS_ENABLE_SANITIZERS AND NOT CMAKE_CROSSCOMPILING)
    target_compile_options(atlas_soak PRIVATE -fsanitize=address,undefined -fno-sanitize=vptr -fno-omit-frame-pointer)
    target_link_options(atlas_soak PRIVATE -fsanitize=address,undefined -fno-sanitize=vptr)
elseif(ATLAS_ENABLE_TSAN AND NOT CMAKE_CROSSCOMPILING)
    target_compile_options(atlas_soak PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(atlas_soak PRIVATE -fsanitize=thread)
else()
    add_executable(test_atlas_std_alloc_profile test_std_alloc_profile.cpp)
    target_link_libraries(test_atlas_std_alloc_profile PRIVATE atlas::api)
    target_compile_options(test_atlas_std_alloc_profile PRIVATE -Wall -Wextra -Werror)
    add_test(NAME StandardProfileAllocProfiler COMMAND test_atlas_std_alloc_profile)
endif()
