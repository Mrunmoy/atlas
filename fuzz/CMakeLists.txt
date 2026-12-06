# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

function(atlas_add_fuzz_target name src)
    add_executable(${name} ${src})
    target_link_libraries(${name} PRIVATE ${ARGN})
    target_compile_options(${name} PRIVATE -g -O1 -fsanitize=fuzzer,address,undefined -fno-sanitize=vptr -fno-omit-frame-pointer)
    target_link_options(${name} PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize=vptr)
endfunction()

atlas_add_fuzz_target(fuzz_mbr_gpt fuzz_mbr_gpt.cpp atlas::partition atlas::sim)
atlas_add_fuzz_target(fuzz_fat fuzz_fat.cpp atlas::fat atlas::sim)
atlas_add_fuzz_target(fuzz_littlefs fuzz_littlefs.cpp atlas::littlefs atlas::sim)
atlas_add_fuzz_target(fuzz_hfsplus fuzz_hfsplus.cpp atlas::hfsplus atlas::sim)
