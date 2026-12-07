# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

function(atlas_add_example name source)
    add_executable(${name} ${source})
    target_compile_features(${name} PRIVATE cxx_std_20)
    atlas_apply_warnings(${name})
    target_link_libraries(${name} PRIVATE ${ARGN})
endfunction()

atlas_add_example(example_strict_bare_metal
    strict_bare_metal/main.cpp
    atlas::api atlas::cache atlas::littlefs atlas::sim
)

atlas_add_example(example_multi_volume_concurrent
    multi_volume_concurrent/main.cpp
    atlas::adapters atlas::api atlas::cache atlas::littlefs atlas::fat atlas::sim
)

atlas_add_example(example_hybrid_posix_and_strict
    hybrid_posix_and_strict/main.cpp
    atlas::api atlas::littlefs atlas::sim
)

atlas_add_example(example_async_scheduler
    async_scheduler/main.cpp
    atlas::adapters atlas::scheduler atlas::littlefs atlas::sim
)

atlas_add_example(example_api_switching
    api_switching/main.cpp
    atlas::api atlas::littlefs atlas::sim
)
