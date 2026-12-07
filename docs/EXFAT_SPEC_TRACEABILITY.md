<!-- SPDX-License-Identifier: MIT -->
<!-- Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com> -->

# Native exFAT Specification Traceability (`atlas::exfat`)

This document traces the implementation of Atlas's zero-allocation, caller-owned native C++20 exFAT filesystem backend (`src/fs/exfat/`) to the authoritative **Microsoft exFAT File System Specification**.

## 1. Architecture & Strict-Profile Compliance

- **Zero dynamic allocation**: `atlas_exfat` compiles with `-fno-exceptions -fno-rtti` and passes `tools/check_no_alloc.py` with zero heap, exception, or RTTI symbol references.
- **Caller-owned arena (`atlas::exfat::exfat_arena`)**: All working buffers (4 × 4096-byte sector buffers for data/dir, FAT cache, Allocation Bitmap cache, and auxiliary I/O), decoded Up-Case Table mappings (256-entry O(1) Latin-1 table + 2048-entry sorted BMP override table), and fixed-capacity open file (`8`) and directory (`4`) handle tables are caller-owned inline members.
- **Zero hidden globals**: Multiple independent `exfat_volume` instances can operate concurrently on separate block devices and arenas.
- **64-bit addressing**: All sector LBAs, byte offsets, `DataLength`, and `ValidDataLength` fields use 64-bit unsigned integers (`uint64_t`), enabling >4 GiB volumes and >4 GiB files.

## 2. Microsoft exFAT Specification Traceability Matrix

| Spec Section | Specification Feature | Implementation Symbol(s) | Verification Test(s) |
|---|---|---|---|
| **3.1** | Main Boot Sector (LBA 0) & Backup Boot Sector (LBA 12): `JumpBoot`, `FileSystemName` (`"EXFAT   "`), `MustBeZero[53]`, `PartitionOffset`, `VolumeLength`, `FatOffset`, `FatLength`, `ClusterHeapOffset`, `ClusterCount`, `FirstClusterOfRootDirectory`, `VolumeSerialNumber`, `FileSystemRevision` (`0x0100`), `BytesPerSectorShift` (`9..12`), `SectorsPerClusterShift` (`sum <= 25`), `NumberOfFats` (`1..2`), `BootSignature` (`0xAA55`) | `exfat_types.hpp` (`boot_sector`, `k_bpb_*`), `exfat_volume::load_boot_region()`, `exfat_volume::format()` | `ExfatVolume.CapabilitiesAndDestructiveAuthorization`, `ExfatVolume.Native4KiBSectorVolume`, `ExfatVolume.RejectsMalformedBootAndMetadata` |
| **3.1.14** | `VolumeFlags`: `ActiveFat` (bit 0), `VolumeDirty` (bit 1), `MediaFailure` (bit 2), `ClearToZero` (bit 3); set dirty on RW mount, clear on clean unmount, untouched on RO mount | `k_vflag_*`, `exfat_volume::set_volume_dirty()`, `mount()`, `unmount()` | `ExfatVolume.DirtyBitAndReadOnlySemantics` |
| **3.2 & 3.3** | Extended Boot Sectors (sectors 1..8, trailing `0xAA550000`), OEM Parameters (sector 9), Reserved Sector (sector 10) | `exfat_volume::load_boot_region()`, `exfat_volume::format()` | `ExfatVolume.BackupBootRegionFallbackWhenMainCorrupted`, `ExfatVolume.RejectsMalformedBootAndMetadata` |
| **3.4** | Boot Checksum (sector 11 / 23): 32-bit rotate-right-by-1 + add over sectors 0..10 excluding byte offsets `106`, `107`, and `112` | `boot_checksum_step()`, `boot_checksum()` | `ExfatTypes.BootChecksumSkipsVolumeFlagsAndPercentInUse`, `ExfatVolume.BackupBootRegionFallbackWhenMainCorrupted`, `ExfatVolume.RejectsMalformedBootAndMetadata` |
| **3.5** | Backup Boot Region (sectors 12..23) automatic fallback when Main Boot Region fails validation | `exfat_volume::mount()`, `used_backup_boot()` | `ExfatVolume.BackupBootRegionFallbackWhenMainCorrupted` |
| **4.1** | FAT32-width 32-bit LE cluster chain (`0xFFFFFFF8` media, `0xFFFFFFFF` reserved/EOC, `0xFFFFFFF7` bad, valid clusters `2..ClusterCount+1`) | `fat_read()`, `fat_write()`, `chain_next_cluster()`, `chain_cluster_at()`, `chain_count_clusters()` | `ExfatVolume.NoFatChainContiguousAndFragmentedTransition`, `ExfatVolume.PreallocateReservesClustersWithoutChangingLogicalSize` |
| **7.1** | `0x81` Allocation Bitmap directory entry & single-sector cached cluster bitmap allocator | `alloc_bitmap_entry`, `bitmap_get()`, `bitmap_set()`, `alloc_cluster()`, `alloc_contiguous_run()`, `count_free_clusters()` | `ExfatVolume.NoFatChainContiguousAndFragmentedTransition`, `ExfatVolume.AllocationExhaustionAndFaultInjection`, `ExfatVolume.SixtyFourBitLargeVolumeAndOver4GiBFile` |
| **7.2** | `0x82` Up-Case Table directory entry, exact 32-bit `TableChecksum`, compressed (`0xFFFF` skip runs) & uncompressed table decoding, case-insensitive Unicode comparison | `upcase_table_entry`, `upcase_checksum_step()`, `load_upcase_table()`, `upcase_char()`, `names_equal_ci()` | `ExfatVolume.LongFilenamesUnicodeUpCaseAndDirectoryGrowth`, `ExfatVolume.RejectsMalformedBootAndMetadata` |
| **7.3** | `0x83` Volume Label directory entry (up to 11 UTF-16LE code units) | `k_entry_volume_label`, `exfat_volume::format()` | `ExfatVolume.CapabilitiesAndDestructiveAuthorization` |
| **7.4, 7.6, 7.7** | Directory Entry Set (`0x85` File + `0xC0` Stream Extension + `1..17 × 0xC1` File Name), exact 16-bit `SetChecksum` (skipping bytes 2..3), exact 16-bit `NameHash` over up-cased UTF-16LE, UTF-8 ↔ UTF-16LE conversion (including surrogate pairs) | `entry_set_checksum()`, `compute_name_hash()`, `dir_read_entry_set()`, `dir_create_entry_set()`, `dir_update_entry_set_meta()`, `dir_delete_entry_set()` | `ExfatTypes.EntrySetChecksumSkipsBytes2And3`, `ExfatTypes.NameHashDeterministicAndCaseSensitiveToInput`, `ExfatVolume.LongFilenamesUnicodeUpCaseAndDirectoryGrowth`, `ExfatVolume.RejectsMalformedBootAndMetadata` |
| **7.6.1** | `GeneralSecondaryFlags`: `AllocationPossible` (bit 0) and `NoFatChain` (bit 1) contiguous allocation optimization + automatic FAT materialization on fragmentation | `ensure_file_clusters()`, `materialize_fat_chain()`, `dir_grow()` | `ExfatVolume.NoFatChainContiguousAndFragmentedTransition`, `ExfatVolume.SixtyFourBitLargeVolumeAndOver4GiBFile` |
| **7.6.5 & 7.6.7** | `ValidDataLength` vs `DataLength`: reads in `[ValidDataLength, DataLength)` return zeroes; writes past `ValidDataLength` zero-fill the intermediate hole | `read()`, `write()`, `truncate()`, `zero_fill_file_range()` | `ExfatVolume.SixtyFourBitLargeVolumeAndOver4GiBFile`, `ExfatVolume.OpenFlagsAppendExclusiveTruncateAndSeekHoleZeroFill` |

## 3. Declared Backend Capabilities & Honesty Contract

| Capability | Declared Value | Rationale |
|---|---|---|
| `fs_name` | `"exfat"` | Native Microsoft exFAT backend. |
| `concurrency` | `volume_serialized` | Single-sector caches in `exfat_arena` require volume-level serialization. |
| `durability` | `non_journaled` | Standard exFAT has no metadata journal; `sync_volume()` flushes dirty caches and calls `block_device::sync()`, and `VolumeDirty` is managed across mount/unmount, but mid-mutation power loss can still leave orphaned clusters or partial directory updates. |
| `max_file_size` | `UINT64_MAX` | 64-bit `DataLength` and 64-bit LBA addressing (bounded in practice by volume capacity). |
| `max_name_len` | `255` | Up to 255 UTF-16 code units across 17 `0xC1` File Name entries. |
| `supports_case_sensitive` | `false` | Case-insensitive, case-preserving via on-disk `0x82` Up-Case Table. |
| `supports_preallocate` | `true` | `preallocate()` allocates clusters (materialized in FAT chain) without modifying logical `DataLength`. |
| `supports_stable_file_id` | `false` | exFAT has no persistent inode/CNID table; a file's directory entry slot moves on cross-directory `rename()`. Leaving this `false` honestly opts out of VFS page-cache identity assumptions. |
| `supports_symlinks` | `false` | exFAT has no native symbolic link entry type. |
| `supports_hard_links` | `false` | exFAT does not support multiple directory entries referencing the same cluster chain. |

## 4. Known Limitations & Out-of-Scope Features

1. **No TexFAT (Transaction-Safe exFAT) dual-FAT / dual-bitmap journaling**: `format()` creates a single FAT (`NumberOfFats = 1`) and single Allocation Bitmap. When mounting an external 2-FAT volume, `ActiveFat` (bit 0 of `VolumeFlags`) selects the active FAT and corresponding Allocation Bitmap.
2. **No OEM Parameters or Vendor Extension (`0xE0`/`0xE1`) interpretation**: Benign vendor secondary entries are included in `SetChecksum` validation during read but are not interpreted or preserved across rename.
3. **Timestamps**: `format()` and file/directory creation write a deterministic default DOS timestamp (`2026-01-01 00:00:00`) because `exfat_volume` does not require a wall-clock dependency; `stat()` decodes on-disk `LastModifiedTimestamp` to Unix epoch seconds.
4. **Up-Case Table non-identity mapping capacity**: `exfat_arena::k_max_upcase_mappings` supports up to `2048` non-identity mappings for `U+0100..U+FFFF` (in addition to full O(1) lookup for `U+0000..U+00FF`). Standard Unicode BMP has ~1,050 non-identity uppercase mappings, so all real-world Windows/Linux/macOS exFAT Up-Case tables fit comfortably; synthetic tables with >2,048 non-identity entries above `U+00FF` return `core::error::unsupported`.
5. **Host `exfatprogs` interop**: `ExfatVolume.BidirectionalInteropWithExfatprogs` automatically runs bidirectional `mkfs.exfat` / `fsck.exfat` validation when `exfatprogs` is installed on the host and skips cleanly via `GTEST_SKIP()` when absent.
