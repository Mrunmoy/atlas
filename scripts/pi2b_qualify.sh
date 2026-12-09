#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
# Convenience launcher for Atlas native ARMv7l qualification & 8-hour endurance soak on Raspberry Pi 2B.
# Strictly guards against deploying to Raspberry Pi 3B+ via --expect-model "Raspberry Pi 2 Model B".

set -euo pipefail

HOST="${ATLAS_PI2B_HOST:-pi2b}"
REF="HEAD"
MODE="qualify-and-soak"
DURATION_S="28800"
THREADS="4"
REPORT_S="300"

usage() {
    cat <<'EOF'
Usage: scripts/pi2b_qualify.sh [options]

Options:
  --host <ssh-host>          SSH host alias (default: pi2b)
  --ref <git-ref>            Git commit/ref to deploy (default: HEAD)
  --mode <mode>              qualify | soak | qualify-and-soak (default: qualify-and-soak)
  --duration-seconds <sec>   Soak duration in seconds (default: 28800 = 8h)
  --threads <N>              Worker threads on Pi 2B (default: 4)
  --report-interval <sec>    Soak progress interval (default: 300)
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --host) HOST="$2"; shift 2 ;;
        --ref) REF="$2"; shift 2 ;;
        --mode) MODE="$2"; shift 2 ;;
        --duration-seconds) DURATION_S="$2"; shift 2 ;;
        --threads) THREADS="$2"; shift 2 ;;
        --report-interval) REPORT_S="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage; exit 1 ;;
    esac
done

SHORT_SHA="$(git rev-parse --short "$REF")"
JOB_ID="atlas-${MODE}-${SHORT_SHA}-$(date +%Y%m%d_%H%M%S)"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RV="${SCRIPT_DIR}/remote_validate.sh"

"$RV" deploy "$HOST" \
    --job "$JOB_ID" \
    --ref "$REF" \
    --expect-model "Raspberry Pi 2 Model B"

# Native ARMv7l build + qualification + optional 8-hour 6-FS soak command (runs in tmpfs, zero SD wear)
REMOTE_CMD=$(cat <<EOF
set -euo pipefail
export PATH="\$PATH:/usr/sbin:/sbin"
JOB_DIR="\$(pwd)"
REPO="\$JOB_DIR/src"
SRC="\$REPO/src"
BIN="\$JOB_DIR/bin"
OBJ="\$JOB_DIR/obj"
mkdir -p "\$BIN" "\$OBJ"

echo "=== [1/3] Building Atlas natively on \$(uname -m) (\$(g++ --version | head -n1)) ==="
INC=(
  -I"\$SRC/core/include" -I"\$SRC/block/include" -I"\$SRC/partition/include"
  -I"\$SRC/observability/include" -I"\$SRC/cache/include" -I"\$SRC/vfs/include"
  -I"\$SRC/adapters/include" -I"\$SRC/sim/include" -I"\$SRC/fs/common/include"
  -I"\$SRC/fs/littlefs/include" -I"\$SRC/fs/fat/include" -I"\$SRC/fs/hfsplus/include"
  -I"\$SRC/fs/exfat/include" -I"\$SRC/fs/ext/include" -I"\$REPO/vendor/littlefs"
  -I"\$REPO/vendor/lzfse" -I"\$REPO/vendor/miniz"
)
DEFS=(-DATLAS_PROFILE_STRICT=1 -DATLAS_ALLOW_HEAP=0 -DLFS_NO_MALLOC -DLFS_NO_DEBUG -DLFS_NO_WARN -DLFS_NO_ERROR -DLFS_NO_ASSERT -DLFS_NAME_MAX=63 -DMINIZ_NO_STDIO -DMINIZ_NO_TIME -DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_ARCHIVE_WRITING_APIS)
CXXFLAGS=(-std=c++20 -O2 -mcpu=cortex-a7 -mfpu=neon-vfpv4 -pthread -Wall -Wextra -Wno-unused-parameter)
CFLAGS=(-O2 -mcpu=cortex-a7 -mfpu=neon-vfpv4)

C_SRCS=(
  "\$REPO/vendor/littlefs/lfs.c" "\$REPO/vendor/littlefs/lfs_util.c"
  "\$REPO/vendor/lzfse/lzfse_decode_base.c" "\$REPO/vendor/lzfse/lzfse_fse.c"
  "\$REPO/vendor/lzfse/lzvn_decode_base.c" "\$REPO/vendor/lzfse/atlas_lzfse_inflate.c"
  "\$REPO/vendor/lzfse/atlas_lzvn_inflate.c" "\$REPO/vendor/miniz/miniz.c"
  "\$REPO/vendor/miniz/atlas_zlib_inflate.c"
)
CXX_SRCS=(
  "\$SRC/core/crc.cpp" "\$SRC/partition/mbr.cpp" "\$SRC/partition/gpt.cpp"
  "\$SRC/fs/littlefs/littlefs_volume.cpp" "\$SRC/fs/fat/fat_volume.cpp"
  "\$SRC/fs/hfsplus/allocation.cpp" "\$SRC/fs/hfsplus/attributes.cpp"
  "\$SRC/fs/hfsplus/b_tree.cpp" "\$SRC/fs/hfsplus/block_io.cpp"
  "\$SRC/fs/hfsplus/catalog.cpp" "\$SRC/fs/hfsplus/decmpfs.cpp"
  "\$SRC/fs/hfsplus/extents.cpp" "\$SRC/fs/hfsplus/fsck.cpp"
  "\$SRC/fs/hfsplus/hfs_plus_volume.cpp" "\$SRC/fs/hfsplus/hfsplus_backend.cpp"
  "\$SRC/fs/hfsplus/hot_files.cpp" "\$SRC/fs/hfsplus/journal.cpp"
  "\$SRC/fs/hfsplus/mac_time.cpp" "\$SRC/fs/hfsplus/unicode.cpp"
  "\$SRC/fs/exfat/exfat_volume.cpp" "\$SRC/fs/ext/ext_volume.cpp"
)

# Build in parallel (4 Cortex-A7 cores) with strict error propagation
PIDS=()
for f in "\${C_SRCS[@]}"; do
  b="\$(basename "\$f" .c)"
  gcc "\${CFLAGS[@]}" "\${DEFS[@]}" "\${INC[@]}" -c "\$f" -o "\$OBJ/\${b}.o" &
  PIDS+=(\$!)
  if (( \${#PIDS[@]} >= 4 )); then
    wait "\${PIDS[0]}"
    PIDS=("\${PIDS[@]:1}")
  fi
done
for f in "\${CXX_SRCS[@]}"; do
  b="\$(basename "\$f" .cpp)"
  g++ "\${CXXFLAGS[@]}" "\${DEFS[@]}" "\${INC[@]}" -c "\$f" -o "\$OBJ/\${b}.o" &
  PIDS+=(\$!)
  if (( \${#PIDS[@]} >= 4 )); then
    wait "\${PIDS[0]}"
    PIDS=("\${PIDS[@]:1}")
  fi
done
for pid in "\${PIDS[@]}"; do wait "\$pid"; done
ar rcs "\$OBJ/libatlas_pi2b.a" "\$OBJ"/*.o

g++ "\${CXXFLAGS[@]}" "\${DEFS[@]}" "\${INC[@]}" "\$REPO/tests/acceptance/atlas_arm_qual.cpp" "\$OBJ/libatlas_pi2b.a" -latomic -o "\$BIN/atlas_arm_qual"
g++ "\${CXXFLAGS[@]}" "\${DEFS[@]}" "\${INC[@]}" "\$REPO/tests/soak/atlas_soak.cpp" "\$OBJ/libatlas_pi2b.a" -latomic -o "\$BIN/atlas_soak"
echo "Build complete: \$(ls -lh "\$BIN/atlas_arm_qual" "\$BIN/atlas_soak")"
echo "=== Binary SHA-256 Checksums ==="
sha256sum "\$BIN/atlas_arm_qual" "\$BIN/atlas_soak" | tee "\$JOB_DIR/binaries.sha256"

if [[ "${MODE}" == "qualify" || "${MODE}" == "qualify-and-soak" ]]; then
  echo "=== [2/3] Running Native ARMv7l Qualification Suite ==="
  "\$BIN/atlas_arm_qual" "\$JOB_DIR"
fi

if [[ "${MODE}" == "soak" || "${MODE}" == "qualify-and-soak" ]]; then
  echo "=== [3/3] Running 6-FS + VFS Page-Cache Endurance Soak (${DURATION_S}s, profile=pi2b, threads=${THREADS}) ==="
  "\$BIN/atlas_soak" --profile pi2b --threads ${THREADS} --duration-seconds ${DURATION_S} --report-interval ${REPORT_S} --fault-every 37 --dump-ext4 "\$JOB_DIR/post_ext4.img" --dump-exfat "\$JOB_DIR/post_exfat.img"
  echo "=== Post-Soak External Filesystem Consistency Checks ==="
  e2fsck -f -n "\$JOB_DIR/post_ext4.img"
  fsck.exfat -n "\$JOB_DIR/post_exfat.img"
  rm -f "\$JOB_DIR/post_ext4.img" "\$JOB_DIR/post_exfat.img"
  echo "=== PI 2B ENDURANCE CAMPAIGN PASSED ==="
fi
EOF
)

"$RV" run "$HOST" --job "$JOB_ID" --cmd "$REMOTE_CMD" --telemetry-interval 60
echo ""
echo "[pi2b_qualify] Job ID : ${JOB_ID}"
echo "[pi2b_qualify] Monitor: scripts/remote_validate.sh monitor ${HOST} --job ${JOB_ID}"
echo "[pi2b_qualify] Fetch  : scripts/remote_validate.sh fetch ${HOST} --job ${JOB_ID} --out build/pi2b_${JOB_ID}"
echo "[pi2b_qualify] Cancel : scripts/remote_validate.sh cancel ${HOST} --job ${JOB_ID}"
