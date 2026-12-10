#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
#
# Convenience build, test, format, cross-compilation, and package-consumer runner for Atlas.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT_DIR}"

usage() {
    cat <<'EOF'
Usage: ./tools/build.sh [command]

Commands:
  all (default)     Run debug, sanitizers, release, examples, package-consumer, and arm
  ci                Alias for all
  debug             Configure, build, verify no-alloc, and test host-debug preset (Strict)
  sanitizers        Configure, build, and test host-sanitizers preset (ASan + UBSan)
  tsan              Configure, build, and test host-tsan preset (ThreadSanitizer, setarch -R)
  clang             Configure, build, and test host-clang preset (Clang, Standard profile)
  release           Build host-release (no tests), verify no-alloc, report footprint
  examples          Build and execute all host-runnable user examples in-tree
  package-consumer  Install Atlas to a staging prefix and build/run standalone consumer + examples
  arm               Cross-compile ARM Cortex-M0+/M4F/M7/A9, verify no-alloc, report footprint
  arm64|aarch64     Cross-compile Linux aarch64 and verify no-alloc
  benchmarks        Build and execute host benchmarks
  format            Verify clang-format, script syntax, and static hygiene (no relative includes)
  format-fix        Format all project C++ sources in place with clang-format
  clean             Remove build/ and dist/ directories
  -h, --help        Show this help message
EOF
}

run_in_nix_if_needed() {
    local tool="$1"
    local flake_attr="${2:-}"
    shift 2
    if command -v "${tool}" >/dev/null 2>&1; then
        "$@"
    elif command -v nix >/dev/null 2>&1; then
        if [[ -n "${flake_attr}" ]]; then
            nix develop ".#${flake_attr}" --command "$@"
        else
            nix develop --command "$@"
        fi
    else
        echo "Error: '${tool}' not found in PATH and nix is unavailable." >&2
        exit 1
    fi
}

collect_cpp_files() {
    local dirs=("src")
    for d in examples fuzz benchmarks tests; do
        [[ -d "$d" ]] && dirs+=("$d")
    done
    find "${dirs[@]}" -type f \( -name "*.hpp" -o -name "*.cpp" \) | sort
}

cmd_format() {
    echo "=== [build] Checking clang-format, script syntax, and static hygiene ==="
    local cf="${CLANG_FORMAT:-clang-format}"
    bash -n tools/build.sh tools/release.sh
    for s in scripts/*.sh; do
        [[ -f "$s" ]] && bash -n "$s"
    done
    if command -v "${cf}" >/dev/null 2>&1; then
        collect_cpp_files | xargs "${cf}" --dry-run --Werror
    elif [[ "${ATLAS_IN_NIX:-0}" != "1" ]] && command -v nix >/dev/null 2>&1; then
        exec env ATLAS_IN_NIX=1 nix develop --command "$0" format
    else
        echo "Error: ${cf} not found and nix is unavailable." >&2
        exit 1
    fi
    local dirs=("src/")
    for d in examples fuzz benchmarks tests; do
        [[ -d "$d" ]] && dirs+=("${d}/")
    done
    if grep -rn '#include.*\.\.' "${dirs[@]}"; then
        echo "Error: relative #include detected." >&2
        exit 1
    fi
    echo "[build] Static hygiene passed."
}

cmd_format_fix() {
    echo "=== [build] Formatting C++ sources in place ==="
    local cf="${CLANG_FORMAT:-clang-format}"
    if command -v "${cf}" >/dev/null 2>&1; then
        collect_cpp_files | xargs "${cf}" -i
    elif [[ "${ATLAS_IN_NIX:-0}" != "1" ]] && command -v nix >/dev/null 2>&1; then
        exec env ATLAS_IN_NIX=1 nix develop --command "$0" format-fix
    else
        echo "Error: ${cf} not found and nix is unavailable." >&2
        exit 1
    fi
    echo "[build] Formatting complete."
}

cmd_debug() {
    echo "=== [build] host-debug (Strict) + no-alloc ==="
    run_in_nix_if_needed cmake "" cmake --preset host-debug
    run_in_nix_if_needed cmake "" cmake --build --preset host-debug -j
    run_in_nix_if_needed cmake "" cmake --build --preset host-debug --target atlas_verify_no_alloc
    run_in_nix_if_needed ctest "" ctest --preset host-debug --output-on-failure
}

cmd_sanitizers() {
    echo "=== [build] host-sanitizers (ASan + UBSan) ==="
    run_in_nix_if_needed cmake "" cmake --preset host-sanitizers
    run_in_nix_if_needed cmake "" cmake --build --preset host-sanitizers -j
    run_in_nix_if_needed ctest "" ctest --preset host-sanitizers --output-on-failure
}

cmd_tsan() {
    echo "=== [build] host-tsan (ThreadSanitizer) ==="
    run_in_nix_if_needed cmake "" cmake --preset host-tsan
    if command -v setarch >/dev/null 2>&1; then
        setarch "$(uname -m)" -R cmake --build build/host-tsan --target test_atlas_vfs test_atlas_acceptance -j
        setarch "$(uname -m)" -R ./build/host-tsan/src/vfs/tests/test_atlas_vfs
        setarch "$(uname -m)" -R ./build/host-tsan/tests/acceptance/test_atlas_acceptance
    else
        cmake --build build/host-tsan --target test_atlas_vfs test_atlas_acceptance -j
        ./build/host-tsan/src/vfs/tests/test_atlas_vfs
        ./build/host-tsan/tests/acceptance/test_atlas_acceptance
    fi
}

cmd_clang() {
    echo "=== [build] host-clang (Standard) ==="
    run_in_nix_if_needed clang++ "" bash -euo pipefail -c '
        CC=clang CXX=clang++ cmake -S . -B build/host-clang -G Ninja \
            -DCMAKE_BUILD_TYPE=Debug -DATLAS_PROFILE=STANDARD -DATLAS_BUILD_TESTS=ON
        cmake --build build/host-clang -j
        ctest --test-dir build/host-clang --output-on-failure
    '
}

cmd_release() {
    echo "=== [build] host-release (no tests) + no-alloc + footprint ==="
    run_in_nix_if_needed cmake "" cmake -S . -B build/no-tests -G Ninja \
        -DCMAKE_BUILD_TYPE=Release -DATLAS_BUILD_TESTS=OFF -DATLAS_BUILD_EXAMPLES=OFF
    run_in_nix_if_needed cmake "" cmake --build build/no-tests -j
    run_in_nix_if_needed cmake "" cmake --build build/no-tests --target atlas_verify_no_alloc atlas_report_footprint
}

cmd_examples() {
    echo "=== [build] Building and running host user examples ==="
    run_in_nix_if_needed cmake "" cmake -S . -B build/host-examples -G Ninja \
        -DCMAKE_BUILD_TYPE=Debug -DATLAS_PROFILE=HYBRID -DATLAS_BUILD_EXAMPLES=ON -DATLAS_BUILD_TESTS=OFF
    run_in_nix_if_needed cmake "" cmake --build build/host-examples -j
    local ran=0
    for bin in build/host-examples/examples/example_*; do
        if [[ -x "${bin}" && ! -d "${bin}" ]]; then
            echo "--- Running $(basename "${bin}") ---"
            "${bin}"
            ran=$((ran + 1))
        fi
    done
    if [[ "${ran}" -eq 0 ]]; then
        echo "Error: no example binaries were produced." >&2
        exit 1
    fi
    echo "[build] All ${ran} host examples passed."
}

cmd_package_consumer() {
    echo "=== [build] Installing Atlas package and testing standalone consumers ==="
    local prefix="${ROOT_DIR}/build/install-prefix"
    rm -rf "${prefix}" build/package-consumer build/examples-installed
    run_in_nix_if_needed cmake "" cmake -S . -B build/install-stage -G Ninja \
        -DCMAKE_BUILD_TYPE=Release -DATLAS_PROFILE=HYBRID -DATLAS_BUILD_TESTS=OFF -DATLAS_BUILD_EXAMPLES=OFF
    run_in_nix_if_needed cmake "" cmake --build build/install-stage -j
    run_in_nix_if_needed cmake "" cmake --install build/install-stage --prefix "${prefix}"

    # 1. Minimal standalone consumer test
    run_in_nix_if_needed cmake "" cmake -S tests/package_consumer -B build/package-consumer -G Ninja \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="${prefix}"
    run_in_nix_if_needed cmake "" cmake --build build/package-consumer -j
    ./build/package-consumer/atlas_package_consumer

    # 2. Standalone user examples against installed package (if supported by examples/CMakeLists.txt)
    if grep -q 'find_package(atlas' examples/CMakeLists.txt 2>/dev/null; then
        run_in_nix_if_needed cmake "" cmake -S examples -B build/examples-installed -G Ninja \
            -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="${prefix}"
        run_in_nix_if_needed cmake "" cmake --build build/examples-installed -j
        for bin in build/examples-installed/example_*; do
            if [[ -x "${bin}" && ! -d "${bin}" ]]; then
                echo "--- Running installed $(basename "${bin}") ---"
                "${bin}"
            fi
        done
    fi
    echo "[build] Standalone installed-package consumption passed."
}

cmd_arm() {
    echo "=== [build] ARM Cortex-M0+/M4F/M7/A9 cross-compile + no-alloc + footprint ==="
    run_in_nix_if_needed arm-none-eabi-g++ arm bash -euo pipefail -c '
        for preset in arm-cortex-m4 arm-cortex-m7 arm-cortex-a9 arm-cortex-m0plus; do
            echo "--- Building ${preset} ---"
            cmake --preset "${preset}"
            cmake --build --preset "${preset}" -j
            cmake --build --preset "${preset}" --target atlas_verify_no_alloc atlas_report_footprint
        done
    '
}

cmd_aarch64() {
    echo "=== [build] Linux aarch64 cross-compile + no-alloc ==="
    run_in_nix_if_needed aarch64-linux-gnu-g++ "" bash -euo pipefail -c '
        cmake --preset aarch64-linux-gnu
        cmake --build --preset aarch64-linux-gnu -j
        cmake --build --preset aarch64-linux-gnu --target atlas_verify_no_alloc
    '
}

cmd_benchmarks() {
    echo "=== [build] Benchmarks ==="
    run_in_nix_if_needed cmake "" cmake -S . -B build/host-bench -G Ninja \
        -DCMAKE_BUILD_TYPE=Release -DATLAS_BUILD_TESTS=OFF -DATLAS_BUILD_BENCHMARKS=ON
    run_in_nix_if_needed cmake "" cmake --build build/host-bench --target bench_atlas -j
    ./build/host-bench/benchmarks/bench_atlas
}

cmd_clean() {
    echo "=== [build] Cleaning build/ and dist/ ==="
    rm -rf build dist
}

CMD="${1:-all}"
case "${CMD}" in
    all|ci)
        cmd_debug
        cmd_sanitizers
        cmd_release
        cmd_examples
        cmd_package_consumer
        cmd_arm
        ;;
    debug)            cmd_debug ;;
    sanitizers)       cmd_sanitizers ;;
    tsan)             cmd_tsan ;;
    clang)            cmd_clang ;;
    release)          cmd_release ;;
    examples)         cmd_examples ;;
    package-consumer) cmd_package_consumer ;;
    arm)              cmd_arm ;;
    arm64|aarch64)    cmd_aarch64 ;;
    benchmarks)       cmd_benchmarks ;;
    format)           cmd_format ;;
    format-fix)       cmd_format_fix ;;
    clean)            cmd_clean ;;
    -h|--help)        usage ;;
    *)
        echo "Unknown command: ${CMD}" >&2
        usage >&2
        exit 1
        ;;
esac
