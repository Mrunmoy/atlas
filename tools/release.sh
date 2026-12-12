#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
#
# Convenience release script for Atlas:
#   - Trigger a GitHub Release via GitHub Actions (workflow_dispatch)
#   - Build & package all release archives + examples + SHA256SUMS.txt into dist/
#   - Generate clean commit-pinned source archives
#   - Inspect releases and preview the next auto-incremented SemVer tag

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT_DIR}"

usage() {
    cat <<'EOF'
Usage: ./tools/release.sh <command> [options]

Commands:
  trigger [VERSION] [--prerelease] [--no-watch]
      Trigger the GitHub Actions Release workflow on main (auto-bumps patch if VERSION omitted).

  package [VERSION] [--require-aarch64]
      Build and package all release archives + examples + SHA256SUMS.txt into dist/
      (clean source .tar.gz/.zip, Linux x86_64 CMake package, ARM Cortex-M4F, and Linux aarch64).
      Also validates standalone find_package(atlas REQUIRED) consumption against the staged x86_64 package.

  source [REF] [--output-dir DIR] [--name PREFIX]
      Create deterministic commit-pinned source archives (.tar.gz, .zip) and SHA256SUMS.txt.

  next-version
      Print the next auto-bumped stable SemVer tag based on existing git tags (v0.1.0 if none).

  list
      List published GitHub Releases.

  -h, --help
      Show this help message.

Examples:
  ./tools/release.sh trigger                  # Auto-bump patch version on GitHub Actions
  ./tools/release.sh trigger v0.1.0           # Publish explicit version v0.1.0
  ./tools/release.sh package v0.1.0           # Build and verify release archives locally in dist/
  ./tools/release.sh source HEAD --output-dir dist
EOF
}

project_version() {
    sed -n 's/^[[:space:]]*VERSION[[:space:]]\{1,\}\([0-9][0-9]*\.[0-9][0-9]*\.[0-9][0-9]*\).*/\1/p' \
        CMakeLists.txt | head -n 1
}

semver_greater() {
    local a1 a2 a3 b1 b2 b3
    IFS='.' read -r a1 a2 a3 <<< "$1"
    IFS='.' read -r b1 b2 b3 <<< "$2"
    if ((10#${a1} > 10#${b1})); then return 0; fi
    if ((10#${a1} < 10#${b1})); then return 1; fi
    if ((10#${a2} > 10#${b2})); then return 0; fi
    if ((10#${a2} < 10#${b2})); then return 1; fi
    ((10#${a3} > 10#${b3}))
}

resolve_next_version() {
    local latest declared
    latest="$(git tag --list 'v*' | grep -E '^v[0-9]+\.[0-9]+\.[0-9]+$' | sort -V | tail -n 1 || true)"
    declared="$(project_version || true)"
    if [[ -z "${latest}" ]]; then
        if [[ "${declared}" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
            echo "v${declared}"
        else
            echo "v0.1.0"
        fi
        return
    fi
    if [[ "${declared}" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] && semver_greater "${declared}" "${latest#v}"; then
        echo "v${declared}"
        return
    fi
    local base="${latest#v}"
    local major minor patch
    IFS='.' read -r major minor patch <<< "${base}"
    echo "v${major}.${minor}.$((patch + 1))"
}

normalize_tag() {
    local raw="$1"
    [[ "${raw}" == v* ]] || raw="v${raw}"
    if ! [[ "${raw}" =~ ^v[0-9]+\.[0-9]+\.[0-9]+([-.][0-9A-Za-z.]+)?$ ]]; then
        echo "Error: invalid SemVer tag '${raw}' (expected e.g. v0.1.0 or v0.1.0-rc.1)" >&2
        exit 1
    fi
    echo "${raw}"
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

cmd_source() {
    local ref="HEAD"
    local out_dir="dist"
    local prefix=""

    while [[ $# -gt 0 ]]; do
        case "$1" in
            --output-dir) out_dir="$2"; shift 2 ;;
            --name)       prefix="$2"; shift 2 ;;
            -h|--help)    usage; exit 0 ;;
            -*)
                echo "Unknown option: $1" >&2
                exit 1
                ;;
            *)
                ref="$1"; shift
                ;;
        esac
    done

    local full_sha short_sha
    full_sha="$(git rev-parse --verify "${ref}^{commit}")"
    short_sha="$(git rev-parse --short=12 "${full_sha}")"
    [[ -n "${prefix}" ]] || prefix="atlas-${short_sha}"

    mkdir -p "${out_dir}"
    echo "[release] Archiving source ref=${ref} (${full_sha}) -> ${out_dir}/${prefix}.{tar.gz,zip}"
    git archive --format=tar.gz --prefix="${prefix}/" -o "${out_dir}/${prefix}.tar.gz" "${full_sha}"
    git archive --format=zip    --prefix="${prefix}/" -o "${out_dir}/${prefix}.zip"    "${full_sha}"
    (cd "${out_dir}" && sha256sum "${prefix}.tar.gz" "${prefix}.zip" > "${prefix}.SHA256SUMS.txt" && sha256sum -c "${prefix}.SHA256SUMS.txt")
}

cmd_trigger() {
    if ! command -v gh >/dev/null 2>&1; then
        echo "Error: GitHub CLI (gh) is required to trigger releases." >&2
        exit 1
    fi

    local version=""
    local prerelease="false"
    local watch="true"

    while [[ $# -gt 0 ]]; do
        case "$1" in
            --prerelease) prerelease="true" ;;
            --no-watch)   watch="false" ;;
            -h|--help)    usage; exit 0 ;;
            -*)
                echo "Unknown option: $1" >&2
                exit 1
                ;;
            *)
                if [[ -n "${version}" ]]; then
                    echo "Unexpected extra argument: $1" >&2
                    exit 1
                fi
                version="$(normalize_tag "$1")"
                ;;
        esac
        shift
    done

    local dispatch_ts
    dispatch_ts="$(date -u +%Y-%m-%dT%H:%M:%SZ)"

    local gh_args=(workflow run release.yml --ref main -f "prerelease=${prerelease}")
    if [[ -n "${version}" ]]; then
        gh_args+=(-f "version=${version}")
        echo "[release] Triggering GitHub Release workflow for ${version} (prerelease=${prerelease})..."
    else
        echo "[release] Triggering GitHub Release workflow with auto-bumped version (prerelease=${prerelease})..."
    fi

    gh "${gh_args[@]}"

    if [[ "${watch}" == "true" ]]; then
        local run_id=""
        for _ in $(seq 1 15); do
            sleep 2
            run_id="$(gh run list --workflow release.yml --event workflow_dispatch --limit 5 \
                --json databaseId,createdAt \
                -q "[.[] | select(.createdAt >= \"${dispatch_ts}\")][0].databaseId // empty")"
            [[ -n "${run_id}" ]] && break
        done
        if [[ -z "${run_id}" ]]; then
            echo "Error: timed out waiting for dispatched release.yml workflow run to appear." >&2
            exit 1
        fi
        echo "[release] Watching workflow run ${run_id}..."
        gh run watch "${run_id}" --exit-status
        echo "[release] Latest releases:"
        gh release list --limit 3
    fi
}

cmd_package() {
    local tag=""
    local require_aarch64="false"

    while [[ $# -gt 0 ]]; do
        case "$1" in
            --require-aarch64) require_aarch64="true" ;;
            -h|--help)         usage; exit 0 ;;
            -*)
                echo "Unknown option: $1" >&2
                exit 1
                ;;
            *)
                if [[ -n "${tag}" ]]; then
                    echo "Unexpected extra argument: $1" >&2
                    exit 1
                fi
                tag="$(normalize_tag "$1")"
                ;;
        esac
        shift
    done

    if [[ -z "${tag}" ]]; then
        tag="$(resolve_next_version)"
    fi

    echo "=== [release] Packaging Atlas ${tag} artifacts into dist/ ==="
    rm -rf dist build/release-pkg
    mkdir -p dist build/release-pkg

    # 0. Clean commit-pinned source archives
    git archive --format=tar.gz --prefix="atlas-${tag}/" -o "dist/atlas-${tag}-src.tar.gz" HEAD
    git archive --format=zip    --prefix="atlas-${tag}/" -o "dist/atlas-${tag}-src.zip"    HEAD

    # 1. Host Linux x86_64 (Release, Hybrid installable CMake package + examples + no-alloc check)
    local pkg_x86="atlas-${tag}-linux-x86_64"
    local stage_x86="${ROOT_DIR}/dist/${pkg_x86}"
    cmake -S . -B build/release-pkg/x86_64 -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DATLAS_PROFILE=HYBRID \
        -DATLAS_BUILD_TESTS=OFF \
        -DATLAS_BUILD_EXAMPLES=OFF
    cmake --build build/release-pkg/x86_64 -j
    cmake --build build/release-pkg/x86_64 --target atlas_verify_no_alloc
    mapfile -t x86_archives < <(find build/release-pkg/x86_64/src -name 'libatlas_*.a' | sort)
    python3 tools/report_footprint.py --arch x86_64 "${x86_archives[@]}" \
        > build/release-pkg/footprint-x86_64.md

    cmake --install build/release-pkg/x86_64 --prefix "${stage_x86}"
    cp -a examples "${stage_x86}/examples"
    cp LICENSE README.md build/release-pkg/footprint-x86_64.md "${stage_x86}/"

    # Validate independent find_package(atlas REQUIRED) consumption against the staged release package
    cmake -S tests/package_consumer -B build/release-pkg/consumer -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_PREFIX_PATH="${stage_x86}"
    cmake --build build/release-pkg/consumer -j
    ./build/release-pkg/consumer/atlas_package_consumer

    tar -C dist -czf "dist/${pkg_x86}.tar.gz" "${pkg_x86}"
    rm -rf "${stage_x86}"

    # 2. ARM Cortex-M4F (-Os, no-alloc verified + headers + examples)
    local pkg_m4="atlas-${tag}-arm-cortex-m4"
    local stage_m4="${ROOT_DIR}/dist/${pkg_m4}"
    run_in_nix_if_needed arm-none-eabi-g++ arm bash -euo pipefail -c '
        cmake --preset arm-cortex-m4 -B build/release-pkg/arm-m4
        cmake --build build/release-pkg/arm-m4 -j
        cmake --build build/release-pkg/arm-m4 --target atlas_verify_no_alloc
        mapfile -t arm_archives < <(find build/release-pkg/arm-m4/src -name "libatlas_*.a" | sort)
        python3 tools/report_footprint.py --size arm-none-eabi-size --arch arm "${arm_archives[@]}" \
            > build/release-pkg/footprint-arm-cortex-m4.md
    '
    cmake --install build/release-pkg/arm-m4 --prefix "${stage_m4}"
    cp -a examples "${stage_m4}/examples"
    cp LICENSE README.md build/release-pkg/footprint-arm-cortex-m4.md "${stage_m4}/"
    tar -C dist -czf "dist/${pkg_m4}.tar.gz" "${pkg_m4}"
    rm -rf "${stage_m4}"

    # 3. Linux aarch64 bundle (mandatory in CI when --require-aarch64 is set)
    if command -v aarch64-linux-gnu-g++ >/dev/null 2>&1 || command -v nix >/dev/null 2>&1; then
        if run_in_nix_if_needed aarch64-linux-gnu-g++ "" bash -euo pipefail -c '
            cmake --preset aarch64-linux-gnu -B build/release-pkg/aarch64
            cmake --build build/release-pkg/aarch64 -j
            cmake --build build/release-pkg/aarch64 --target atlas_verify_no_alloc
        '; then
            local pkg_a64="atlas-${tag}-linux-aarch64"
            local stage_a64="${ROOT_DIR}/dist/${pkg_a64}"
            cmake --install build/release-pkg/aarch64 --prefix "${stage_a64}"
            cp -a examples "${stage_a64}/examples"
            cp LICENSE README.md "${stage_a64}/"
            tar -C dist -czf "dist/${pkg_a64}.tar.gz" "${pkg_a64}"
            rm -rf "${stage_a64}"
        elif [[ "${require_aarch64}" == "true" ]]; then
            echo "Error: aarch64-linux-gnu build failed with --require-aarch64." >&2
            exit 1
        fi
    elif [[ "${require_aarch64}" == "true" ]]; then
        echo "Error: aarch64-linux-gnu-g++ is required when --require-aarch64 is set." >&2
        exit 1
    else
        echo "[release] Note: aarch64-linux-gnu-g++ not found locally; skipping linux-aarch64 tarball."
    fi

    (cd dist && sha256sum *.tar.gz *.zip > SHA256SUMS.txt && sha256sum -c SHA256SUMS.txt)
    echo ""
    echo "=== [release] Packaged artifacts in dist/ ==="
    ls -lh dist/
    cat dist/SHA256SUMS.txt
}

CMD="${1:-}"
if [[ -z "${CMD}" ]]; then
    usage
    exit 0
fi
shift

case "${CMD}" in
    trigger)      cmd_trigger "$@" ;;
    package)      cmd_package "$@" ;;
    source)       cmd_source "$@" ;;
    next-version) resolve_next_version ;;
    list)         gh release list ;;
    -h|--help)    usage ;;
    *)
        echo "Unknown command: ${CMD}" >&2
        usage >&2
        exit 1
        ;;
esac
