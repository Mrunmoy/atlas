#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
#
# Convenient preset builder for Atlas host, sanitizer, Clang, and cross-compile targets.

set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd -- "${SCRIPT_DIR}/.." && pwd)"

RUN_TESTS=0
CLEAN_BUILD=0
JOBS=""
TARGETS=()

usage() {
    cat <<'EOF'
Usage: scripts/build.sh [options] [preset...]

Presets:
  debug        Host GCC Debug (Strict) + atlas_verify_no_alloc
  release      Host GCC Release (Strict)
  sanitizers   Host GCC ASan + UBSan (Hybrid)
  tsan         Host GCC ThreadSanitizer (Hybrid, uses setarch -R when available)
  clang        Host Clang Debug (Standard)
  arm          ARM Cortex-M0+/M4F/M7/A9 cross-compile + atlas_verify_no_alloc
  aarch64      AArch64 Linux GNU cross-compile + atlas_verify_no_alloc
  all          Run all host presets and any available Clang/cross-compile presets

Options:
  --test       Run tests after building host presets
  --clean      Remove preset build directory before configuring
  -j, --jobs N Parallel build jobs passed to cmake --build
  -h, --help   Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --test)
            RUN_TESTS=1
            shift
            ;;
        --clean)
            CLEAN_BUILD=1
            shift
            ;;
        -j|--jobs)
            if [[ $# -lt 2 ]]; then
                echo "error: $1 requires an argument" >&2
                exit 2
            fi
            JOBS="$2"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        debug|release|sanitizers|tsan|clang|arm|aarch64|all)
            TARGETS+=("$1")
            shift
            ;;
        *)
            echo "error: unknown argument '$1'" >&2
            usage >&2
            exit 2
            ;;
    esac
done

if [[ ${#TARGETS[@]} -eq 0 ]]; then
    TARGETS=("debug")
fi

BUILD_JOB_ARGS=()
if [[ -n "${JOBS}" ]]; then
    BUILD_JOB_ARGS=("--parallel" "${JOBS}")
fi

run_with_no_aslr() {
    if command -v setarch >/dev/null 2>&1; then
        setarch "$(uname -m)" -R "$@"
    else
        "$@"
    fi
}

maybe_clean() {
    local dir="$1"
    if [[ ${CLEAN_BUILD} -eq 1 && -d "${dir}" ]]; then
        echo "[build.sh] Cleaning ${dir}"
        rm -rf "${dir}"
    fi
}

build_debug() {
    echo "=== [build.sh] Preset: debug (host-debug) ==="
    maybe_clean "${ROOT_DIR}/build/host-debug"
    cmake --preset host-debug -S "${ROOT_DIR}"
    cmake --build --preset host-debug "${BUILD_JOB_ARGS[@]}"
    cmake --build --preset host-debug --target atlas_verify_no_alloc "${BUILD_JOB_ARGS[@]}"
    if [[ ${RUN_TESTS} -eq 1 ]]; then
        ctest --preset host-debug --output-on-failure
    fi
}

build_release() {
    echo "=== [build.sh] Preset: release (host-release) ==="
    maybe_clean "${ROOT_DIR}/build/host-release"
    cmake --preset host-release -S "${ROOT_DIR}"
    cmake --build --preset host-release "${BUILD_JOB_ARGS[@]}"
    if [[ ${RUN_TESTS} -eq 1 ]]; then
        ctest --preset host-release --output-on-failure
    fi
}

build_sanitizers() {
    echo "=== [build.sh] Preset: sanitizers (host-sanitizers) ==="
    maybe_clean "${ROOT_DIR}/build/host-sanitizers"
    cmake --preset host-sanitizers -S "${ROOT_DIR}"
    cmake --build --preset host-sanitizers "${BUILD_JOB_ARGS[@]}"
    if [[ ${RUN_TESTS} -eq 1 ]]; then
        ctest --preset host-sanitizers --output-on-failure
    fi
}

build_tsan() {
    echo "=== [build.sh] Preset: tsan (host-tsan) ==="
    maybe_clean "${ROOT_DIR}/build/host-tsan"
    cmake --preset host-tsan -S "${ROOT_DIR}"
    run_with_no_aslr cmake --build --preset host-tsan --target test_atlas_vfs test_atlas_acceptance "${BUILD_JOB_ARGS[@]}"
    if [[ ${RUN_TESTS} -eq 1 ]]; then
        run_with_no_aslr "${ROOT_DIR}/build/host-tsan/src/vfs/tests/test_atlas_vfs"
        run_with_no_aslr "${ROOT_DIR}/build/host-tsan/tests/acceptance/test_atlas_acceptance"
    fi
}

build_clang() {
    if ! command -v clang >/dev/null 2>&1 || ! command -v clang++ >/dev/null 2>&1; then
        echo "error: clang / clang++ not found in PATH" >&2
        return 1
    fi
    echo "=== [build.sh] Preset: clang (build/host-clang) ==="
    maybe_clean "${ROOT_DIR}/build/host-clang"
    CC=clang CXX=clang++ cmake -S "${ROOT_DIR}" -B "${ROOT_DIR}/build/host-clang" -G Ninja \
        -DCMAKE_BUILD_TYPE=Debug \
        -DATLAS_PROFILE=STANDARD \
        -DATLAS_BUILD_TESTS=ON
    cmake --build "${ROOT_DIR}/build/host-clang" "${BUILD_JOB_ARGS[@]}"
    if [[ ${RUN_TESTS} -eq 1 ]]; then
        ctest --test-dir "${ROOT_DIR}/build/host-clang" --output-on-failure
    fi
}

build_arm() {
    if ! command -v arm-none-eabi-g++ >/dev/null 2>&1; then
        echo "error: arm-none-eabi-g++ not found in PATH" >&2
        return 1
    fi
    local presets=("arm-cortex-m0plus" "arm-cortex-m4" "arm-cortex-m7" "arm-cortex-a9")
    for p in "${presets[@]}"; do
        echo "=== [build.sh] Preset: ${p} ==="
        maybe_clean "${ROOT_DIR}/build/${p}"
        cmake --preset "${p}" -S "${ROOT_DIR}"
        cmake --build "${ROOT_DIR}/build/${p}" --target atlas_verify_no_alloc atlas_compat_syscalls "${BUILD_JOB_ARGS[@]}"
    done
}

build_aarch64() {
    if ! command -v aarch64-linux-gnu-g++ >/dev/null 2>&1; then
        echo "error: aarch64-linux-gnu-g++ not found in PATH" >&2
        return 1
    fi
    echo "=== [build.sh] Preset: aarch64 (aarch64-linux-gnu) ==="
    maybe_clean "${ROOT_DIR}/build/aarch64-linux-gnu"
    cmake --preset aarch64-linux-gnu -S "${ROOT_DIR}"
    cmake --build "${ROOT_DIR}/build/aarch64-linux-gnu" --target atlas_verify_no_alloc "${BUILD_JOB_ARGS[@]}"
}

build_all() {
    build_debug
    build_release
    build_sanitizers
    build_tsan

    if command -v clang >/dev/null 2>&1 && command -v clang++ >/dev/null 2>&1; then
        build_clang
    else
        echo "[build.sh] Skipping clang (clang/clang++ not installed)"
    fi

    if command -v arm-none-eabi-g++ >/dev/null 2>&1; then
        build_arm
    else
        echo "[build.sh] Skipping arm (arm-none-eabi-g++ not installed)"
    fi

    if command -v aarch64-linux-gnu-g++ >/dev/null 2>&1; then
        build_aarch64
    else
        echo "[build.sh] Skipping aarch64 (aarch64-linux-gnu-g++ not installed)"
    fi
}

cd "${ROOT_DIR}"
for target in "${TARGETS[@]}"; do
    case "${target}" in
        debug)      build_debug ;;
        release)    build_release ;;
        sanitizers) build_sanitizers ;;
        tsan)       build_tsan ;;
        clang)      build_clang ;;
        arm)        build_arm ;;
        aarch64)    build_aarch64 ;;
        all)        build_all ;;
    esac
done
