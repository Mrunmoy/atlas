#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${ROOT}/build/qemu-arm-hybrid"
mkdir -p "${OUT}"

# Ensure Cortex-M4F Atlas libraries (including atlas_compat_syscalls) are built
cmake --preset arm-cortex-m4 >/dev/null
cmake --build "${ROOT}/build/arm-cortex-m4" --target atlas_littlefs atlas_compat_syscalls -j"$(nproc)" >/dev/null

FLAGS="-mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard -Os -std=c++20 -ffunction-sections -fdata-sections -DATLAS_PROFILE_HYBRID=1"
INCS="-I${ROOT}/src/api/include -I${ROOT}/src/vfs/include -I${ROOT}/src/fs/common/include -I${ROOT}/src/fs/littlefs/include -I${ROOT}/src/block/include -I${ROOT}/src/core/include -I${ROOT}/src/partition/include -I${ROOT}/src/observability/include -I${ROOT}/src/sim/include -isystem ${ROOT}/vendor/littlefs"

arm-none-eabi-g++ ${FLAGS} ${INCS} \
    -DLFS_NO_MALLOC -DLFS_NO_DEBUG -DLFS_NO_WARN -DLFS_NO_ERROR -DLFS_NO_ASSERT -DLFS_NAME_MAX=63 \
    -T "${ROOT}/examples/qemu_arm_hybrid/mps2_an386.ld" \
    -Wl,--gc-sections -Wl,--no-warn-rwx-segments \
    "${ROOT}/examples/qemu_arm_hybrid/startup.cpp" \
    "${ROOT}/examples/qemu_arm_hybrid/main.cpp" \
    "${ROOT}/build/arm-cortex-m4/src/api/libatlas_compat_syscalls.a" \
    "${ROOT}/build/arm-cortex-m4/src/fs/littlefs/libatlas_littlefs.a" \
    "${ROOT}/build/arm-cortex-m4/src/fs/littlefs/libatlas_vendor_littlefs.a" \
    "${ROOT}/build/arm-cortex-m4/src/partition/libatlas_partition.a" \
    "${ROOT}/build/arm-cortex-m4/src/core/libatlas_core.a" \
    -o "${OUT}/atlas_arm_hybrid.elf"

arm-none-eabi-size "${OUT}/atlas_arm_hybrid.elf"

timeout 15 qemu-system-arm \
    -M mps2-an386 \
    -nographic \
    -monitor none \
    -serial none \
    -semihosting-config enable=on,target=native \
    -kernel "${OUT}/atlas_arm_hybrid.elf"
