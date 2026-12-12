#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
# Launcher for Atlas Raspberry Pi 2B physical SD-backed qualification & 8-hour endurance campaign.
# Exercises all 7 native Atlas filesystems against bounded, disposable image files under
# /home/mrumoy/atlas_sd_qual/<job_id>/ on /dev/mmcblk0p2 (Linux-mediated POSIX pread/pwrite/fdatasync).
# Strictly guards against deploying to non-Pi-2B hardware and refuses to touch /boot/firmware.

set -euo pipefail

HOST="${ATLAS_PI2B_HOST:-pi2b}"
REF="HEAD"
MODE="qualify-and-soak"
DURATION_S="28800"
THREADS="4"
REPORT_S="300"
SYNC_INTERVAL_MS="500"
MAX_WRITE_MB="2048"
TARGET_WRITE_KIB_S="-1"
KEEP_IMAGES="0"

usage() {
    cat <<'EOF'
Usage: scripts/pi2b_sd_qualify.sh [options]

Options:
  --host <ssh-host>            SSH host alias (default: pi2b)
  --ref <git-ref>              Git commit/ref to deploy (default: HEAD)
  --mode <mode>                qualify | soak | qualify-and-soak (default: qualify-and-soak)
  --duration-seconds <sec>     Soak duration in seconds (default: 28800 = 8h)
  --threads <N>                Worker threads on Pi 2B (default: 4)
  --report-interval <sec>      Soak checkpoint interval (default: 300)
  --sync-interval-ms <ms>      Physical fdatasync() throttle cadence during soak (default: 500)
  --max-write-mb <MiB>         Hard SD write budget ceiling in MiB (default: 2048)
  --target-write-kib-s <KiB>   Target physical write rate KiB/s (-1 = auto 16 KiB/s for >=60s)
  --keep-images                Preserve disposable SD images on exit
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
        --sync-interval-ms) SYNC_INTERVAL_MS="$2"; shift 2 ;;
        --max-write-mb) MAX_WRITE_MB="$2"; shift 2 ;;
        --target-write-kib-s) TARGET_WRITE_KIB_S="$2"; shift 2 ;;
        --keep-images) KEEP_IMAGES="1"; shift 1 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage; exit 1 ;;
    esac
done

case "${MODE}" in
    qualify|soak|qualify-and-soak) ;;
    *) echo "Invalid --mode: ${MODE} (expected qualify | soak | qualify-and-soak)" >&2; exit 1 ;;
esac

SHORT_SHA="$(git rev-parse --short "$REF")"
JOB_ID="atlas-sd-${MODE}-${SHORT_SHA}-$(date +%Y%m%d_%H%M%S)"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RV="${SCRIPT_DIR}/remote_validate.sh"

"$RV" deploy "$HOST" \
    --job "$JOB_ID" \
    --ref "$REF" \
    --expect-model "Raspberry Pi 2 Model B"

KEEP_FLAG=""
if [[ "${KEEP_IMAGES}" == "1" ]]; then
    KEEP_FLAG="--keep-images"
fi

REMOTE_CMD=$(cat <<EOF
set -euo pipefail
export PATH="\$PATH:/usr/sbin:/sbin"
JOB_DIR="\$(pwd)"
REPO="\$JOB_DIR/src"
SRC="\$REPO/src"
BIN="\$JOB_DIR/bin"
OBJ="\$JOB_DIR/obj"
SD_ROOT="/home/mrumoy/atlas_sd_qual"
SD_WORK_DIR="\${SD_ROOT}/${JOB_ID}"
mkdir -p "\$BIN" "\$OBJ" "\$SD_WORK_DIR"

cleanup_sd_dir() {
  if [[ "${KEEP_IMAGES}" != "1" && -d "\$SD_WORK_DIR" ]]; then
    rm -rf "\$SD_WORK_DIR"
  fi
}
trap cleanup_sd_dir EXIT

echo "=== [0/2] Verifying Physical SD Storage Safety Guard ==="
MOUNT_INFO="\$(df -P -k "\$SD_WORK_DIR" | awk 'NR==2{print \$1, \$4, \$6}')"
SRC_DEV="\$(echo "\$MOUNT_INFO" | awk '{print \$1}')"
AVAIL_KB="\$(echo "\$MOUNT_INFO" | awk '{print \$2}')"
MOUNT_PT="\$(echo "\$MOUNT_INFO" | awk '{print \$3}')"
echo "SD work dir : \$SD_WORK_DIR"
echo "Backing dev : \$SRC_DEV (mount=\$MOUNT_PT, avail=\$((AVAIL_KB / 1024)) MiB)"

if [[ "\$MOUNT_PT" == "/boot"* || "\$SD_WORK_DIR" == "/boot"* ]]; then
  echo "ERROR: Refusing to operate on boot partition (\$MOUNT_PT / \$SD_WORK_DIR)" >&2
  exit 1
fi
if (( AVAIL_KB < 2097152 )); then
  echo "ERROR: Insufficient free space on \$MOUNT_PT: \$((AVAIL_KB / 1024)) MiB < 2048 MiB required" >&2
  exit 1
fi

echo "=== [1/2] Building Atlas Physical SD Qualification Harness on \$(uname -m) (\$(g++ --version | head -n1)) ==="
INC=(
  -I"\$SRC/core/include" -I"\$SRC/block/include" -I"\$SRC/partition/include"
  -I"\$SRC/observability/include" -I"\$SRC/cache/include" -I"\$SRC/vfs/include"
  -I"\$SRC/adapters/include" -I"\$SRC/sim/include" -I"\$SRC/fs/common/include"
  -I"\$SRC/fs/littlefs/include" -I"\$SRC/fs/fat/include" -I"\$SRC/fs/hfsplus/include"
  -I"\$SRC/fs/exfat/include" -I"\$SRC/fs/ext/include"
  -isystem "\$REPO/vendor/littlefs" -isystem "\$REPO/vendor/lzfse" -isystem "\$REPO/vendor/miniz"
)
DEFS=(-DATLAS_PROFILE_STRICT=1 -DATLAS_ALLOW_HEAP=0 -DLFS_NO_MALLOC -DLFS_NO_DEBUG -DLFS_NO_WARN -DLFS_NO_ERROR -DLFS_NO_ASSERT -DLFS_NAME_MAX=63 -DMINIZ_NO_STDIO -DMINIZ_NO_TIME -DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_ARCHIVE_WRITING_APIS)
CXXFLAGS=(-std=c++20 -O2 -mcpu=cortex-a7 -mfpu=neon-vfpv4 -pthread -Wall -Wextra -Wno-unused-parameter)
HARNESS_FLAGS=(-std=c++20 -O2 -mcpu=cortex-a7 -mfpu=neon-vfpv4 -pthread -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Werror)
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

g++ "\${HARNESS_FLAGS[@]}" "\${DEFS[@]}" "\${INC[@]}" \
  "\$REPO/hw_qual/pi2b_sd/atlas_pi2b_sd_qual.cpp" \
  "\$OBJ/libatlas_pi2b.a" -latomic -o "\$BIN/atlas_pi2b_sd_qual"

echo "Build complete: \$(ls -lh "\$BIN/atlas_pi2b_sd_qual")"
echo "=== Binary SHA-256 Checksum ==="
sha256sum "\$BIN/atlas_pi2b_sd_qual" | tee "\$JOB_DIR/binaries.sha256"

echo "=== [2/2] Running Physical SD Qualification / Endurance Campaign (mode=${MODE}) ==="
"\$BIN/atlas_pi2b_sd_qual" \
  --work-dir "\$SD_WORK_DIR" \
  --mode "${MODE}" \
  --duration-seconds "${DURATION_S}" \
  --threads "${THREADS}" \
  --report-interval "${REPORT_S}" \
  --sync-interval-ms "${SYNC_INTERVAL_MS}" \
  --max-write-mb "${MAX_WRITE_MB}" \
  --target-write-kib-s "${TARGET_WRITE_KIB_S}" \
  ${KEEP_FLAG}

echo "=== PI 2B PHYSICAL SD CAMPAIGN PASSED ==="
EOF
)

"$RV" run "$HOST" --job "$JOB_ID" --cmd "$REMOTE_CMD" --telemetry-interval 60
echo ""
echo "[pi2b_sd_qualify] Job ID : ${JOB_ID}"
echo "[pi2b_sd_qualify] Monitor: scripts/remote_validate.sh monitor ${HOST} --job ${JOB_ID}"
echo "[pi2b_sd_qualify] Fetch  : scripts/remote_validate.sh fetch ${HOST} --job ${JOB_ID} --out build/pi2b_sd_${JOB_ID}"
echo "[pi2b_sd_qualify] Cancel : scripts/remote_validate.sh cancel ${HOST} --job ${JOB_ID}"
