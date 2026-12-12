# Atlas STM32H743 (FK743M2) Zephyr RTOS Qualification Firmware

Integrated single-firmware qualification suite for Atlas (`ATLAS_PROFILE_STRICT=1`, `ATLAS_ALLOW_HEAP=0`, `-fno-exceptions -fno-rtti`) on **STM32H743 (FK743M2)** under **Zephyr RTOS**, reusing Hephaestus's STM32H743 `stm32_sdmmc_h7` + `cortex_m7_dcache_ops` drivers read-only.

## Qualification Phases (UART Console: `USART1` PA9/PA10 @ 115200 8N1)

1. **Phase 1 — Physical SDMMC1 Hardware Probe (READ-ONLY SAFE BY DEFAULT):**
   - Initializes `SDMMC1` (`0x52007000`, PC8..PC12, PD2 AF12) via Hephaestus `stm32_sdmmc_h7` (400 kHz identification -> 4-bit bus width via ACMD6 -> high-speed data clock).
   - Reports card presence, RCA, SDHC/SDXC capacity, and Cortex-M7 D-cache status (`cortex_m7_dcache_ops`).
   - Executes read-only single-block IDMA reads and multi-block reads across LBA 0..15 with D-cache clean/invalidate maintenance, byte-for-byte cross-check, CRC32c, and latency distribution (P50/P95/P99/max us).
   - Inspects LBA 0 MBR / LBA 1 GPT via Atlas's partition parsers to identify blank/disposable vs. partitioned media.
   - **Write safety:** Physical SD writes are disabled by default (`CONFIG_ATLAS_HW_ALLOW_SD_WRITE=n`).
2. **Phase 2 — All 7 Native Atlas Filesystems on Bounded AXI SRAM Pool:**
   - Sequentially formats, mounts, creates `/qual/data.bin` (4 KiB), syncs, unmounts, re-mounts, reads back, and verifies CRC32c across **LittleFS v2.11.2, FAT16, FAT32, exFAT, HFS+, ext2, and ext4+JBD2** using a single caller-owned 128 KiB sparse RAM block device + shared FS arena union.
3. **Phase 3 — Concurrent Multi-Task Zephyr DAQ + 2.5 s Storage Stall:**
   - Runs 4 independent preemptive Zephyr threads: Acquisition (P2, 160.16 KiB/s), Heartbeat/Diagnostic (P4, 4 Hz), Storage Drain (P5, rotating Atlas LittleFS log with a controlled 2500 ms stall), and Verification/CRC (P6).
   - Configurable endurance duration via `CONFIG_ATLAS_ENDURANCE_SECONDS` (default `15` s smoke; up to `28800` s = 8 h).

## STM32H743 Memory Budget (`fk743m5_xih6` + FK743M2 Overlay)

| Region | Used | Capacity | Utilization | Notes |
|---|---:|---:|---:|---|
| Flash (`flash0`) | 204,984 B | 2,097,152 B (2 MiB) | 9.77% | All 7 native Atlas FSes + Hephaestus SDMMC1 + Zephyr kernel |
| AXI SRAM (`sram0`) | 510,208 B on the eight-hour ELF | 524,288 B (512 KiB) | 97.3% | `_image_ram_end - _image_ram_start = 0x7c900`. 14,080 B remain and Zephyr assigns that tail to the libc arena (`CONFIG_HEAP_MEM_POOL_SIZE=0`). `g_idma_bounce` is at `0x24000400`. `g_axi_pool` is at `0x24004400` |
| D2 SRAM (`sram1`..`sram3`) | 0 B | 294,912 B (288 KiB) | 0.00% | Untouched / available for expansion |

## Build Commands

### Physical STM32H743 (`fk743m5_xih6`)
Note: Nordic NCS v3.2.4 workspaces omit `hal_stm32` by default; pass `hal_stm32` (Zephyr pinned revision `3a4b521441607646ec43bece2c53f333ce7f9b69`) in `EXTRA_ZEPHYR_MODULES` if not already present under `$ZEPHYR_BASE/../modules/hal/stm32`.

```bash
export ZEPHYR_BASE=/home/mrumoy/ncs/v3.2.4/zephyr
export ZEPHYR_TOOLCHAIN_VARIANT=zephyr
export ZEPHYR_SDK_INSTALL_DIR=/home/mrumoy/ncs/toolchains/2ac5840438/opt/zephyr-sdk
export PATH="/home/mrumoy/ncs/toolchains/2ac5840438/usr/bin:$PATH"

west build --no-sysbuild -b fk743m5_xih6 -d build_h7_zephyr hw_qual/stm32h743_zephyr -- \
  -DEXTRA_ZEPHYR_MODULES="$(pwd);/path/to/hal_stm32"

# Optional 8-hour soak build:
#   add -DCONFIG_ATLAS_ENDURANCE_SECONDS=28800
```

### Host Smoke Run (`native_sim/native/64`)
Executes Phase 2 (all 7 native Atlas filesystems) and Phase 3 (4-thread Zephyr DAQ + 2.5 s stall) on Linux:

```bash
west build --no-sysbuild -b native_sim/native/64 -d build_sim_zephyr hw_qual/stm32h743_zephyr -- \
  -DEXTRA_ZEPHYR_MODULES="$(pwd)" -DCONFIG_ATLAS_ENDURANCE_SECONDS=6
./build_sim_zephyr/zephyr/zephyr.exe
```
