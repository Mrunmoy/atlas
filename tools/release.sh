#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
#
# Release packaging and GitHub release helper for Atlas.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT_DIR}"

next_version() {
    local latest
    latest="$(git tag --list 'v[0-9]*.[0-9]*.[0-9]*' --sort=-v:refname | head -n 1 || true)"
    if [[ -z "${latest}" ]]; then
        echo "v0.1.0"
        return
    fi
    local ver="${latest#v}"
    IFS='.' read -r major minor patch <<< "${ver}"
    echo "v${major}.${minor}.$((patch + 1))"
}

package_target() {
    local ver="$1"
    local preset="$2"
    local label="$3"
    local stage="dist/atlas-${ver}-${label}"

    rm -rf "${stage}"
    mkdir -p "${stage}/include" "${stage}/lib"

    if [[ "${preset}" == arm-* ]]; then
        nix develop .#arm --command cmake --preset "${preset}"
        nix develop .#arm --command cmake --build --preset "${preset}"
    else
        cmake --preset "${preset}"
        cmake --build --preset "${preset}"
    fi

    # Copy all public headers
    for inc in src/*/include src/fs/*/include; do
        if [[ -d "${inc}" ]]; then
            cp -r "${inc}/." "${stage}/include/"
        fi
    done

    # Copy compiled static archives
    find "build/${preset}/src" -name 'libatlas_*.a' -exec cp {} "${stage}/lib/" \;
    cp LICENSE README.md "${stage}/"

    tar -czf "dist/atlas-${ver}-${label}.tar.gz" -C dist "atlas-${ver}-${label}"
    rm -rf "${stage}"
}

cmd="${1:-}"

case "${cmd}" in
    next-version)
        next_version
        ;;
    package)
        ver="${2:-$(next_version)}"
        mkdir -p dist
        package_target "${ver}" "host-release" "linux-x86_64"
        package_target "${ver}" "arm-cortex-m4" "arm-cortex-m4"
        package_target "${ver}" "arm-cortex-m7" "arm-cortex-m7"
        package_target "${ver}" "arm-cortex-a9" "arm-cortex-a9"
        package_target "${ver}" "arm-cortex-m0plus" "arm-cortex-m0plus"
        (cd dist && sha256sum atlas-"${ver}"-*.tar.gz > SHA256SUMS.txt)
        echo "Packaged release ${ver} into dist/:"
        ls -lh dist/
        ;;
    trigger)
        if ! command -v gh >/dev/null 2>&1; then
            echo "Error: GitHub CLI (gh) is required for 'trigger'." >&2
            exit 1
        fi
        ver="${2:-$(next_version)}"
        gh workflow run release.yml -f tag="${ver}"
        echo "Dispatched release workflow for ${ver}."
        ;;
    *)
        echo "Usage: $0 {next-version|package [vX.Y.Z]|trigger [vX.Y.Z]}" >&2
        exit 2
        ;;
esac
