# Atlas Implementation Progress

| Milestone | Scope | Status | Verification |
| :--- | :--- | :--- | :--- |
| **M0** | Inventory (Charon, Iris, Hephaestus, Elysium), ARM `libstdc++`/`newlib` audit, filtered Git history extraction | **Done** | 80 filtered commits preserved; Elysium untouched |
| **M1** | Repo foundation (Nix, CMakePresets, toolchains, no-alloc/footprint scripts, docs/specs) + `atlas::core` | **Done** | 9/9 host Debug+ASan/UBSan tests; ARM M0+/M4F/M7/A9 0 B RAM, 0 alloc |
| **M2** | `atlas::block` (block/raw-flash PAL, partition windows) + `atlas::sim` (RAM/file/sparse/fault/power-cut sim) + `atlas::partition` (MBR/GPT) | **In Progress** | Building `atlas::block`, `atlas::sim`, `atlas::partition` |
| **M3** | Portable SD protocol (`atlas::sd`, native + SPI) + Independent caller-owned FS extraction (`atlas::fat`, `atlas::littlefs`, `atlas::hfsplus`) + interop | Pending | — |
| **M4** | `atlas::cache` (bounded read/write-through/write-back cache, dirty tracking, durability barriers) + `atlas::observability` (zero-alloc telemetry) | Pending | — |
| **M5** | `atlas::vfs` (mounts, handles, file-sharing, fine/coarse concurrency, device removal, timeout/cancellation) + `atlas::scheduler` (optional bounded async/prio/fairness/coalescing) | Pending | — |
| **M6** | Strict native API (`atlas::filesystem` + file I/O) + Standard/Hybrid profile (`POSIX` FD table, newlib/libc hooks, bounded compatibility heap, `std::filesystem` common subset) | Pending | — |
| **M7** | Platform adapters (Bare-metal sync/event, FreeRTOS, ThreadX, Zephyr, Linux/POSIX + optional FUSE, Elysium) + external FS backend seam (FatFs/FileX) | Pending | — |
| **M8** | Fault-injection, multi-client chaos/soak, libFuzzer, bidirectional interop, benchmarks (vs FatFs/LittleFS/FileX), ARM M0+/M4F/M7/A9 footprint, security review | Pending | — |
