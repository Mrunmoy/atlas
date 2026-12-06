#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
#
# Reproducible extended / overnight soak runner for Atlas.
# Default: 8 hours (28800 seconds). Override via DURATION_SECONDS=1800 for a 30-minute run.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DURATION_SECONDS="${DURATION_SECONDS:-28800}"
THREADS="${THREADS:-4}"
SEED="${SEED:-0xA71A52026}"
FAULT_EVERY="${FAULT_EVERY:-53}"
REPORT_INTERVAL="${REPORT_INTERVAL:-60}"
LOG_FILE="${LOG_FILE:-${ROOT_DIR}/build/soak_$(date +%Y%m%d_%H%M%S).log}"

echo "[atlas-soak] Building Release atlas_soak..."
cmake --preset host-release -DATLAS_BUILD_EXAMPLES=OFF -DATLAS_BUILD_BENCHMARKS=OFF >/dev/null
cmake --build "${ROOT_DIR}/build/host-release" --target atlas_soak -j >/dev/null

echo "[atlas-soak] Starting soak: duration=${DURATION_SECONDS}s threads=${THREADS} seed=${SEED} fault_every=${FAULT_EVERY}"
echo "[atlas-soak] Logging to ${LOG_FILE}"

"${ROOT_DIR}/build/host-release/tests/acceptance/atlas_soak" \
    --seed "${SEED}" \
    --threads "${THREADS}" \
    --fault-every "${FAULT_EVERY}" \
    --duration-seconds "${DURATION_SECONDS}" \
    --report-interval "${REPORT_INTERVAL}" | tee "${LOG_FILE}"
