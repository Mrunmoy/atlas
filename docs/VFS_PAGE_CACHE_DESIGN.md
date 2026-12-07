# Optional VFS-Level File-Data Cache Design (Same-Volume Stall Isolation)

This document investigates the architectural design required to allow cached reads and buffered writes on a **single mounted volume** to progress independently while another client is stalled on an uncached backend operation (e.g., the 2.5-second SD/flash stall scenario in `tests/acceptance/test_stall_isolation.cpp`).

> **Status:** Implemented and verified (`src/vfs/include/atlas/vfs/page_cache.hpp`, `src/vfs/include/atlas/vfs/stream_writer.hpp`, `src/vfs/tests/test_vfs_page_cache.cpp`, `tests/acceptance/test_stall_isolation.cpp`). Measured on a 2,500 ms stalled HFS+ volume: 20 cached reads complete in **0.03 ms**, buffered writes accept in **0.02 ms** with predictable `cache_full` backpressure, POSIX compat reads complete in **0.01 ms**, independent Device B completes 50 R/W cycles in **0.59 ms**, and post-stall `sync()` persists durably in **0.06 ms** inside **4,320 B** of caller-owned zero-alloc RAM. Backends without stable file identity (FAT16/32, LittleFS) explicitly opt out (`supports_stable_file_id = false`); HFS+ (CNID) and ext2/ext4 (inode) opt in (`supports_stable_file_id = true`).

---

## 1. Why `block_cache` Alone Cannot Isolate Same-Volume Stalls

Atlas currently places `block_cache<N>` **below** the filesystem layer (`vfs_instance` → `volume_mutex` → `filesystem_backend` → `block_cache` → `block_device`).

- **Cross-device isolation works today:** Each mount owns an independent `volume_mutex`, so Device B completes 50/50 R/W cycles in 0.50 ms during a 2,500 ms stall on Device A.
- **Same-volume serialization remains:** Because all three filesystem backends (`atlas::littlefs`, `atlas::fat`, `atlas::hfsplus`) mutate shared internal metadata structures (FAT tables, LittleFS lookahead/CTZ state, HFS+ B-tree/allocation windows), `vfs_instance` holds `volume_mutex` across every backend call. Even when a file's blocks are hot in `block_cache`, a second client on the same volume blocks at `volume_mutex` before ever reaching `block_cache`.

---

## 2. Proposed Architecture: Optional VFS-Level File-Data Page Cache

To serve cached reads and accept buffered writes on a stalled volume without holding `volume_mutex`, an optional, caller-owned, fixed-capacity **VFS page cache** (`vfs_page_cache<MaxPages, PageBytes>`) must sit **above** `volume_mutex`, inside `vfs_instance`:

```
Client Thread A (uncached read)  ──► page_cache_mtx (miss, release) ──► volume_mutex (stalled 2.5s) ──► backend
Client Thread B (cached read)    ──► page_cache_mtx (hit, copy, release) ──► returns in < 50 µs!
Client Thread C (buffered write) ──► page_cache_mtx (dirty page, release) ──► returns in < 50 µs!
```

### 2.1 File Identity Contract
- **Key:** `(mount_generation, backend_file_id, page_index)` — **never** a raw path string.
- **Why:** Case-insensitive filesystems (FAT, HFS+) and hard links (HFS+) allow multiple distinct paths (`/Report.txt`, `/report.txt`, `/dir/../Report.txt`) to alias the same underlying file.
- **Backend requirement:** Each `filesystem_backend` must expose a stable, unique `uint64_t file_id` on `open()` (e.g., HFS+ CNID, FAT starting cluster + dir entry LBA/offset, LittleFS metadata pair + tag) or opt out (`supports_vfs_page_cache = false`).

### 2.2 Coherence & Invalidation Contract
Every mutating VFS operation must maintain strict single-copy coherence:
1. **`write()` (buffered):** Copies data into dirty cache pages under `page_cache_mtx`, updating cached `logical_size`. If no clean slot is available (cache full), backpressure applies: either return `error::busy` (`reject_backpressure` policy) or flush dirty pages under `volume_mutex` (which blocks only when the dirty budget is exhausted).
2. **`truncate(new_size)`:** Under `page_cache_mtx`, discards all pages with `page_index * PageBytes >= new_size` and zeroes the tail of the partial boundary page; then acquires `volume_mutex` to truncate on disk.
3. **`unlink()` / `rename()`:** Invalidates or flushes pages for the target `file_id` before unlinking; `rename()` preserves `file_id` coherence because keys are `file_id`-based rather than path-based.
4. **`unmount()` / `notify_device_removed()`:**
   - Clean `unmount()`: flushes all dirty pages for `mount_generation` under `volume_mutex` before `backend->unmount()`.
   - Forced `unmount()` / `notify_device_removed()`: immediately marks dirty pages `indeterminate`, invalidates all pages for `mount_generation`, and increments `storage_metrics::recovery_events`.

### 2.3 Ordering & Durability Barriers
- **Lock hierarchy (strictly deadlock-free):** `m_table_mtx` → `page_cache_mtx` (leaf lock, never held across backend I/O!). `volume_mutex` is NEVER acquired while holding `page_cache_mtx` or `m_table_mtx`.
- **In-flight fill coordination:** A page undergoing backend fill is marked `state = filling` under `page_cache_mtx`, `page_cache_mtx` is released during the backend `read()`, and waiters on that *same* page wait on `condvar_interface` while clients accessing *other* cached pages proceed unimpeded.
- **`sync(fh)` / `sync_all()`:** Transitions all dirty pages for `fh` (or mount) to `flushing`, writes them sequentially through `volume_mutex` → `backend->write()` → `backend->sync_file()`, and only clears `dirty` after the backend confirms durability. If a writeback fails, the page remains `dirty` + `error_indeterminate` so data is never silently dropped.

### 2.4 Trade-Offs & Scope Decision
- **RAM cost:** A 32-page × 512 B VFS page cache adds ~18 KiB of caller-owned RAM on top of filesystem buffers.
- **Metadata operations remain serialized:** `open()`, `stat()`, `mkdir()`, `unlink()`, and `readdir()` still require `volume_mutex` because directory/B-tree/FAT metadata lives inside the backend.
- **Queued vs. Resumable Bare-Metal Execution:** Even with a VFS page cache, cache misses and writeback flushes execute synchronously inside `volume_mutex` (via `request_scheduler::step_one()` or caller threads). Genuinely resumable single-threaded bare-metal async execution remains a separate architectural milestone requiring non-blocking filesystem state machines and DMA/interrupt-driven block drivers.
