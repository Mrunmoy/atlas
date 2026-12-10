#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
# Build helper for Atlas PYNQ-Z2 (Zynq-7000 Cortex-A9) bare-metal qualification firmware.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ATLAS_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-${SCRIPT_DIR}/build}"
SYSROOT_DIR="${BUILD_DIR}/sysroot"
TOOLCHAIN_FILE="${SCRIPT_DIR}/toolchain-zynq7000.cmake"
HEPHAESTUS_DIR="${HEPHAESTUS_DIR:-/home/mrumoy/sandbox/cpp/hephaestus}"
ATLAS_ENDURANCE_SECONDS="${ATLAS_ENDURANCE_SECONDS:-15}"
ATLAS_HW_ALLOW_SD_WRITE="${ATLAS_HW_ALLOW_SD_WRITE:-0}"

echo "=== 1/3 Building & staging Atlas (Strict zero-alloc, Cortex-A9 hard-float) ==="
cmake -S "${ATLAS_ROOT}" -B "${BUILD_DIR}/atlas" \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_FILE}" \
    -DCMAKE_INSTALL_PREFIX="${SYSROOT_DIR}" \
    -DATLAS_PROFILE=STRICT \
    -DATLAS_BUILD_TESTS=OFF \
    -DATLAS_BUILD_EXAMPLES=OFF \
    -DATLAS_BUILD_BENCHMARKS=OFF \
    -DATLAS_BUILD_INTEGRATIONS=OFF \
    -DATLAS_ENABLE_FUSE=OFF \
    -DATLAS_BUILD_MMC=OFF \
    -DATLAS_BUILD_NVME=OFF \
    -DATLAS_BUILD_EXFAT=ON \
    -DATLAS_BUILD_EXT=ON
cmake --build "${BUILD_DIR}/atlas"
cmake --install "${BUILD_DIR}/atlas"

echo "=== 2/3 Building & staging Hephaestus (zynq7000, Cortex-A9 hard-float, read-only source) ==="
cmake -S "${HEPHAESTUS_DIR}" -B "${BUILD_DIR}/hephaestus" \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_FILE}" \
    -DCMAKE_INSTALL_PREFIX="${SYSROOT_DIR}" \
    -DHEPHAESTUS_SOC=zynq7000 \
    -DHEPHAESTUS_BUILD_TESTS=OFF \
    -DHEPHAESTUS_BUILD_HW_TESTS=OFF \
    -DHEPHAESTUS_BUILD_EXAMPLES=OFF
cmake --build "${BUILD_DIR}/hephaestus"
cmake --install "${BUILD_DIR}/hephaestus"

echo "=== 3/3 Building atlas_pynq_qual.elf ==="
cmake -S "${SCRIPT_DIR}" -B "${BUILD_DIR}/app" \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_FILE}" \
    -DCMAKE_FIND_ROOT_PATH="${SYSROOT_DIR}" \
    -DCMAKE_PREFIX_PATH="${SYSROOT_DIR}" \
    -DHEPHAESTUS_DIR="${HEPHAESTUS_DIR}" \
    -DATLAS_ENDURANCE_SECONDS="${ATLAS_ENDURANCE_SECONDS}" \
    -DATLAS_HW_ALLOW_SD_WRITE="${ATLAS_HW_ALLOW_SD_WRITE}"
cmake --build "${BUILD_DIR}/app" --target atlas_pynq_qual

cp -f "${BUILD_DIR}/app/atlas_pynq_qual.elf" "${BUILD_DIR}/atlas_pynq_qual.elf"
cp -f "${BUILD_DIR}/app/atlas_pynq_qual.bin" "${BUILD_DIR}/atlas_pynq_qual.bin"
cp -f "${BUILD_DIR}/app/atlas_pynq_qual.hex" "${BUILD_DIR}/atlas_pynq_qual.hex"

echo "=== ELF Size ==="
arm-none-eabi-size "${BUILD_DIR}/atlas_pynq_qual.elf"

echo "=== Zero-Alloc / No-Exceptions / No-RTTI Check ==="
mapfile -t ATLAS_ARCHIVES < <(find "${SYSROOT_DIR}/lib" -name "libatlas_*.a" ! -name "*vendor*" ! -name "*compat*" | sort)
python3 "${ATLAS_ROOT}/tools/check_no_alloc.py" \
    --nm arm-none-eabi-nm \
    "${ATLAS_ARCHIVES[@]}" \
    "${BUILD_DIR}/app/CMakeFiles/atlas_pynq_qual.dir/main.cpp.obj"

echo "=== Build Complete: ${BUILD_DIR}/atlas_pynq_qual.elf ==="
