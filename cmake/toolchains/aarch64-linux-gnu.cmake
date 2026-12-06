# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

# CMake cross-compilation toolchain file for AArch64 (Cortex-A53 / Cortex-A72).
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(CMAKE_C_COMPILER aarch64-unknown-linux-gnu-gcc)
set(CMAKE_CXX_COMPILER aarch64-unknown-linux-gnu-g++)
set(CMAKE_ASM_COMPILER aarch64-unknown-linux-gnu-gcc)
set(CMAKE_AR aarch64-unknown-linux-gnu-ar)
set(CMAKE_NM aarch64-unknown-linux-gnu-nm)
set(CMAKE_OBJCOPY aarch64-unknown-linux-gnu-objcopy)
set(CMAKE_SIZE aarch64-unknown-linux-gnu-size)

set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

set(ATLAS_AARCH64_CPU_FLAGS "-ffunction-sections -fdata-sections")
set(CMAKE_C_FLAGS_INIT "${ATLAS_AARCH64_CPU_FLAGS}")
set(CMAKE_CXX_FLAGS_INIT "${ATLAS_AARCH64_CPU_FLAGS}")
