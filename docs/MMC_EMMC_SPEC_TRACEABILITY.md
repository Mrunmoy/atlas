# Atlas MMC/eMMC Protocol Specification Traceability

## Reference Specification

- **Standard**: JEDEC Standard **JESD84-B51** (Embedded MultiMediaCard / eMMC Electrical Standard v5.1)
- **Implementation**: `src/mmc/` (`atlas_mmc` / `atlas::mmc`)
- **Architecture**: Register-independent, zero-allocation, exception-free, RTTI-free C++20 protocol layer with injected `atlas::mmc::mmc_host_controller` and `atlas::block::block_device` adapter (`emmc_block_device`). Zero coupling to `src/sd/` or hardware MMIO registers.

---

## Specification Traceability Matrix

| JESD84-B51 Area | Section / Register | Atlas Implementation | Verification Status |
|---|---|---|---|
| **Device Reset & Identification** | §6.4, CMD0 / CMD1 (OCR) / CMD2 (CID) / CMD3 (RCA) / CMD9 (CSD) / CMD7 (Select) | `emmc_protocol::init()`, `parse_cid()`, `parse_csd()` | Verified in `test_atlas_mmc` (`FullInitSequenceAndDescriptorParsing`, `OcrPollingTimeout`, `LegacyByteAddressedDeviceInitAndIo`) |
| **EXT_CSD Discovery & 64-bit Capacity** | §7.4, CMD8 (`SEND_EXT_CSD`), `SEC_COUNT` [215:212], `EXT_CSD_REV` [192] | `emmc_protocol::init()`, `parse_ext_csd()` | Verified in `test_atlas_mmc` (including simulated 60 GiB `SEC_COUNT` > 4 GiB and legacy <=2 GiB byte-addressed fallback with CMD16) |
| **Bus Width & Timing Negotiation** | §6.6.2, CMD6 (`SWITCH`), `BUS_WIDTH` [183] (1/4/8-bit SDR/DDR), `HS_TIMING` [185] (Legacy/HS/HS200/HS400), `DEVICE_TYPE` [196], `CMD13` status polling | `emmc_protocol::negotiate_bus_and_timing()`, `switch_ext_csd()` | Verified in `test_atlas_mmc` (`BusWidthAndTimingNegotiationModes`: Legacy, HS SDR/DDR, HS200 + tuning hook, HS400 sequence, graceful fallback) |
| **Single & Multi-Block Data I/O** | §6.6.10–6.6.13, CMD17 / CMD18 / CMD23 / CMD24 / CMD25 / CMD12 | `emmc_protocol::read_blocks()`, `write_blocks()` | Verified in `test_atlas_mmc` (`SingleAndMultiBlockReadWriteWithChunking`) |
| **Volatile Write Cache & Flush** | §6.6.31, `CACHE_CTRL` [33], `FLUSH_CACHE` [32], `CACHE_SIZE` [252:249] | `emmc_protocol::set_cache_enabled()`, `flush_cache()` | Verified in `test_atlas_mmc` (`VolatileWriteCacheFlushAndPowerLossSemantics`: unflushed data lost on simulated power cut; flushed data preserved) |
| **Reliable Write (FUA Semantics)** | §6.6.24, CMD23 bit 31 + CMD25, `REL_WR_SEC_C` [222] | `emmc_protocol::write_blocks(..., reliable_write=true)`, `emmc_block_device::write_sectors_fua()` | Verified in `test_atlas_mmc` (`ReliableWriteBypassesVolatileCacheAndChunksToRelWrSecC`) |
| **Hardware Partitions & Safety Guard** | §6.2, `PARTITION_CONFIG` [179], `BOOT_SIZE_MULT` [226], `RPMB_SIZE_MULT` [168], `GP_SIZE_MULT` [154:143] | `emmc_protocol::select_partition()`, `partition_info()`, `set_protected_partition_writes_allowed()` | Verified in `test_atlas_mmc` (`PartitionDiscoverySelectionAndProtectedWriteGuard`: Boot1/Boot2/RPMB protected by default; explicit unlock; User/Boot1/GP1 isolation) |
| **Erase, TRIM & DISCARD** | §6.6.9, CMD35 / CMD36 / CMD38, `SEC_FEATURE_SUPPORT` [231], `ERASED_MEM_CONT` [181] | `emmc_protocol::erase()` | Verified in `test_atlas_mmc` (`EraseTrimAndDiscardOperations`) |
| **Error Handling & Bus Recovery** | §6.13, R1 status bits (`COM_CRC_ERROR`, `DEVICE_ECC_FAILED`, `SWITCH_ERROR`, `WP_VIOLATION`, `OUT_OF_RANGE`, `ADDRESS_MISALIGN`), CMD12 + CMD13 | `r1_status::to_atlas_error()`, `emmc_protocol::recover_from_error()` | Verified in `test_atlas_mmc` (`ErrorInjectionAndCmd12Recovery`, `Cmd13SwitchErrorAndR1FaultRecovery`) |
| **Block Device PAL Integration** | Atlas `block_device` / `block_device_info` contract | `emmc_block_device` (`src/mmc/include/atlas/mmc/emmc_block_device.hpp`) | Verified in `test_atlas_mmc` (`BlockDeviceAdapterRoundTripAndCapabilities`, `ReadOnlyCsdWriteProtectEnforced`) |
| **JEDEC / Linux `mmc.h` Parity & Golden Descriptors** | §6.6, §7.1–§7.4, Linux 6.8 `include/linux/mmc/mmc.h` | `mmc_types.hpp`, `emmc_protocol.cpp` | Verified in `test_atlas_mmc` (`JedecConformanceTest`: 6 tests covering Linux `mmc.h` parity, Samsung/Micron 32 GiB eMMC 5.1/5.0 golden binaries, OCR byte vs sector wire addressing, HS400 ordering & fallbacks, malformed EXT_CSD, and R1/SWITCH_ERROR recovery) |

---

## Independent JEDEC JESD84-B51 & Linux `mmc.h` Cross-Reference Audit

`src/mmc/include/atlas/mmc/mmc_types.hpp` and `src/mmc/emmc_protocol.cpp` were independently cross-referenced against JEDEC JESD84-B51 and the Linux 6.8 kernel header `/usr/src/linux-hwe-6.8-headers-6.8.0-149/include/linux/mmc/mmc.h`.

### 1. Verified Parity (`JedecConformanceTest` in `src/mmc/tests/test_mmc.cpp`)

- **Constants & Bitfields (`LinuxMmcHeaderAndJesd84B51ConstantParity`)**: Exact parity verified across all 21 command indices (`CMD0`..`CMD38`), OCR register bits (bit 31 `MMC_CARD_BUSY`, bit 30 sector-mode, voltage windows), 33 `EXT_CSD` byte offsets (`32`..`504`), `CMD6` argument bit packing (`[25:24]` access mode, `[23:16]` index, `[15:8]` value, `[2:0]` cmd set), R1 status bits and `error_mask`, `DEVICE_TYPE` bits, `BUS_WIDTH` values, `HS_TIMING` values, `SEC_FEATURE_SUPPORT` bits, and `CMD38` erase/trim/discard/secure arguments.
- **Golden Binary Production Descriptors (`GoldenBinaryDescriptorsSamsungAndMicron32GiB`)**: Tested full `parse_cid()`, `parse_csd()`, `parse_ext_csd()`, and `emmc_protocol::init()` against golden binary CID, CSD (`CSD_STRUCTURE=3`, `SPEC_VERS=4`, `C_SIZE=0xFFF`), and 512-byte `EXT_CSD` images matching:
  - Samsung KLMBG2JETD-B041 (32 GiB HS400 eMMC 5.1, `EXT_CSD_REV=8`, `CSD_STRUCTURE=2`, `SEC_COUNT=0x03A3E000`, 4 MiB Boot1/Boot2/RPMB, 64 MiB cache).
  - Micron MTFC32GAZAQHD-IT (32 GiB HS400 eMMC 5.0, `EXT_CSD_REV=7`, `CSD_STRUCTURE=2`, `SEC_COUNT=0x039F8000`, 4 MiB Boot1/Boot2/RPMB, 1 MiB cache, 16 MiB GP1).
- **OCR Byte-Mode vs. Sector-Mode Wire Addressing (`OcrByteModeVsSectorModeWireAddressNegotiation`)**: Verified `CMD1` advertises `0x40FF8080`, byte-mode (`OCR` bit 30 = 0) issues `CMD16(512)` and transmits byte addresses (`lba * 512`) on `CMD17`/`CMD24`/`CMD35`/`CMD36`, while sector-mode (`OCR` bit 30 = 1) skips `CMD16` and transmits sector LBA addresses (`lba`).
- **HS400 Switch Sequence Ordering & Fallback Ladder (`Hs400SwitchSequenceOrderingAndCapabilityFallbacks`)**: Verified exact ordered bus event sequence (`1.8V -> 8-bit SDR -> HS200 + 200 MHz + tuning -> HS + 52 MHz -> 8-bit DDR -> HS400 + 200 MHz`), 1.2V HS400 negotiation, and progressive fallback (`HS400 -> HS200 8-bit -> HS DDR -> HS 8-bit SDR -> HS 4-bit SDR -> Legacy 26 MHz`).
- **Malformed EXT_CSD & R1/SWITCH_ERROR Recovery (`MalformedExtCsdAndCrcInitFailure`, `Cmd13SwitchErrorAndR1FaultRecovery`)**: Verified `CMD8` `COM_CRC_ERROR` aborts `init()` cleanly, all-zero malformed `EXT_CSD` safely reports 0 sectors and rejects I/O/cache/trim, and recovery succeeds after `CMD13` `SWITCH_ERROR`, `OUT_OF_RANGE`, `ADDRESS_MISALIGN`, `WP_VIOLATION`, `COM_CRC_ERROR`, and mid-transfer `DATA` stuck states.

### 2. Protocol Observations & Spec Gaps Identified

1. **CID `MDT` Year Base (`parse_cid()`):** `parse_cid()` always computes `mfg_year = 1997 + year_code`. Per JEDEC JESD84-B51 §7.2.7, devices with `EXT_CSD_REV >= 5` (eMMC 4.5+) shifted the MDT base year to `2013` (`year_code + 2013`). Callers interpreting `mfg_year` on eMMC 4.5+ should add `+16` when `ext_csd().ext_csd_rev >= 5`.
2. **HS400 Step-Down Clock Ordering (`negotiate_bus_and_timing()`):** During `HS200 -> HS` step-down, `switch_ext_csd(hs_timing, high_speed)` polls `CMD13` before lowering the host clock to `<= 52 MHz`. On physical silicon, lowering the host clock to `<= 52 MHz` immediately after `CMD6` and prior to `CMD13` (as in Linux `mmc_select_hs400()`) avoids clocking a High-Speed-configured device at 200 MHz during status polling.
3. **`CMD13` `SWITCH_ERROR` State Cleanup (`switch_ext_csd()`):** When `CMD13` reports `SWITCH_ERROR` while the device is still in `PRG`, `poll_status_until_tran()` returns `core::error::unsupported` immediately without waiting for `TRAN`. Callers must invoke `recover_from_error()` to return the device to `TRAN` before issuing subsequent commands.
4. **HS400 Enhanced Strobe (`HS400ES`):** `EXT_CSD[184]` (`STROBE_SUPPORT`) is parsed, but `EXT_CSD_BUS_WIDTH_STROBE` (`BIT(7)`) is not used; HS400 always executes the standard HS200 tuning path.

---

## Validation Scope: Simulated Protocol, QEMU Investigation & Physical Hardware

### 1. Simulated Protocol Validation (Completed — 19/19 Tests Passing)

All 19 tests in `test_atlas_mmc` (including the 6-test `JedecConformanceTest` suite) pass under both Debug and ASan+UBSan against `atlas::mmc::test::sim_emmc_device`, a deterministic, register-independent software model of an eMMC 5.1 device and host controller. Zero dynamic allocation, zero exceptions, zero RTTI, and zero deleting destructors are verified via `tools/check_no_alloc.py` on `libatlas_mmc.a`.

### 2. QEMU SDHCI / eMMC Emulation Investigation

Checked the pinned QEMU toolchain in `flake.nix` (`nixos-24.05`, `QEMU emulator version 8.2.7`):

```text
$ nix develop --command qemu-system-arm -device help | grep -iE "emmc|mmc|sdhci|sd-card"
name "sd-card", bus sd-bus
name "sd-card-spi", bus sd-bus, desc "SD SPI"
name "sdhci-pci", bus PCI

$ nix develop --command qemu-system-arm -device emmc,help
qemu-system-arm: -device emmc,help: Device 'emmc' not found
```

- **Finding:** QEMU 8.2.7 (`qemu-system-arm` and `qemu-system-aarch64`) exposes SD card (`sd-card`, `sd-card-spi`) and PCI SDHCI (`sdhci-pci`), but does **not** include the QEMU 9.x `emmc` device model (which adds `CMD1`, `EXT_CSD`, boot/RPMB partitions, and `CMD6` eMMC switching). Live QEMU eMMC protocol execution requires upgrading to QEMU >= 9.1 (`-device emmc`) plus a bare-metal SDHCI `mmc_host_controller` implementation.

### 3. Physical eMMC Hardware Validation (Not Yet Performed)

No physical eMMC silicon or SoC SDHCI/eMMC host controller was attached in the current validation environment. The following hardware-dependent behaviors are **not** covered by simulation and must be validated when binding a platform `mmc_host_controller` driver to physical eMMC silicon:

- **Electrical & Signal Integrity**: 1.8V / 1.2V I/O voltage switching timing, HS200 `CMD21` sampling-point tuning window calibration, and HS400 data strobe (`DS`) DLL/delay-line calibration.
- **Physical NAND / FTL Power-Cut Behavior**: Real power-loss atomicity during NAND program/erase cycles and actual internal `FLUSH_CACHE` latency under wear.
- **RPMB Authenticated Frames**: While the RPMB hardware partition can be discovered and selected via `EXT_CSD[179]`, full JEDEC §6.6.22 HMAC-SHA256 authenticated RPMB frame framing/verification is not implemented in `emmc_protocol`.
- **Command Queuing (CQ / CQE)**: eMMC 5.1 Command Queuing (`CMD44`/`CMD45`/`CMD46`/`CMD47`) and Packed Commands are not implemented; I/O is synchronous single/multi-block.
- **Native 4 KiB Sector Devices**: Current protocol layer assumes 512-byte logical sectors (`kSectorSize = 512`).
