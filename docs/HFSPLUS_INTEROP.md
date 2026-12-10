# HFS+ Bidirectional Interoperability and Historical Elysium Evidence

This document records independent bidirectional HFS+ interoperability validation using Apple `hfsprogs` (`332.25`: `mkfs.hfsplus` and `fsck.hfsplus`) alongside the preserved historical Elysium HFS+ regression evidence.

## 1. Independent Bidirectional Validation (`hfsprogs 332.25`)

Executed via `HfsPlusVolume.BidirectionalInteropWithHfsprogs` in `src/fs/hfsplus/tests/test_hfsplus.cpp` inside `nix develop` (where `mkfs.hfsplus` and `fsck.hfsplus` are provisioned reproducibly by `flake.nix`).

### Direction A: Atlas `hfs_plus_volume` → `fsck.hfsplus -f -n`

| Mode | Volume Operations | `fsck.hfsplus -f -n` Findings |
| :--- | :--- | :--- |
| **Unjournaled** (`format(false, false)`) | Format 4 MiB image, create `/InteropDir` + `/InteropDir/FromAtlas.txt`, write data, `check()`, `unmount()` | **Passes cleanly (exit code 0, `The volume Atlas appears to be OK`)**: Extents Overflow B-tree, Catalog file, Catalog hierarchy, Extended Attributes, Volume Bitmap, and Volume Information all pass with **0 errors and 0 warnings**. |
| **Journaled** (`format(false, true)`) | Format 4 MiB journaled image (seeds `.hotfiles.btree`, `.journal_info_block`, `.journal`), create `/Journaled.txt`, write data, `unmount()` | **Passes cleanly (exit code 0, `The volume Atlas appears to be OK`)**: all 41 journal blocks accounted for by `.journal_info_block` and `.journal`, **0 free-block count errors**, **0 catalog reserved-field warnings**. |

> **Root cause resolved for previous catalog reserved-field warnings:** `catalog_folder_record::flags` previously defaulted to `k_catalog_thread_exists_mask` (`0x0002`), which per Apple TN1150 is valid only for `HFSPlusCatalogFile` records and is a reserved (must-be-zero) bit on `HFSPlusCatalogFolder` records. Defaulting `catalog_folder_record::flags` to `0` eliminated all `Reserved fields in the catalog record have incorrect data (4, 1)` warnings from `fsck.hfsplus -f -n`.
>
> **Note on `fsck.hfsplus` flags:** Without `-f`, `fsck.hfsplus -n` skips checking journaled volumes (`Volume appears to be OK` without inspecting structures). All Atlas validation runs pass `-f -n` to force full read-only structural verification.

### Direction B: `mkfs.hfsplus` → Atlas `hfs_plus_volume` (Full Read-Write) → `fsck.hfsplus -f -n`

- **Image creation:** `mkfs.hfsplus -b 4096 -n c=4096,e=4096 -v AtlasExt <image>` (4 MiB).
- **Verified working in Atlas (RW):** `mount(false)`, `stat("/")`, `statvfs()`, `mkdir("/FromAtlasDir")`, `open("/FromAtlasDir/hello.txt", read|write|create)`, `write()`, `close()`, re-open + `read()` data verification, `opendir("/")` / `readdir()`, and `unmount()` all succeed cleanly.
- **Independent post-write verification:** `fsck.hfsplus -f -n` on the Atlas-modified `mkfs.hfsplus` image passes with **exit code 0** (`The volume AtlasExt appears to be OK`, 0 errors, 0 warnings).
- **Root cause resolved for previous `k_fs_err_invalid` on create:** `mkfs.hfsplus` initializes volumes without a pre-allocated Extended Attributes B-tree (`attributes_file.total_blocks == 0`), leaving `m_attributes` unbound at mount time. `load_decmpfs_into_slot()` (invoked during `open()`), `listxattr()`, and `getxattr()` previously queried `m_attributes` without checking `m_attributes.is_bound()`, causing `open(..., create)` to fail with `k_fs_err_invalid` (`-6`). Guarding those paths when `!m_attributes.is_bound()` enabled full RW interoperability with `mkfs.hfsplus` images.

## 2. Preserved Historical Elysium HFS+ Test Evidence

During extraction from Elysium and subsequent hardening, all 8 historical standalone HFS+ test suites were restored and expanded alongside `test_hfsplus.cpp` (**115 total tests** in `test_atlas_hfsplus`: 114 core unit/conformance/regression tests passing on all hosts + `BidirectionalInteropWithHfsprogs` passing inside `nix develop` with `hfsprogs`, verified under GCC Debug + ASan+UBSan and `check_no_alloc.py`):

1. `test_endian.cpp` — Endianness helpers and HFS+ on-disk integer encoding.
2. `test_unicode.cpp` — UTF-16BE / FastUnicodeCompare case-folding and comparison.
3. `test_b_tree.cpp` — B-tree header/map/index/leaf node traversal, binary search, node split (including 8 KiB 255-record cap split), record insert/delete (including parent index key refresh on record 0 deletion).
4. `test_catalog.cpp` — Catalog file/folder/thread records, CNID allocation, parent-child path resolution, rename, unlink, rmdir.
5. `test_allocation.cpp` — Allocation bitmap block search, multi-block extent allocation, release, free-block accounting.
6. `test_extents.cpp` — Inline 8-extent fork descriptors and Extents Overflow B-tree multi-extent chaining.
7. `test_journal.cpp` — Journal Info Block, Journal Header, transaction commit with device `sync()` durability barriers, checksum validation, crash replay recovery.
8. `test_tn1150_conformance.cpp` — Apple Technical Note TN1150 format, HFSX case-sensitivity, and B-tree extension conformance checks.
9. `test_hfsplus.cpp` — End-to-end mount, format, CRUD, journaled `truncate()` (including partial shrink in Extents Overflow B-tree), multi-leaf large directory `readdir()`, fragmented multi-extent `grow_fork()` + seek-past-EOF zero-fill, 8 KiB allocation block journaled writes, `fsck` verification, and `hfsprogs` bidirectional RW interop.

All suites run automatically in CTest (`test_atlas_hfsplus`) and are backed by the Clang `libFuzzer` + ASan/UBSan target `fuzz/fuzz_hfsplus.cpp` (>2.3M fuzzing executions, 0 crashes/UB). Note: while DECMPFS/LZFSE/miniz decompression code is preserved in `src/fs/hfsplus/`, no standalone compressed-file unit test is currently included in `test_atlas_hfsplus`.
