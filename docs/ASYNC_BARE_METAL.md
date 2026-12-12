# Atlas Resumable Bare-Metal Asynchronous File & Stream I/O

## Overview

Atlas provides a stackless, zero-allocation, zero-RTOS, single-threaded asynchronous I/O stack designed for bare-metal superloops and DMA/interrupt-driven storage controllers (SD/eMMC, QSPI/OSPI, NVMe, AHCI).

Unlike thread-pool or RTOS-task wrappers that hide blocking `read_sectors()`/`write_sectors()` calls behind a background thread, Atlas's bare-metal async stack is **genuinely resumable on a single CPU thread**: every `poll()` step inspects hardware/ISR completion state and returns immediately with `atlas::core::async_status::pending` while DMA bursts or media flushes are in flight.

## Layered Architecture

```
+-----------------------------------------------------------------------+
|  Application Superloop (1 kHz control loop, sensors, telemetry)       |
|  - Single CPU thread, ZERO RTOS, ZERO mutexes, ZERO dynamic memory    |
+-----------------------------------+-----------------------------------+
                                    | acquire_frame_lease() / commit_frame_lease() / poll()
                                    v
+-----------------------------------------------------------------------+
|  atlas::vfs::async_bare_metal_daq_recorder<MaxFrames, FrameBytes>     |
|  (src/vfs/include/atlas/vfs/async_file_io.hpp)                        |
|  - Caller-owned static ring buffer (zero-copy leases)                 |
|  - Contiguous multi-frame batching without wrap-around bounce copies  |
|  - Deterministic `queue_full` backpressure + drop counter             |
+-----------------------------------+-----------------------------------+
                                    | start_write() / start_read() / start_sync() / poll()
                                    v
+-----------------------------------------------------------------------+
|  atlas::vfs::async_extent_file                                        |
|  (src/vfs/include/atlas/vfs/async_file_io.hpp)                        |
|  - Walks caller-owned non-contiguous `std::span<const block_extent>`  |
|  - Sector-aligned zero-copy I/O across arbitrary fragmented extents   |
|  - Piggybacks final durable `sync` onto the last extent               |
+-----------------------------------+-----------------------------------+
                                    | start_read() / start_write() / poll() / request_cancel()
                                    v
+-----------------------------------------------------------------------+
|  atlas::block::async_block_transfer                                   |
|  (src/block/include/atlas/block/async_transfer_machine.hpp)           |
|  - Splits each extent into `max_transfer_sectors` DMA bursts          |
|  - Yields cleanly on transient `busy` / `queue_full` hardware queues  |
+-----------------------------------+-----------------------------------+
                                    | submit_read() / submit_write() / submit_sync() / poll()
                                    v
+-----------------------------------------------------------------------+
|  atlas::block::async_block_device                                     |
|  (src/block/include/atlas/block/async_block_device.hpp)               |
|  - Non-blocking DMA descriptor submission & ISR flag polling          |
+-----------------------------------------------------------------------+
```

## Core Contracts

### 1. `async_extent_file`
- **Caller-owned state**: Holds only pointers/spans and small scalar cursors (zero heap allocation, strictly `-fno-exceptions -fno-rtti`).
- **Extent mapping**: Accepts a caller-owned `std::span<const block_extent>` (`{start_lba, sector_count}`). Extents may be non-contiguous and out-of-order; zero-length extents are skipped cleanly.
- **Zero-copy sector alignment**: Offsets and buffer lengths must be multiples of `dev.info().sector_size` (`core::error::alignment_error` is returned otherwise). No hidden bounce buffers are allocated.
- **Buffer lifetime**: Caller must keep the extent table and read/write buffers valid and untouched until `poll().is_done()` returns `true` or `request_cancel()` returns `core::error::ok`.
- **Safe cancellation**:
  - If no hardware DMA burst is active on the bus, `request_cancel()` transitions immediately to `idle` and returns `core::error::ok`.
  - If a DMA burst is active and cannot be aborted mid-burst by hardware, `request_cancel()` returns `core::error::busy`. The caller continues calling `poll()` until the active DMA burst completes, at which point `poll()` returns `async_status::cancelled` without submitting further chunks or extents.
- **Error propagation**: `io_error`, `device_removed`, `read_only`, `out_of_range`, and `alignment_error` are propagated explicitly with partial `bytes_transferred` preserved.

### 2. `bounded_extent_ring<MaxExtents>` & `async_growing_extent_file<MaxExtents>`
- **Bounded O(1) dynamic growth**: `bounded_extent_ring<MaxExtents>` is a fixed-capacity, zero-allocation circular extent queue. `async_growing_extent_file<MaxExtents>` wraps it to stream continuously across arbitrarily many dynamically pre-allocated non-contiguous `block_extent` entries using constant RAM.
- **Append while DMA is active**: `push_extent(ext)` appends to the ring tail without touching the active head extent or in-flight DMA state, allowing a caller or background metadata task to feed new extents while `start_append()` is actively transferring.
- **Automatic extent reclamation**: As each extent is completely written, `poll()` advances the ring cursor and immediately pops/reclaims the consumed extent slot in O(1).
- **Low-watermark pre-allocation**: `remaining_bytes()` and `needs_prealloc(low_watermark_bytes)` let the caller trigger synchronous filesystem pre-allocation before the stream ever hits EOF.
- **Clean exhaustion handling**: If the ring is empty when `start_append()` is called (or runs dry mid-transfer because no new extents were pushed in time), `core::error::no_space` is returned cleanly with accurate `bytes_transferred` and without corrupting in-flight DMA transfers. Pushing to a full ring returns `core::error::queue_full`.

### 3. `async_bare_metal_daq_recorder<MaxFrames, FrameBytes>`
- **Zero-copy producer leases**:
  1. `acquire_frame_lease(lease)` reserves the next ring slot and returns a `std::span<uint8_t>` directly inside the recorder's static DMA-aligned (`alignas(64)`) ring buffer.
  2. The sensor/ISR producer writes samples directly into `lease.data` (zero copies).
  3. `commit_frame_lease(lease)` publishes the frame for DMA draining.
- **Stall absorption via contiguous batching**: When media stalls (e.g., 2.5-second SD/eMMC garbage-collection or wear-leveling pause), committed frames accumulate safely in the ring while `poll()` returns `async_status::pending` immediately on every superloop tick. In-flight slots are never overwritten until `async_extent_file::poll()` reports `completed`. Once the stall clears, `poll()` drains contiguous runs of committed frames in large multi-sector DMA batches.
- **A/B double-buffered file rotation & async metadata hooks**:
  - Use `attach_rotating(dev, extents, max_file_bytes, generation_id)` (or `attach(dev, extents, initial_offset_bytes, max_file_bytes, generation_id)`) to configure a rotating active file, and call `stage_next_rotation_file(next_extents, max_bytes, generation_id)` to pre-stage the standby slot.
  - When the active file reaches `max_file_bytes` (or when `request_rotate()` is called), the recorder finishes the current DMA burst, issues a durable `start_sync()` on the retiring file, publishes a `completed_rotation_info` record (`generation_id`, `bytes_written`, `frames_written`, `crc32`, `status`), and seamlessly switches to the staged standby file at offset 0 — while continuing to accept incoming DAQ frames in the bounded ring with **zero dropped frames**.
  - Consume retired records via `take_completed_rotation(out_info)` so the caller/metadata task can commit `i_size`, close the retired file, and pre-allocate the next standby file asynchronously.
  - If the active file fills (or `request_rotate()` is called) with no standby staged, `poll()` reports `core::error::no_space` and increments `stats().rotations_deferred_no_standby` once while keeping buffered frames intact; staging a standby file later resumes rotation and drains the ring cleanly.
- **Deterministic backpressure & telemetry**: `daq_recorder_stats` exposes `dropped_frames`, `frames_dropped_overrun`, `max_pending_frames`, `rotations_completed`, and `rotations_deferred_no_standby`. If the ring saturates, `acquire_frame_lease()` returns `core::error::queue_full` without corrupting in-flight DMA buffers.

## Honest Distinction: Extent-Mapped Async Data Path vs. Synchronous Metadata Ops

Atlas draws a clear, honest boundary between **data-path async I/O** and **filesystem metadata operations**:

| Operation Class | Execution Model | Why |
|---|---|---|
| **Extent-mapped file read/write/sync** (`async_extent_file`, `async_growing_extent_file`) | **Genuinely resumable single-threaded bare-metal async** (`async_block_device` + `poll()`) | Fixed or circularly bounded extent table requires no dynamic block allocation or tree locks; every DMA burst and flush yields immediately. |
| **Continuous DAQ streaming & A/B rotation** (`async_bare_metal_daq_recorder`) | **Genuinely resumable single-threaded bare-metal async** | Zero-copy ring buffer + double-buffered `async_extent_file` absorbs multi-second media stalls across file rotation boundaries on a single CPU thread with zero RTOS/mutexes. |
| **Filesystem metadata ops** (FAT cluster chain growth, ext4 extent-tree/JBD2 commits, HFS+ B-tree lookup, LittleFS CTZ metadata commits, VFS `open`/`unlink`/`rename`) | **Synchronous** (`atlas::block::block_device`) | Metadata tree traversal, journaling, and directory mutations are implemented as synchronous state routines over `block_device` to keep code size, stack usage, and verification complexity bounded. |

### Recommended Bare-Metal DAQ Pattern
1. **Setup phase (synchronous)**: Mount volume, pre-allocate initial file(s) (or an A/B pair) using the filesystem's synchronous metadata API, and extract their physical `block_extent` tables.
2. **Real-time recording phase (resumable bare-metal async)**: Attach `async_bare_metal_daq_recorder` (and optionally stage the standby file via `stage_next_rotation_file()`). Run the 1 kHz control loop and sensor acquisition on a single thread while calling `recorder.poll()` every tick.
3. **Background rotation / pre-allocation hook**: Poll `take_completed_rotation()` (or `needs_prealloc()` on `async_growing_extent_file`) to commit `i_size`/CRC32 metadata for retired files and pre-allocate/stage the next standby file or clump outside the active DMA window.
4. **Finalization phase (async flush + optional synchronous metadata update)**: Call `recorder.request_sync()`, poll until `recorder.is_idle()`, and record final byte length/metadata on the volume.

### Known Limitations
- `async_extent_file` and `async_growing_extent_file` require sector-aligned offsets and sector-multiple buffer sizes (no unaligned read-modify-write bounce buffer).
- Fixed `async_extent_file` extent spans remain immutable while a transfer is active; dynamic growth uses `bounded_extent_ring<MaxExtents>` / `async_growing_extent_file<MaxExtents>`, where actual filesystem block allocation still runs synchronously outside the active DMA submission.
- `async_bare_metal_daq_recorder` requires `FrameBytes` to be a multiple of the block device's `sector_size`.
