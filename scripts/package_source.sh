#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
#
# Creates deterministic, clean, commit-pinned source archives (.tar.gz and .zip)
# via `git archive`, along with verified SHA-256 checksums.

set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd -- "${SCRIPT_DIR}/.." && pwd)"

GIT_REF="HEAD"
OUTPUT_DIR="${ROOT_DIR}/dist"
ARCHIVE_NAME=""

usage() {
    cat <<'EOF'
Usage: scripts/package_source.sh [options]

Options:
  --ref <git-ref>       Git ref/commit/tag to archive (default: HEAD)
  --output-dir <dir>    Output directory for archives and SHA256SUMS (default: dist)
  --name <base-name>    Override archive base name (default: atlas-<short-sha>)
  -h, --help            Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --ref)
            if [[ $# -lt 2 ]]; then
                echo "error: --ref requires an argument" >&2
                exit 2
            fi
            GIT_REF="$2"
            shift 2
            ;;
        --output-dir)
            if [[ $# -lt 2 ]]; then
                echo "error: --output-dir requires an argument" >&2
                exit 2
            fi
            OUTPUT_DIR="$2"
            shift 2
            ;;
        --name)
            if [[ $# -lt 2 ]]; then
                echo "error: --name requires an argument" >&2
                exit 2
            fi
            ARCHIVE_NAME="$2"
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

cd "${ROOT_DIR}"

COMMIT_SHA="$(git rev-parse --verify "${GIT_REF}^{commit}")"
SHORT_SHA="$(git rev-parse --short=12 "${COMMIT_SHA}")"

if [[ -z "${ARCHIVE_NAME}" ]]; then
    ARCHIVE_NAME="atlas-${SHORT_SHA}"
fi

mkdir -p "${OUTPUT_DIR}"
ABS_OUTPUT_DIR="$(cd -- "${OUTPUT_DIR}" && pwd)"

TAR_GZ_PATH="${ABS_OUTPUT_DIR}/${ARCHIVE_NAME}.tar.gz"
ZIP_PATH="${ABS_OUTPUT_DIR}/${ARCHIVE_NAME}.zip"
SUMS_PATH="${ABS_OUTPUT_DIR}/SHA256SUMS"

echo "[package_source] Archiving ref=${GIT_REF} (${COMMIT_SHA}) -> ${ARCHIVE_NAME}"

# Pipe git archive tar through `gzip -n` so the gzip header contains no timestamp or filename,
# making the resulting .tar.gz bit-for-bit deterministic for a given commit.
git archive --format=tar --prefix="${ARCHIVE_NAME}/" "${COMMIT_SHA}" | gzip -9 -n > "${TAR_GZ_PATH}"

# git archive --format=zip uses the commit timestamp for all entries, producing a clean,
# reproducible archive containing only tracked repository files (no build/ or untracked files).
git archive --format=zip --prefix="${ARCHIVE_NAME}/" --output="${ZIP_PATH}" "${COMMIT_SHA}"

(
    cd "${ABS_OUTPUT_DIR}"
    sha256sum "${ARCHIVE_NAME}.tar.gz" "${ARCHIVE_NAME}.zip" > "${SUMS_PATH}"
    sha256sum -c "${SUMS_PATH}"
)

echo "[package_source] Created:"
echo "  ${TAR_GZ_PATH}"
echo "  ${ZIP_PATH}"
echo "  ${SUMS_PATH}"
