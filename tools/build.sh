#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
#
# Unified local build, test, format, and ARM cross-compilation script for Atlas.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT_DIR}"

run_cmd() {
    if command -v cmake >/dev/null 2>&1 && command -v ninja >/dev/null 2>&1; then
        "$@"
    elif command -v nix >/dev/null 2>&1; then
        nix develop --command "$@"
    else
        echo "Error: cmake/ninja not found and nix is unavailable." >&2
        exit 1
    fi
}

run_arm_cmd() {
    if command -v arm-none-eabi-g++ >/dev/null 2>&1; then
        "$@"
    elif command -v nix >/dev/null 2>&1; then
        nix develop .#arm --command "$@"
    else
        echo "Error: arm-none-eabi-g++ not found and nix is unavailable." >&2
        exit 1
    fi
}

cmd="${1:-all}"

case "${cmd}" in
    debug)
        run_cmd cmake --preset host-debug
        run_cmd cmake --build --preset host-debug
        run_cmd ctest --preset host-debug --output-on-failure
        ;;
    sanitizers)
        run_cmd cmake --preset host-sanitizers
        run_cmd cmake --build --preset host-sanitizers
        run_cmd ctest --preset host-sanitizers --output-on-failure
        ;;
    tsan)
        run_cmd cmake --preset host-tsan
        run_cmd cmake --build --preset host-tsan
        run_cmd ctest --preset host-tsan --output-on-failure
        ;;
    release)
        run_cmd cmake --preset host-release
        run_cmd cmake --build --preset host-release
        run_cmd ctest --preset host-release --output-on-failure
        ;;
    arm)
        for preset in arm-cortex-m4 arm-cortex-m7 arm-cortex-a9 arm-cortex-m0plus; do
            echo "=== Building ${preset} ==="
            run_arm_cmd cmake --preset "${preset}"
            run_arm_cmd cmake --build --preset "${preset}"
            run_arm_cmd cmake --build --preset "${preset}" --target atlas_report_footprint
        done
        ;;
    format)
        files=$(find src tests -type f \( -name '*.hpp' -o -name '*.cpp' \) 2>/dev/null || true)
        if [[ -n "${files}" ]]; then
            run_cmd clang-format --dry-run --Werror ${files}
        fi
        if grep -rn '#include.*\.\.' src/ tests/ 2>/dev/null; then
            echo "Error: relative #include paths are forbidden." >&2
            exit 1
        fi
        ;;
    format-fix)
        files=$(find src tests -type f \( -name '*.hpp' -o -name '*.cpp' \) 2>/dev/null || true)
        if [[ -n "${files}" ]]; then
            run_cmd clang-format -i ${files}
        fi
        ;;
    examples)
        run_cmd cmake -S . -B build/host-examples -G Ninja -DCMAKE_BUILD_TYPE=Debug -DATLAS_BUILD_EXAMPLES=ON -DATLAS_BUILD_TESTS=OFF
        run_cmd cmake --build build/host-examples
        ./build/host-examples/examples/example_strict_bare_metal
        ./build/host-examples/examples/example_multi_volume_concurrent
        ./build/host-examples/examples/example_hybrid_posix_and_strict
        ./build/host-examples/examples/example_async_scheduler
        ;;
    benchmarks)
        run_cmd cmake -S . -B build/host-bench -G Ninja -DCMAKE_BUILD_TYPE=Release -DATLAS_BUILD_TESTS=OFF -DATLAS_BUILD_BENCHMARKS=ON
        run_cmd cmake --build build/host-bench --target bench_atlas
        ./build/host-bench/benchmarks/bench_atlas
        ;;
    clean)
        rm -rf build dist
        ;;
    all|ci)
        "$0" debug
        "$0" sanitizers
        "$0" arm
        ;;
    *)
        echo "Usage: $0 {all|ci|debug|sanitizers|tsan|release|arm|examples|benchmarks|format|format-fix|clean}" >&2
        exit 2
        ;;
esac
