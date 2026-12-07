# Atlas Native ext2/ext4 Specification Traceability

This document traces the native C++20 ext2/ext4 implementation in `src/fs/ext/` against the Linux ext2/ext3/ext4 on-disk specification (`Documentation/filesystems/ext4/`), JBD2 journal format, and Atlas Strict-profile engineering requirements.

## 1. Architecture & Strict-Profile Compliance

| Requirement | Implementation | Verification |
|---|---|---|
| Zero dynamic memory allocation | Caller-owned `atlas::ext::ext_arena` (~29 KiB) holds all block, bitmap, indirect/extent, directory, and superblock scratch buffers; fixed-capacity handle tables (`k_max_open_files = 8`, `k_max_open_dirs = 4`). | `tools/check_no_alloc.py` on `libatlas_ext.a` passes with 0 alloc/exception/RTTI symbols. |
| No exceptions / No RTTI / `noexcept` APIs | Compiled with `-fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Werror`. | CMake `atlas_add_module(atlas_ext ...)` + `check_no_alloc.py`. |
| Stable persistent file-object ID | `capabilities().supports_stable_file_id = true`; `file_id(backend_handle)` and `stat().file_id` return the persistent ext inode number. | `ExtRamTest.FileReadWriteSeekTellTruncate`, `ExtRamTest.DirectoriesRenameReaddirAndStableFileId`. |
| Destructive format authorization | `format()` returns `error::authorization_required` unless `destructive_authorization::authorize()` is passed. | `ExtRamTest.FormatRequiresAuthorization`. |

## 2. ext2 Read-Write Specification Traceability

| On-Disk Structure / Feature | Spec Reference | Code Location | Tests |
|---|---|---|---|
| Primary superblock (offset 1024, magic `0xEF53`) | ext4 docs §Super Block | `ext_types.hpp` (`superblock`, `parse_superblock`, `serialize_superblock`), `ext_volume.cpp` (`mount`, `format`) | `ExtRamTest.FormatRequiresAuthorization`, `ExtRamTest.FeatureFlagsAndMalformedMediaRejection` |
| Backup superblock validation & formatting (`SPARSE_SUPER`) | ext4 docs §Block Group Layout | `ext_types.hpp` (`is_sparse_super_group`), `ext_volume.cpp` (`validate_backup_superblock`, `format`) | `ExtMultiGroupTest.BackupSuperblockValidationDetectsCorruption`, `ExtInteropTest.AtlasFormattedExt2PassesE2fsckAndDebugfs` |
| 32-bit block group descriptors | ext4 docs §Block Group Descriptors | `ext_types.hpp` (`block_group_desc`, `parse_bgd`, `serialize_bgd32`), `ext_volume.cpp` (`read_bgd`, `write_bgd`) | All `ExtRamTest` and `ExtInteropTest` suites |
| Block & inode allocation bitmaps (with `e2fsck`-compliant tail padding) | ext4 docs §Block and Inode Allocation | `ext_volume.cpp` (`alloc_block`, `free_block`, `alloc_inode`, `free_inode`, `format`) | `ExtRamTest.SingleAndDoubleIndirectBlocksAndReclaim`, `ExtInteropTest.AtlasFormattedExt2PassesE2fsckAndDebugfs` |
| 128-byte & 256-byte inodes (`i_size_lo` + `i_size_high`) | ext4 docs §Inode Table | `ext_types.hpp` (`inode`, `parse_inode`, `serialize_inode`), `ext_volume.cpp` (`read_inode`, `write_inode`) | `ExtInteropTest.Mke2fsExt2ReadModifyAndVerifyWithE2fsck` (256-byte inodes), `ExtRamTest.*` (128-byte inodes) |
| Direct + Single + Double + Triple indirect block addressing | ext4 docs §Direct/Indirect Block Addressing | `ext_volume.cpp` (`map_indirect_block`, `get_or_alloc_block`, `free_inode_blocks_from`, `free_indirect_tree`) | `ExtRamTest.SingleAndDoubleIndirectBlocksAndReclaim`, `ExtRamTest.SparseTripleIndirectBlockWriteReadAndReclaim` |
| Sparse files (unallocated holes read as zero) | POSIX / ext2 sparse holes | `ext_volume.cpp` (`read`, `map_indirect_block`, `truncate_inode`) | `ExtRamTest.SparseFileHolesReadAsZero`, `ExtRamTest.SparseTripleIndirectBlockWriteReadAndReclaim` |
| Linear directory entries (`ext2_dir_entry_2`, `INCOMPAT_FILETYPE`) | ext4 docs §Linear (Classic) Directories | `ext_volume.cpp` (`dir_lookup`, `dir_add_entry`, `dir_remove_entry`, `dir_update_entry_inode`, `readdir`) | `ExtRamTest.DirectoriesRenameReaddirAndStableFileId`, `ExtInteropTest.*` |
| Fast symlinks (`<= 60` B inline in `i_block`) & slow symlinks (`> 60` B in data blocks) | ext4 docs §Symbolic Links | `ext_volume.cpp` (`symlink`, `readlink`, `read_symlink_target`, `resolve_path`) | `ExtRamTest.SymlinksFastAndSlowAndHardLinks`, `ExtInteropTest.AtlasFormattedExt2PassesE2fsckAndDebugfs` |
| Hard links & deferred open-file unlink | POSIX / ext2 `i_links_count` | `ext_volume.cpp` (`link`, `unlink`, `close`, `destroy_inode_if_unlinked`) | `ExtRamTest.SymlinksFastAndSlowAndHardLinks`, `ExtRamTest.UnlinkWhileOpenDefersFreeUntilClose` |

## 3. Shared ext4 Foundation Traceability

| Feature | Spec Reference | Code Location | Behavior & Tests |
|---|---|---|---|
| Strict `INCOMPAT` feature enforcement | ext4 docs §Feature Compatibility | `ext_types.hpp` (`incompat_flags`), `ext_volume.cpp` (`mount`) | Unknown `INCOMPAT` flags reject both RO and RW mounts with `error::unsupported` (`ExtRamTest.FeatureFlagsAndMalformedMediaRejection`). |
| Strict `RO_COMPAT` feature enforcement | ext4 docs §Feature Compatibility | `ext_types.hpp` (`ro_compat_flags`), `ext_volume.cpp` (`mount`) | Unsupported `RO_COMPAT` flags refuse RW mount (`error::read_only`) while permitting RO mount (`ExtRamTest.FeatureFlagsAndMalformedMediaRejection`, `ExtInteropTest.Mke2fsExt4ReadOnlyExtentsCrc32cAndJbd2`). |
| ext4 extent trees (`0xF30A` magic, depth 0 leaf + depth >= 1 index, unwritten extents) | ext4 docs §Extent Tree | `ext_types.hpp` (`extent_header`, `extent_idx`, `extent_leaf`), `ext_volume.cpp` (`map_extent_block`) | Verified against real `mke2fs -t ext4` images (`ExtInteropTest.Mke2fsExt4ReadOnlyExtentsCrc32cAndJbd2`) and synthetic depth-1 multi-level extent trees (`ExtInteropTest.Ext4Depth1ExtentTreeTraversal`). |
| 64-bit block group descriptors (`EXT4_FEATURE_INCOMPAT_64BIT`) | ext4 docs §64-bit Block Group Descriptors | `ext_types.hpp` (`parse_bgd`), `ext_volume.cpp` (`read_bgd`) | Verified on real `mke2fs -t ext4` 64-bit images (`ExtInteropTest.Mke2fsExt4ReadOnlyExtentsCrc32cAndJbd2`). |
| CRC32c metadata checksums (`EXT4_FEATURE_RO_COMPAT_METADATA_CSUM`) | ext4 docs §Checksums | `ext_types.hpp` (`crc32c_raw`, `compute_csum_seed`, `verify_superblock_checksum`, `verify_bgd_checksum`, `verify_inode_checksum`) | Verifies primary/backup superblock, BGD, and inode checksums; corrupted checksum rejected with `error::corrupt_metadata` (`ExtInteropTest.Mke2fsExt4ReadOnlyExtentsCrc32cAndJbd2`). |
| JBD2 journal superblock parsing & dirty journal guard (`HAS_JOURNAL`) | ext4 docs §Journal (jbd2) | `ext_types.hpp` (`jbd2_superblock`, `parse_jbd2_superblock`), `ext_volume.cpp` (`inspect_journal`, `mount`) | Parses big-endian JBD2 superblock (`0xC03B3998`), exposes `journal_status()`, refuses RW mount (`error::unsupported`) when `s_start != 0` or `INCOMPAT_RECOVER` is set (`ExtInteropTest.DirtyJbd2JournalRefusesRwMount`). |

## 4. Bidirectional Linux Interop Verification

- **Atlas -> Linux (`e2fsck -f -n` + `debugfs`)**: Tested on both 1 KiB-block (2 MiB) and 4 KiB-block (16 MiB) images with files, nested directories, indirect-block files, fast/slow symlinks, and hard links. `e2fsck -f -n` exits with code 0 (zero errors).
- **Linux (`mke2fs -t ext2` + `debugfs`) -> Atlas RW -> Linux (`e2fsck -f -n`)**: Populated by Linux tools, read and mutated by Atlas (new dir, file write, hard link), verified clean by `e2fsck -f -n` (exit code 0).
- **Linux (`mke2fs -t ext4` + `debugfs`) -> Atlas RO**: Default Linux ext4 image (`has_journal`, `extent`, `64bit`, `flex_bg`, `metadata_csum`, `dir_nlink`, `extra_isize`, `huge_file`) mounted read-only; extent-based small and 200 KiB files, symlinks, CRC32c checksums, and JBD2 superblock verified accurately.

## 5. Honest ext4 Scope & Limitations

The following ext4 features are intentionally **not yet implemented** and are safely guarded by feature-flag checks:

- **ext4 read-write mutations** (extent tree insertion/splitting, CRC32c metadata checksum recomputation on write, 64-bit BGD updates): volumes with `INCOMPAT_EXTENTS`, `INCOMPAT_64BIT`, `INCOMPAT_FLEX_BG`, or `RO_COMPAT_METADATA_CSUM` are strictly read-only (`mount(false)` returns `error::read_only`).
- **JBD2 journal replay**: dirty journals (`s_start != 0` or `INCOMPAT_RECOVER`) are detected and refused for RW mount (`error::unsupported`); read-only inspection is permitted.
- **Unsupported `INCOMPAT` features** (rejected with `error::unsupported` on both RO and RW mount): `compression`, `journal_dev`, `meta_bg`, `mmp`, `ea_inode`, `dirdata`, `largedir`, `inline_data`, `encrypt`, `casefold`.
- **HTree (`dir_index`) directory indexing**: read linearly; if a linear ext2 directory with `EXT2_INDEX_FL` is mutated, `EXT2_INDEX_FL` is cleared so `e2fsck` validates the directory as a clean linear directory.
- **Extended attributes (`xattr`), POSIX ACLs, and timestamps**: `stat()` exposes on-disk `i_mtime`; Atlas does not inject a wall-clock source into `ext_volume`, so newly created inodes leave timestamps at 0 unless populated externally.
