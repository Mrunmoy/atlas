# HFS+ Bidirectional Interoperability and Historical Elysium Evidence

This document records independent bidirectional HFS+ interoperability validation using Apple `hfsprogs` (`332.25`: `mkfs.hfsplus` and `fsck.hfsplus`) alongside the preserved historical Elysium HFS+ regression evidence.

## 1. Independent Bidirectional Validation (`hfsprogs 332.25`)

Executed via `HfsPlusVolume.BidirectionalInteropWithHfsprogs` in `src/fs/hfsplus/tests/test_hfsplus.cpp` inside `nix develop` (where `mkfs.hfsplus` and `fsck.hfsplus` are provisioned reproducibly by `flake.nix`).

### Direction A: Atlas `hfs_plus_volume` → `fsck.hfsplus -f -n`

| Mode | Volume Operations | `fsck.hfsplus -f -n` Findings |
| :--- | :--- | :--- |
| **Unjournaled** (`format(false, false)`) | Format 4 MiB image, create `/hello.txt` + `/docs/readme.txt`, write data, `unmount()` | **Passes** Extents Overflow B-tree, Catalog hierarchy, Extended Attributes, Volume Bitmap, and Volume Information (0 free-block errors, 0 catalog linkage errors). Reports 2 repairable warnings: `Reserved fields in the catalog record have incorrect data (4, 1)` (exit code 0). |
| **Journaled** (`format(false, true)`) | Format 4 MiB journaled image, create files, `unmount()` | Passes Catalog hierarchy and B-tree structure, and reports `Invalid volume free block count (It should be 858 instead of 817)` because the 41 journal blocks (`1` info block + `40` journal buffer blocks) are marked allocated in the allocation bitmap without corresponding `.journal_info_block` / `.journal` catalog file records. |

> **Note on `fsck.hfsplus` flags:** Without `-f`, `fsck.hfsplus -n` skips checking journaled volumes (`Volume appears to be OK` without inspecting structures). All Atlas validation runs pass `-f -n` to force full read-only structural verification.

### Direction B: `mkfs.hfsplus` → Atlas `hfs_plus_volume`

- **Image creation:** `mkfs.hfsplus -b 4096 -n c=4096,e=4096 -v ATLASIMG <image>` (4 MiB).
- **Verified working in Atlas:** `mount()`, `stat("/")`, `statvfs()`, and `opendir("/")` / `readdir()` succeed cleanly against the Apple-formatted volume.
- **Documented limitation:** Creating new files on a `mkfs.hfsplus`-formatted image currently returns `k_fs_err_invalid` (`-6`) in `atlas::hfsplus` due to catalog B-tree key/attribute expectations when inserting into an externally formatted Apple catalog header. Read/inspect interoperability is verified; write-side insertion into externally formatted `mkfs.hfsplus` images remains an open improvement item.

## 2. Preserved Historical Elysium HFS+ Test Evidence

During extraction from Elysium, all 8 historical standalone HFS+ test suites were restored and verified under GCC Debug, GCC ASan+UBSan, and Clang 17 (`test_atlas_hfsplus`, **107/107 tests passing**):

1. `test_hfsplus_types.cpp` — Endianness helpers, HFS+ epoch timestamp conversion, UTF-16BE / FastUnicodeCompare case-folding.
2. `test_hfsplus_btree.cpp` — B-tree header/map/index/leaf node traversal, binary search, node split, record insert/delete.
3. `test_hfsplus_catalog.cpp` — Catalog file/folder/thread records, CNID allocation, parent-child path resolution, rename, unlink, rmdir.
4. `test_hfsplus_allocation.cpp` — Allocation bitmap block search, multi-block extent allocation, release, free-block accounting.
5. `test_hfsplus_extents.cpp` — Inline 8-extent fork descriptors and Extents Overflow B-tree multi-extent chaining.
6. `test_hfsplus_journal.cpp` — Journal Info Block, Journal Header, transaction commit, checksum validation, crash replay recovery.
7. `test_hfsplus_volume.cpp` — End-to-end mount, format, CRUD, permissions, symlink/hardlink edge cases, and newly added journaled `truncate()` (shrink with tail extent release + zero-fill extend).
8. `test_hfsplus_compressed.cpp` — DECMPFS / LZFSE / zlib (`miniz`) transparent compressed-file read support.

All restored suites run automatically in CTest (`test_atlas_hfsplus`) and are backed by the Clang `libFuzzer` + ASan/UBSan target `fuzz/fuzz_hfsplus.cpp` (>2.3M fuzzing executions, 0 crashes/UB).
