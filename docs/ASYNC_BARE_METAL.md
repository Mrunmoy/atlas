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

### 2. `async_bare_metal_daq_recorder<MaxFrames, FrameBytes>`
- **Zero-copy producer leases**:
  1. `acquire_frame_lease(lease)` reserves the next ring slot and returns a `std::span<uint8_t>` directly inside the recorder's static DMA-aligned (`alignas(64)`) ring buffer.
  2. The sensor/ISR producer writes samples directly into `lease.data` (zero copies).
  3. `commit_frame_lease(lease)` publishes the frame for DMA draining.
- **Stall absorption via contiguous batching**: When media stalls (e.g., 2.5-second SD/eMMC garbage-collection or wear-leveling pause), committed frames accumulate safely in the ring while `poll()` returns `async_status::pending` immediately on every superloop tick. In-flight slots are never overwritten until `async_extent_file::poll()` reports `completed`. Once the stall clears, `poll()` drains contiguous runs of committed frames in large multi-sector DMA batches.
- **Deterministic backpressure**: If the ring is undersized for the sustained rate × stall duration, `acquire_frame_lease()` returns `core::error::queue_full` and increments `stats().dropped_frames` without corrupting in-flight DMA buffers.

## Honest Distinction: Extent-Mapped Async Data Path vs. Synchronous Metadata Ops

Atlas draws a clear, honest boundary between **data-path async I/O** and **filesystem metadata operations**:

| Operation Class | Execution Model | Why |
|---|---|---|
| **Extent-mapped file read/write/sync** (`async_extent_file`) | **Genuinely resumable single-threaded bare-metal async** (`async_block_device` + `poll()`) | Fixed extent table requires no dynamic block allocation or tree locks; every DMA burst and flush yields immediately. |
| **Continuous DAQ streaming** (`async_bare_metal_daq_recorder`) | **Genuinely resumable single-threaded bare-metal async** | Zero-copy ring buffer + `async_extent_file` absorbs multi-second media stalls on a single CPU thread with zero RTOS/mutexes. |
| **Filesystem metadata ops** (FAT cluster chain growth, ext4 extent-tree/JBD2 commits, HFS+ B-tree lookup, LittleFS CTZ metadata commits, VFS `open`/`unlink`/`rename`) | **Synchronous** (`atlas::block::block_device`) | Metadata tree traversal, journaling, and directory mutations are implemented as synchronous state routines over `block_device` to keep code size, stack usage, and verification complexity bounded. |

### Recommended Bare-Metal DAQ Pattern
1. **Setup phase (synchronous)**: Mount volume, pre-allocate fixed-size recording file(s) using the filesystem's synchronous metadata API, and extract the physical `block_extent` table.
2. **Real-time recording phase (resumable bare-metal async)**: Attach `async_bare_metal_daq_recorder` to the `async_block_device` and extent table. Run the 1 kHz control loop and sensor acquisition on a single thread while calling `recorder.poll()` every tick.
3. **Finalization phase (async flush + optional synchronous metadata update)**: Call `recorder.request_sync()`, poll until `recorder.is_idle()`, and optionally record final byte length/metadata on the volume.

### Known Limitations
- `async_extent_file` requires sector-aligned offsets and sector-multiple buffer sizes (no unaligned read-modify-write bounce buffer).
- Extent maps are immutable while a transfer is active; dynamic file growth requires synchronous metadata allocation outside the active DMA window.
- `async_bare_metal_daq_recorder` requires `FrameBytes` to be a multiple of the block device's `sector_size`.
