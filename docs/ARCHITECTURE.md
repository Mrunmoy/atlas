# Atlas Architecture & Core Contracts

## Layered Architecture

```mermaid
flowchart TD
    apps["Applications (Strict C++20 / Standard std::filesystem + POSIX / Hybrid)"]
    adapters["Optional Platform Adapters (Bare-Metal, FreeRTOS, ThreadX, Zephyr, Linux/POSIX, FUSE, Elysium)"]
    api["Application APIs (atlas::filesystem, atlas::io, atlas::posix, atlas::compat)"]
    vfs["VFS, Mount Manager, Handle Pool, File-Sharing & Concurrency Coordinator (atlas::vfs)"]
    sched["Optional Request Scheduler & Async Executor (atlas::scheduler)"]
    fs["Independent Caller-Owned Filesystems (atlas::fat, atlas::hfsplus, atlas::littlefs, external backend seam)"]
    cache["Bounded Block Cache & Durability Barriers (atlas::cache)"]
    part["Partition Manager — MBR & GPT (atlas::partition)"]
    block["Block & Raw-Flash PAL + Device Manager (atlas::block)"]
    proto["Portable Storage Protocols — SD Native & SPI (atlas::sd)"]
    sim["Hardware-Free Simulation & Fault Injection (atlas::sim)"]
    obs["Zero-Alloc Storage Observability (atlas::observability)"]
    core["Core Utilities & Error Contracts (atlas::core)"]

    apps --> api --> vfs
    vfs --> sched
    vfs --> fs --> cache --> part --> block
    block --> proto
    block --> sim
    vfs -.-> obs
    cache -.-> obs
    sched -.-> obs
    block -.-> obs
    adapters -.-> vfs
    vfs --> core
    block --> core
```

## Key Architectural Contracts

1. **Zero Heap & Zero Hidden Globals in Core:** All core libraries (`atlas::core`, `atlas::block`, `atlas::partition`, `atlas::sd`, `atlas::fat`, `atlas::littlefs`, `atlas::hfsplus`, `atlas::cache`, `atlas::observability`, `atlas::vfs`, `atlas::scheduler`, `atlas::filesystem`) compile with `-fno-exceptions -fno-rtti` and are verified by `tools/check_no_alloc.py` across x86-64 and ARM targets.
2. **Caller-Owned Instances:** Every volume, cache, scheduler, VFS instance, and SD card state is caller-owned. Multiple volumes and independent physical devices can coexist and progress independently.
3. **Timeout vs. Cancellation & Buffer Ownership:**
   - Caller timeout means the caller stops waiting; it does **not** magically abort an in-flight hardware DMA transfer.
   - Zero-copy caller buffers must remain pinned until completion or explicit quiesce; detachable/cancellable async operations use Atlas-owned bounce/cache buffers so a timed-out caller never causes use-after-free.
4. **Honest Durability Semantics:**
   - `accepted`: request queued into scheduler/cache.
   - `completed`: write committed to cache/buffer (may still be volatile if write-back).
   - `durable`: dirty buffers flushed and underlying `block_device::sync()` barrier succeeded.
5. **Honest Concurrency Capability:**
   - Each filesystem backend declares its `concurrency_mode` (`volume_serialized` e.g. LittleFS, or `fine_grained_data` where independent cached reads/preallocated data I/O can overlap).
   - Independent devices never serialize against a global lock.
6. **Three Deployment Profiles on One Engine:**
   - `STRICT`: allocation-free core + `atlas::filesystem` + bounded pools.
   - `STANDARD`: POSIX/libc/C++ runtime integration (`std::filesystem` where supported by platform runtime, measured bounded compatibility heap).
   - `HYBRID`: both APIs sharing the exact same mounted volumes, caches, and locks.
