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
| **Error Handling & Bus Recovery** | §6.13, R1 status bits (`COM_CRC_ERROR`, `DEVICE_ECC_FAILED`, `SWITCH_ERROR`, `WP_VIOLATION`, etc.), CMD12 + CMD13 | `r1_status::to_atlas_error()`, `emmc_protocol::recover_from_error()` | Verified in `test_atlas_mmc` (`ErrorInjectionAndCmd12Recovery`) |
| **Block Device PAL Integration** | Atlas `block_device` / `block_device_info` contract | `emmc_block_device` (`src/mmc/include/atlas/mmc/emmc_block_device.hpp`) | Verified in `test_atlas_mmc` (`BlockDeviceAdapterRoundTripAndCapabilities`, `ReadOnlyCsdWriteProtectEnforced`) |

---

## Validation Scope: Simulated Protocol vs. Physical eMMC Hardware

### 1. Simulated Protocol Validation (Completed)

All tests in `test_atlas_mmc` execute against `atlas::mmc::test::sim_emmc_device`, a deterministic, register-independent software model of an eMMC 5.1 device and host controller. This validates:

- Exact JEDEC command ordering and state-machine legality (`IDLE -> READY -> IDENT -> STBY -> TRAN -> DATA/RCV/PRG`).
- Bit-accurate CID, CSD, EXT_CSD, OCR, CMD6, CMD23, and R1 encoding/decoding.
- Multi-block transfer chunking, volatile cache buffering vs. `FLUSH_CACHE` durability, reliable write cache bypass, partition isolation and write-protection guards, and `CMD12` mid-transfer error recovery.
- Zero dynamic allocation, zero exceptions, zero RTTI, and zero deleting destructors verified via `tools/check_no_alloc.py` on `libatlas_mmc.a`.

### 2. Physical eMMC Hardware Validation (Not Yet Performed)

No physical eMMC silicon or SoC SDHCI/eMMC host controller was attached during this workstream. The following hardware-dependent behaviors are **not** covered by simulation and must be validated when binding a platform `mmc_host_controller` driver to physical eMMC silicon:

- **Electrical & Signal Integrity**: 1.8V / 1.2V I/O voltage switching timing, HS200 `CMD21` sampling-point tuning window calibration, and HS400 data strobe (`DS`) DLL/delay-line calibration.
- **Physical NAND / FTL Power-Cut Behavior**: Real power-loss atomicity during NAND program/erase cycles and actual internal `FLUSH_CACHE` latency under wear.
- **RPMB Authenticated Frames**: While the RPMB hardware partition can be discovered and selected via `EXT_CSD[179]`, full JEDEC §6.6.22 HMAC-SHA256 authenticated RPMB frame framing/verification is not implemented in `emmc_protocol`.
- **Command Queuing (CQ / CQE)**: eMMC 5.1 Command Queuing (`CMD44`/`CMD45`/`CMD46`/`CMD47`) and Packed Commands are not implemented; I/O is synchronous single/multi-block.
- **Native 4 KiB Sector Devices**: Current protocol layer assumes 512-byte logical sectors (`kSectorSize = 512`).
