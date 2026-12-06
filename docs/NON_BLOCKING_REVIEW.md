# Bare-Metal Non-Blocking Execution and Concurrency Review

This document provides an honest architectural review of Atlas's bare-metal execution model and concurrency boundaries (Objectives 4 and 5).

## 1. Queued Blocking Execution vs. Resumable Asynchronous Execution

Atlas's `atlas::scheduler::request_scheduler` provides a bounded, allocation-free request queue with priority ordering, anti-starvation aging, deadline expiration, cancellation, and caller-buffer bounce isolation.

**Architectural distinction:**

| Property | Queued Blocking Execution (`request_scheduler::step_one()`) | Resumable Asynchronous State Machine |
| :--- | :--- | :--- |
| **How work progresses** | `step_one()` dequeues one request and calls `vfs::read()` / `vfs::write()` / `vfs::sync()` synchronously to completion. | Every filesystem and block-driver step yields on hardware busy (DMA/SPI/SD/Flash status) and resumes from an explicit state machine without blocking the caller stack. |
| **Behavior on RTOS / POSIX** | When driven by a dedicated storage worker thread, caller threads return immediately from `submit_*()` and are decoupled from device stalls on *other* threads. | Same caller decoupling, plus a single thread can multiplex multiple in-flight operations on the same volume. |
| **Behavior on single-threaded bare metal** | Calling `step_one()` from a superloop **blocks the CPU** for the entire duration of the underlying `read_sectors()` / `write_sectors()` / filesystem operation. | Calling `poll()` returns `in_progress` in bounded microseconds while DMA/SPI/SD hardware completes in the background. |
| **In-flight cancellation** | `cancel()` on a `queued` request succeeds immediately (`ok`). `cancel()` on an `in_flight` request returns `error::busy` because the synchronous backend cannot be preempted mid-call. | State machine can abort cleanly at the next bus boundary or DMA transfer completion. |

**Conclusion:** Atlas's current `request_scheduler` + filesystem backends (`atlas::littlefs`, `atlas::fat`, `atlas::hfsplus`) implement **queued synchronous execution**, **not** genuinely resumable non-blocking bare-metal execution. All three filesystem engines (including vendored upstream LittleFS) have synchronous `block_device::read_sectors()` / `write_sectors()` call stacks and cannot yield mid-transaction on a single-threaded bare-metal superloop.

## 2. Empirical 2.5-Second Storage Stall Acceptance Results

Executed in `tests/acceptance/test_stall_isolation.cpp` (`StallIsolationAcceptance.TwoPointFiveSecondStallMeasuresMultiDeviceAndSameVolumeBehavior`):

- **Setup:** Device A (`/devA`, `littlefs_volume` over 32-slot write-back `block_cache` over `stalling_block_device`) and Device B (`/devB`, independent `littlefs_volume` over `ram_block_device`) mounted concurrently in one `vfs_instance` with per-volume mutexes (`vol_a_mtx`, `vol_b_mtx`).
- **Fault:** 2,500 ms wall-clock stall injected into Device A's `read_sectors()` on an uncached read of `/devA/cold.bin`.

| Client | Workload | Measured Latency | Progressed During Stall? | Outcome |
| :--- | :--- | ---: | :---: | :--- |
| Client 1 | Uncached read on Device A (`/devA/cold.bin`) | **2,500.13 ms** | No (target of stall) | `ok`, data verified |
| Client 2 | 50× open/write/read/close cycles on Device B (`/devB/work.bin`) | **0.50 ms total** (0.02 ms max/op) | **Yes (50/50 ops completed mid-stall)** | `ok`, data verified |
| Client 3 | Cached read on Device A (`/devA/hot.bin`) | **2,497.89 ms** | **No** | `ok`, data verified |
| Client 4 | Buffered write on Device A (`/devA/buffered.bin`) | **2,497.94 ms** | **No** | `ok`, data verified |

### Remaining Backend Serialization Limitations

1. **Cross-device isolation works:** Because `vfs_instance` releases `table_mutex` after acquiring the mount slot's `in_flight` reference count and before locking `volume_mutex`, a 2.5-second stall on Device A has **zero impact** on Device B (50 full file workflows completed in 0.50 ms total).
2. **Same-volume serialization remains:** Because all three filesystem backends (`atlas::littlefs`, `atlas::fat`, `atlas::hfsplus`) require single-threaded access to their mutable volume state, `vfs_instance` holds `volume_mutex` for the full duration of each backend call. Consequently, a cached read (`hot.bin`) or buffered write (`buffered.bin`) targeting the **same stalled volume** cannot bypass an in-flight uncached read on that volume, even when its data blocks are resident in `block_cache`.
3. **Path to finer-grained same-volume concurrency (future work):** Enabling cached reads and buffered writes to progress on a stalled volume would require either (a) a VFS-level page/file-extent cache above the filesystem layer (decoupled from `volume_mutex` for clean hits) or (b) reader/writer lock decomposition inside custom filesystem implementations with lock-free or per-file extent caching.
