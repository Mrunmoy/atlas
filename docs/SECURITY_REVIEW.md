# Atlas Security and Correctness Review

## Scope

This review covers the untrusted-input parsing surfaces, memory-safety boundaries, concurrency lifecycles, and destructive-operation guards in Atlas:

- Partition parsers: `src/partition/mbr.cpp`, `src/partition/gpt.cpp`
- Filesystem parsers & writers: `src/fs/fat/fat_volume.cpp`, `src/fs/littlefs/littlefs_volume.cpp`, `src/fs/hfsplus/*.cpp`
- Decompression subsets: `vendor/lzfse/`, `vendor/miniz/`
- VFS, cache, and scheduler concurrency: `src/vfs/include/atlas/vfs/vfs.hpp`, `src/cache/include/atlas/cache/block_cache.hpp`, `src/scheduler/include/atlas/scheduler/request_scheduler.hpp`
- Standard/Hybrid runtime bridges: `src/api/newlib_syscalls.cpp`, `src/adapters/fuse/fuse_mount.cpp`

## Verified Controls & Mitigations

1. **Untrusted Media & Partition Bounds**
   - `mbr.cpp` and `gpt.cpp` validate sector sizes, LBA bounds (`first_lba <= last_lba < total_sectors`), entry counts, CRC32 checksums (header + partition array), and primary-to-backup GPT fallback without dynamic allocation.
   - `fat_volume.cpp` bounds all FAT cluster chain traversals (`steps <= m_fs.data_clusters`), rejects invalid BPB geometries, validates LFN ordinals (`1..20`) and checksums against the paired 8.3 short entry, and bounds path/name lengths to `fs::k_max_path_len` / `fs::k_max_name_len`.
   - `hfsplus/` validates B-tree node indices, record offsets/lengths, UTF-16 name bounds (`<= 255`), allocation block ranges (`>= first_user_abn()`), and journal block-list checksums and sector wraparound.

2. **Destructive-Operation Authorization**
   - `format()` (all backends), `write_protective_mbr()`, and `write_single_partition_gpt()` require an explicit `partition::destructive_authorization::authorize()` token; default-constructed tokens return `core::error::authorization_required`.

3. **Zero-Allocation & Memory Lifetime Safety (Strict Profile)**
   - Enforced automatically across all 10 static archives — including `atlas_strict_instantiation_check` (instantiating all header-only Strict templates) — by `tools/check_no_alloc.py` on both x86-64 and ARM Cortex-M0+/M4F/M7/A9.
   - Audit caught and eliminated deleting destructors (`_ZdlPvm`) in `block_device` and `raw_flash_device` by making their destructors `protected` non-virtual.

4. **Concurrency & Handle Lifecycle Safety**
   - `vfs_instance` tracks per-mount and per-file `in_flight` counts across the `table_lock -> volume_lock` transition, rejects stale/reused generational handles, enforces case-insensitive path equivalence for sharing/delete conflicts on FAT/HFS+, and cleans up backend handles if a device is removed mid-open.
   - `request_scheduler` copies writes `<= BounceBytes` into scheduler-owned bounce buffers and returns `core::error::busy` on in-flight `cancel()` to enforce caller-buffer quiescence.

5. **Coverage-Guided Fuzzing & Sanitizer Campaigns**
   - 4 Clang 17 `libFuzzer` + ASan + UBSan targets (`fuzz_mbr_gpt`, `fuzz_fat`, `fuzz_littlefs`, `fuzz_hfsplus`) executed >9.0M combined coverage-guided inputs with zero crashes, memory errors, or UB.
   - Full unit, concurrency, HFS+ (107 tests), and fault-injected acceptance suites pass under ASan+UBSan and ThreadSanitizer (TSan).

## Residual Risks & Recommendations

- **HFS+ large-volume (>4 GiB) files:** `hfsplus_backend::capabilities().max_file_size` is currently capped at `0xFFFFFFFFULL` (4 GiB - 1) due to 32-bit `file_stat::size` in the salvaged HFS+ layer; 64-bit LBA partition offsets (>4 GiB) are supported at the block/GPT layer.
- **Non-journaled FAT power-cut atomicity:** FAT16/32 is inherently non-journaled; power loss mid-FAT/directory update can leave orphan clusters (documented honestly in `capabilities().durability`). Use LittleFS or journaled HFS+ for power-loss-atomic storage.
- **FUSE3 mount privileges:** Live Linux FUSE3 mounting requires `/dev/fuse` and setuid `fusermount3` (or `CAP_SYS_ADMIN`).
