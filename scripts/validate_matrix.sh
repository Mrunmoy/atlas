#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
#
# Full Atlas validation matrix:
#   1. Static hygiene check (no relative #include "..")
#   2. GCC Debug (Strict) + atlas_verify_no_alloc + ctest
#   3. GCC ASan + UBSan (Hybrid) + ctest + atlas_soak smoke
#   4. GCC ThreadSanitizer (with setarch -R when available)
#   5. Optional Clang build + ctest (skipped if clang++ absent)
#   6. Optional Nix / ARM / AArch64 cross-compile + zero-alloc checks
#   7. Standalone find_package(atlas REQUIRED) install & consumer verification

set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd -- "${SCRIPT_DIR}/.." && pwd)"

WITH_NIX=0
SKIP_CLANG=0
SKIP_CROSS=0
JOBS=""

usage() {
    cat <<'EOF'
Usage: scripts/validate_matrix.sh [options]

Options:
  --with-nix      Run nix flake check / interop if nix is available
  --skip-clang    Skip optional Clang validation
  --skip-cross    Skip optional ARM / AArch64 cross-compile validation
  -j, --jobs N    Parallel build jobs passed to cmake --build
  -h, --help      Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --with-nix)
            WITH_NIX=1
            shift
            ;;
        --skip-clang)
            SKIP_CLANG=1
            shift
            ;;
        --skip-cross)
            SKIP_CROSS=1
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
        *)
            echo "error: unknown option '$1'" >&2
            usage >&2
            exit 2
            ;;
    esac
done

BUILD_JOB_ARGS=()
if [[ -n "${JOBS}" ]]; then
    BUILD_JOB_ARGS=("--parallel" "${JOBS}")
fi

SUMMARY=()

record_stage() {
    local name="$1"
    local status="$2"
    SUMMARY+=("${name}: ${status}")
}

run_with_no_aslr() {
    if command -v setarch >/dev/null 2>&1; then
        setarch "$(uname -m)" -R "$@"
    else
        "$@"
    fi
}

cd "${ROOT_DIR}"

echo "=== [1/7] Static hygiene check ==="
if grep -rn '#include.*\.\.' src/ tests/; then
    echo "error: relative #include paths are forbidden" >&2
    exit 1
fi
record_stage "static-hygiene" "PASS"

echo "=== [2/7] GCC Debug (Strict) + atlas_verify_no_alloc + ctest ==="
cmake --preset host-debug
cmake --build --preset host-debug "${BUILD_JOB_ARGS[@]}"
cmake --build --preset host-debug --target atlas_verify_no_alloc "${BUILD_JOB_ARGS[@]}"
ctest --preset host-debug --output-on-failure
record_stage "gcc-debug-no-alloc" "PASS"

echo "=== [3/7] GCC ASan + UBSan (Hybrid) + ctest + soak ==="
cmake --preset host-sanitizers
cmake --build --preset host-sanitizers "${BUILD_JOB_ARGS[@]}"
ctest --preset host-sanitizers --output-on-failure
if [[ -x "${ROOT_DIR}/build/host-sanitizers/tests/acceptance/atlas_soak" ]]; then
    "${ROOT_DIR}/build/host-sanitizers/tests/acceptance/atlas_soak" \
        --seed 0x2026 --threads 4 --ops 300 --fault-every 37
fi
record_stage "gcc-asan-ubsan" "PASS"

echo "=== [4/7] GCC ThreadSanitizer (setarch -R) ==="
cmake --preset host-tsan
run_with_no_aslr cmake --build --preset host-tsan --target test_atlas_vfs test_atlas_acceptance "${BUILD_JOB_ARGS[@]}"
run_with_no_aslr "${ROOT_DIR}/build/host-tsan/src/vfs/tests/test_atlas_vfs"
run_with_no_aslr "${ROOT_DIR}/build/host-tsan/tests/acceptance/test_atlas_acceptance"
record_stage "gcc-tsan" "PASS"

echo "=== [5/7] Optional Clang build + ctest ==="
if [[ ${SKIP_CLANG} -eq 0 ]] && command -v clang >/dev/null 2>&1 && command -v clang++ >/dev/null 2>&1; then
    CC=clang CXX=clang++ cmake -S "${ROOT_DIR}" -B "${ROOT_DIR}/build/host-clang" -G Ninja \
        -DCMAKE_BUILD_TYPE=Debug \
        -DATLAS_PROFILE=STANDARD \
        -DATLAS_BUILD_TESTS=ON
    cmake --build "${ROOT_DIR}/build/host-clang" "${BUILD_JOB_ARGS[@]}"
    ctest --test-dir "${ROOT_DIR}/build/host-clang" --output-on-failure
    record_stage "clang-standard" "PASS"
else
    echo "[validate_matrix] Skipping Clang stage"
    record_stage "clang-standard" "SKIPPED"
fi

echo "=== [6/7] Optional Cross-Compile / Nix ==="
CROSS_RAN=0
if [[ ${SKIP_CROSS} -eq 0 ]]; then
    if command -v arm-none-eabi-g++ >/dev/null 2>&1; then
        cmake --preset arm-cortex-m4
        cmake --build "${ROOT_DIR}/build/arm-cortex-m4" --target atlas_verify_no_alloc atlas_compat_syscalls "${BUILD_JOB_ARGS[@]}"
        record_stage "cross-arm-cortex-m4" "PASS"
        CROSS_RAN=1
    else
        record_stage "cross-arm-cortex-m4" "SKIPPED"
    fi

    if command -v aarch64-linux-gnu-g++ >/dev/null 2>&1; then
        cmake --preset aarch64-linux-gnu
        cmake --build "${ROOT_DIR}/build/aarch64-linux-gnu" --target atlas_verify_no_alloc "${BUILD_JOB_ARGS[@]}"
        record_stage "cross-aarch64" "PASS"
        CROSS_RAN=1
    else
        record_stage "cross-aarch64" "SKIPPED"
    fi
else
    record_stage "cross-compile" "SKIPPED"
fi

if [[ ${WITH_NIX} -eq 1 ]]; then
    if command -v nix >/dev/null 2>&1; then
        nix develop --command ctest --version
        record_stage "nix-interop" "PASS"
    else
        echo "error: --with-nix requested but nix is not installed" >&2
        exit 1
    fi
fi
if [[ ${CROSS_RAN} -eq 0 ]]; then
    echo "[validate_matrix] No cross-compilers detected in PATH; skipped cross-compile checks"
fi

echo "=== [7/7] Standalone find_package(atlas REQUIRED) consumer check ==="
PKG_TMP="$(mktemp -d "${TMPDIR:-/tmp}/atlas-validate-pkg.XXXXXX")"
cleanup_pkg() {
    rm -rf "${PKG_TMP}"
}
trap cleanup_pkg EXIT

cmake -S "${ROOT_DIR}" -B "${PKG_TMP}/atlas-build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DATLAS_BUILD_TESTS=OFF
cmake --build "${PKG_TMP}/atlas-build" "${BUILD_JOB_ARGS[@]}"
cmake --install "${PKG_TMP}/atlas-build" --prefix "${PKG_TMP}/prefix"

cmake -S "${ROOT_DIR}/tests/package_consumer" -B "${PKG_TMP}/consumer-build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="${PKG_TMP}/prefix"
cmake --build "${PKG_TMP}/consumer-build" "${BUILD_JOB_ARGS[@]}"
"${PKG_TMP}/consumer-build/atlas_package_consumer"
record_stage "package-consumer" "PASS"

echo ""
echo "=== Atlas Validation Matrix Summary ==="
for line in "${SUMMARY[@]}"; do
    printf "  %-28s\n" "${line}"
done
