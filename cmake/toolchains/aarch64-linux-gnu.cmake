# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

# CMake cross-compilation toolchain file for AArch64 (Cortex-A53 / Cortex-A72).
# Supports both Debian/Ubuntu (aarch64-linux-gnu-) and Nix (aarch64-unknown-linux-gnu-) prefixes.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

find_program(_atlas_a64_gxx NAMES aarch64-linux-gnu-g++ aarch64-unknown-linux-gnu-g++)
if(_atlas_a64_gxx MATCHES "aarch64-unknown-linux-gnu-g\\+\\+$")
    set(_atlas_a64_prefix "aarch64-unknown-linux-gnu-")
else()
    set(_atlas_a64_prefix "aarch64-linux-gnu-")
endif()

set(CMAKE_C_COMPILER "${_atlas_a64_prefix}gcc")
set(CMAKE_CXX_COMPILER "${_atlas_a64_prefix}g++")
set(CMAKE_ASM_COMPILER "${_atlas_a64_prefix}gcc")
set(CMAKE_AR "${_atlas_a64_prefix}ar")
set(CMAKE_NM "${_atlas_a64_prefix}nm")
set(CMAKE_OBJCOPY "${_atlas_a64_prefix}objcopy")
set(CMAKE_SIZE "${_atlas_a64_prefix}size")

set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

set(ATLAS_AARCH64_CPU_FLAGS "-ffunction-sections -fdata-sections")
set(CMAKE_C_FLAGS_INIT "${ATLAS_AARCH64_CPU_FLAGS}")
set(CMAKE_CXX_FLAGS_INIT "${ATLAS_AARCH64_CPU_FLAGS}")
