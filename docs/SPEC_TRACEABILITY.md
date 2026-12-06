# Atlas Specification Traceability Matrix

| Specification | Version / Reference | Atlas Implementation | Verification & Interop Evidence |
|---|---|---|---|
| **UEFI GPT & Protective MBR** | UEFI Specification 2.10 §5.2–5.3 | `src/partition/mbr.cpp`, `src/partition/gpt.cpp` | `test_atlas_partition` (primary/backup fallback, 5 GiB 64-bit LBA), validated with `sgdisk -v`; `fuzz_mbr_gpt` (1.67M execs) |
| **FAT16 / FAT32 + VFAT LFN** | Microsoft FATGEN103 (Dec 2000) | `src/fs/fat/fat_volume.cpp` | `test_atlas_fat` (bidirectional `mkfs.vfat` + `fsck.vfat -n`, VFAT LFN + 8.3 collision aliases); `fuzz_fat` (2.39M execs) |
| **LittleFS** | LittleFS v2.11.2 (`LFS_NO_MALLOC`) | `vendor/littlefs/`, `src/fs/littlefs/` | `test_atlas_littlefs` (block & raw NOR flash), power-cut recovery in `test_atlas_acceptance`; `fuzz_littlefs` (3.00M execs) |
| **HFS+ / HFSX** | Apple Technical Note TN1150 | `src/fs/hfsplus/*.cpp`, `vendor/lzfse/`, `vendor/miniz/` | `test_atlas_hfsplus` (107 tests: endian, unicode NFD/case-fold, allocation, B-tree, catalog, extents, journal & double-crash replay, truncate, TN1150 checklist); `fuzz_hfsplus` (1.96M execs) |
| **SD Physical Layer** | SD Physical Layer Simplified Spec v9.10 (Native & SPI) | `src/sd/` | `test_atlas_sd` (7 protocol & CSD/CRC7/CRC16 tests) |
| **POSIX / Newlib & Linux FUSE3** | IEEE Std 1003.1 / Newlib reent / libfuse3 3.16 | `src/api/newlib_syscalls.cpp`, `src/adapters/fuse/fuse_mount.cpp` | `test_atlas_adapters`, ARM Cortex-M4F `_open_r.._sbrk_r` symbol verification, live `test_atlas_fuse` (`std::filesystem` + `std::fstream` + `FILE*` + native Atlas) |
| **Zephyr VFS / RTOS Adapters** | Zephyr `fs_file_system_t`, FreeRTOS, ThreadX | `src/adapters/include/atlas/adapters/` | `test_atlas_adapters` (POSIX worker, C callback block device, Zephyr VFS driver, external C-vtable FS backend) |
