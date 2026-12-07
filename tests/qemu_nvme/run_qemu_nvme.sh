#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
#
# Build and run the bare-metal AArch64 Atlas NVMe interoperability harness against
# QEMU's emulated NVMe controller (-device nvme,drive=nvm,serial=ATLASNVME01),
# then independently verify the host-side backing disk image byte-for-byte.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

CXX="${AARCH64_CXX:-aarch64-unknown-linux-gnu-g++}"
NM="${AARCH64_NM:-aarch64-unknown-linux-gnu-nm}"
QEMU="${QEMU_SYSTEM_AARCH64:-qemu-system-aarch64}"

for tool in "$CXX" "$QEMU" python3; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "ERROR: required tool '$tool' not found in PATH (run inside 'nix develop')" >&2
        exit 1
    fi
done

TMPDIR="$(mktemp -d "${TMPDIR:-/tmp}/atlas_qemu_nvme.XXXXXX")"
trap 'rm -rf "$TMPDIR"' EXIT

ELF="${TMPDIR}/atlas_qemu_nvme.elf"
DISK_IMG="${TMPDIR}/nvme_disk.img"
SERIAL_LOG="${TMPDIR}/serial.log"

CXXFLAGS=(
    -std=c++20
    -O2
    -ffreestanding
    -fno-exceptions
    -fno-rtti
    -fno-threadsafe-statics
    -fno-use-cxa-atexit
    -fno-stack-protector
    -fno-pie
    -fno-pic
    -mstrict-align
    -mgeneral-regs-only
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wsign-conversion
    -Wshadow
    -Werror
    -I"${REPO_ROOT}/src/core/include"
    -I"${REPO_ROOT}/src/block/include"
    -I"${REPO_ROOT}/src/nvme/include"
)

echo "=== [1/4] Building freestanding AArch64 NVMe interop ELF ==="
"$CXX" -c "${SCRIPT_DIR}/start.S" -o "${TMPDIR}/start.o"
"$CXX" "${CXXFLAGS[@]}" -c "${SCRIPT_DIR}/main.cpp" -o "${TMPDIR}/main.o"
"$CXX" "${CXXFLAGS[@]}" -c "${REPO_ROOT}/src/nvme/nvme_controller.cpp" -o "${TMPDIR}/nvme_controller.o"
"$CXX" -nostdlib -no-pie -static -Wl,--build-id=none -Wl,--no-warn-rwx-segments -T "${SCRIPT_DIR}/linker.ld" \
    "${TMPDIR}/start.o" "${TMPDIR}/main.o" "${TMPDIR}/nvme_controller.o" \
    -o "$ELF"

if command -v "$NM" >/dev/null 2>&1; then
    if "$NM" -u "$ELF" | grep -E '\b(malloc|calloc|realloc|free|_Znwm|_Znam|_ZdlPv|_ZdlPvm|_ZdaPv)\b'; then
        echo "ERROR: dynamic allocation symbol found in freestanding ELF!" >&2
        exit 1
    fi
    echo "Zero-allocation ELF check: PASS"
fi

echo "=== [2/4] Creating 2 MiB NVMe backing disk image ==="
dd if=/dev/zero of="$DISK_IMG" bs=1M count=2 status=none

echo "=== [3/4] Running QEMU AArch64 virt with real -device nvme ==="
"$QEMU" --version | head -n 1
set +e
timeout 30 "$QEMU" \
    -M virt \
    -cpu cortex-a72 \
    -m 128M \
    -display none \
    -serial "file:${SERIAL_LOG}" \
    -monitor none \
    -no-reboot \
    -kernel "$ELF" \
    -drive file="$DISK_IMG",if=none,id=nvm,format=raw \
    -device nvme,drive=nvm,serial=ATLASNVME01
QEMU_RC=$?
set -e

cat "$SERIAL_LOG"

if [[ $QEMU_RC -ne 0 ]]; then
    echo "ERROR: QEMU exited with status $QEMU_RC" >&2
    exit 1
fi

if grep -q "\[QEMU-NVME\] FAIL" "$SERIAL_LOG"; then
    echo "ERROR: QEMU NVMe harness reported FAIL" >&2
    exit 1
fi

if ! grep -q "\[QEMU-NVME\] PASS" "$SERIAL_LOG"; then
    echo "ERROR: Expected '[QEMU-NVME] PASS' not found in serial output" >&2
    exit 1
fi

echo "=== [4/4] Independent host-side verification of QEMU NVMe backing disk image ==="
python3 - "$DISK_IMG" <<'PYEOF'
import sys

img_path = sys.argv[1]
with open(img_path, "rb") as f:
    disk = f.read()

expected_size = 2 * 1024 * 1024
assert len(disk) == expected_size, f"Unexpected image size: {len(disk)} != {expected_size}"

# 1. Verify LBA 0 (512 bytes at offset 0)
exp_lba0 = bytearray(((i ^ 0xA5) & 0xFF) for i in range(512))
tag0 = b"ATLAS-QEMU-NVME-LBA0"
exp_lba0[0:len(tag0)] = tag0
actual_lba0 = disk[0:512]
assert actual_lba0 == bytes(exp_lba0), "LBA 0 mismatch on host backing image!"
print(f"[HOST-VERIFY] LBA 0    (offset 0x{0:06x},   512B): MATCH  tag={actual_lba0[:20]!r}")

# 2. Verify unwritten gap LBA 1..15 remains zeroed
gap = disk[512:16 * 512]
assert all(b == 0 for b in gap), "Unwritten LBA 1..15 region was unexpectedly modified!"
print(f"[HOST-VERIFY] LBA 1-15 (offset 0x{512:06x},  7680B): ALL-ZERO OK")

# 3. Verify LBA 16..39 (24 sectors = 12,288 bytes = 3-page PRP list transfer)
multi_len = 24 * 512
exp_multi = bytearray(((i * 37 + 0x5A) & 0xFF) for i in range(multi_len))
tag_start = b"ATLAS-PRP-MULTI-PAGE"
tag_end = b"ATLAS-PRP-END-MARKER"
exp_multi[0:len(tag_start)] = tag_start
exp_multi[multi_len - len(tag_end):multi_len] = tag_end
off_multi = 16 * 512
actual_multi = disk[off_multi:off_multi + multi_len]
assert actual_multi == bytes(exp_multi), "LBA 16..39 multi-page PRP payload mismatch on host backing image!"
print(f"[HOST-VERIFY] LBA 16   (offset 0x{off_multi:06x}, 12288B): MATCH  start={actual_multi[:20]!r} end={actual_multi[-20:]!r}")

# 4. Verify LBA 40..55 (16 sectors = 8,192 bytes = 2-page PRP1+PRP2 transfer)
two_len = 16 * 512
exp_two = bytearray(((i * 29 + 0x17) & 0xFF) for i in range(two_len))
tag_two = b"ATLAS-PRP1-PRP2-2PG!"
exp_two[0:len(tag_two)] = tag_two
off_two = 40 * 512
actual_two = disk[off_two:off_two + two_len]
assert actual_two == bytes(exp_two), "LBA 40..55 2-page PRP1+PRP2 payload mismatch on host backing image!"
print(f"[HOST-VERIFY] LBA 40   (offset 0x{off_two:06x},  8192B): MATCH  tag={actual_two[:20]!r}")

# 5. Verify LBA 4090..4095 (6 sectors = 3,072 bytes near end of 2 MiB disk)
high_len = 6 * 512
exp_high = bytearray(((i * 13 + 0x3C) & 0xFF) for i in range(high_len))
tag_high = b"ATLAS-HIGH-LBA-4090!"
exp_high[0:len(tag_high)] = tag_high
off_high = 4090 * 512
actual_high = disk[off_high:off_high + high_len]
assert actual_high == bytes(exp_high), "LBA 4090..4095 high-LBA payload mismatch on host backing image!"
print(f"[HOST-VERIFY] LBA 4090 (offset 0x{off_high:06x},  3072B): MATCH  tag={actual_high[:20]!r}")

print("[HOST-VERIFY] PASS: All 24,064 written bytes verified byte-for-byte at exact LBA offsets")
PYEOF
