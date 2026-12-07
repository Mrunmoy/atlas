# Atlas Shared Interface Contracts

This document governs the shared contracts across Atlas's core storage layers (`atlas::core`, `atlas::block`, `atlas::fs`, `atlas::vfs`, `atlas::scheduler`). All independent workstreams (VFS page cache, exFAT, ext2/ext4, MMC/eMMC, NVMe, platform integrations) MUST adhere to these contracts without duplicating or diverging from them.

## 1. Addressing & Sizes

- **Logical Block Addressing (LBA):** 64-bit unsigned (`uint64_t`) across `atlas::block::block_device`, `partition_block_device`, and all protocol/filesystem layers.
- **File Sizes & Offsets:** 64-bit unsigned (`uint64_t`) for file sizes, positions, and `truncate()`/`preallocate()`, and 64-bit signed (`int64_t`) for `seek()` offsets.
- **Sector Geometry & Alignment:** `block_device_info` declares both logical `sector_size` and `physical_sector_size`, `dma_alignment_bytes`, and `max_transfer_sectors` (`0` = device handles chunking). Callers requiring DMA-safe transfers MUST honour `dma_alignment_bytes` or use a caller-owned bounce buffer.

## 2. Scatter/Gather & Device Capabilities

- `block_device_info::supports_scatter_gather` declares whether `read_sectors_sg()` / `write_sectors_sg()` are implemented.
- Backends that do not implement scatter/gather MUST return `core::error::unsupported`.
- `io_iovec` / `const_io_iovec` are zero-allocation, caller-owned buffer descriptors.
- `supports_fua` and `has_volatile_write_cache` honestly declare durability semantics.

## 3. Stable File-Object Identity (`supports_stable_file_id`)

- `filesystem_backend::capabilities().supports_stable_file_id` defaults to `false`.
- A backend MUST set `supports_stable_file_id = true` **only** when `file_id(backend_handle)` returns a persistent, volume-local `uint64_t` identity (e.g., HFS+ CNID, ext2/ext4 inode number) that remains stable across `rename()`, cluster/block allocation, and metadata compaction for the lifetime of the file object.
- Backends without guaranteed stable identity (e.g., FAT16/32 where directory entries move on rename and empty files have cluster 0, or LittleFS where metadata pairs relocate on wear-leveling compaction) MUST leave `supports_stable_file_id = false` and return `core::error::unsupported` from `file_id()`.
- The VFS file-data page cache keys pages by `(mount_gen, backend_file_id, page_index)` — **never** by path string alone — and automatically bypasses caching for backends with `supports_stable_file_id == false`.

## 4. Concurrency, Lock Ordering & Quiescence

- Every `filesystem_backend` honestly declares `concurrency_mode` (`volume_serialized`, `concurrent_read_serialized_write`, or `fine_grained`).
- Lock acquisition hierarchy (strictly acyclic, never inverted):
  1. `vfs_table_mutex` (brief metadata/handle table lookup only; never held across blocking I/O)
  2. `page_cache_mutex` (brief page lookup/state transition only; **never** held across blocking backend I/O)
  3. `volume_mutex` (serializes volume-serialized backend calls)
  4. `block_cache_mutex` / device controller lock
- All lifecycle teardown paths (`close()`, `closedir()`, `unmount()`, `unregister_syscall_bridge()`) drain in-flight operations using `core::condvar_interface` (or `mutex_interface::yield()` when no condvar is injected) — never unbounded busy-wait spinlocks.

## 5. Durability & Error Propagation

- **Accepted:** Write accepted into caller-owned RAM buffer / write-back page cache (not yet durable on media).
- **Written:** Bytes transferred to the underlying filesystem backend / block device (may still reside in volatile device cache if `has_volatile_write_cache == true`).
- **Durable:** `sync()` / `sync_file()` / `sync_volume()` has completed cleanly, flushing dirty page-cache pages in order, flushing backend metadata, and issuing `block_device::sync()`.
- No silent data loss: writeback or flush failures transition affected pages/blocks to an explicit error/indeterminate state (`core::error::indeterminate_write` / `core::error::not_durable`) until explicitly recovered or unmounted.
- Device removal (`core::error::device_removed`) propagates cleanly without leaking handles or deadlocking waiters.

## 6. Strict Zero-Allocation & Destructor Contract

- Abstract interfaces (`block_device`, `filesystem_backend`, `mutex_interface`, `condvar_interface`) MUST keep destructors `protected` and non-virtual (`~interface() = default;`) so instantiations never emit deleting destructors (`_ZdlPvm`) in Strict zero-allocation builds.
- All new modules MUST preserve Strict profile compatibility (`ATLAS_PROFILE_STRICT`: no heap, no exceptions, no RTTI).
