# Atlas Implementation Progress

| Milestone | Scope | Status | Verification |
| :--- | :--- | :--- | :--- |
| **M0** | Inventory (Charon, Iris, Hephaestus, Elysium), ARM `libstdc++`/`newlib` audit, filtered Git history extraction | **Done** | 80 filtered commits preserved; Elysium untouched |
| **M1** | Repo foundation (Nix, CMakePresets, toolchains, no-alloc/footprint scripts, docs/specs) + `atlas::core` | **Done** | 9/9 host Debug+ASan/UBSan tests; ARM M0+/M4F/M7/A9 0 B RAM, 0 alloc |
| **M2** | `atlas::block` (block/raw-flash PAL, partition windows) + `atlas::sim` (RAM/file/sparse/fault/power-cut sim) + `atlas::partition` (MBR/GPT) | **Done** | 18/18 Debug+ASan/UBSan tests + `sgdisk -v` interop; ARM 4,003 B Flash, 0 B RAM |
| **M3** | Portable SD protocol (`atlas::sd`, native + SPI) + Independent caller-owned FS extraction (`atlas::fat`, `atlas::littlefs`, `atlas::hfsplus`) + interop | **Done** | 31/31 Debug+ASan/UBSan tests, Linux `mkfs.vfat`/`fsck.vfat`, HFS+/HFSX `fsck`, 0 B static RAM, 0 alloc across 9 ARM archives |
| **M4** | `atlas::cache` (bounded read/write-through/write-back cache, dirty tracking, durability barriers) + `atlas::observability` (zero-alloc telemetry) | **Done** | 34/34 Debug+ASan/UBSan tests; write-coalescing, strict backpressure, indeterminate-write recovery |
| **M5** | `atlas::vfs` (mounts, handles, file-sharing, fine/coarse concurrency, device removal, timeout/cancellation) + `atlas::scheduler` (optional bounded async/prio/fairness/coalescing) | **Done** | 37/37 Debug+ASan/UBSan tests + 0-race TSan multi-thread test |
| **M6** | Strict native API (`atlas::filesystem` + file I/O) + Standard/Hybrid profile (`POSIX` FD table, newlib/libc hooks, bounded compatibility heap, `std::filesystem` common subset) | **Done** | 40/40 Debug+ASan/UBSan tests; dual-compiled `std::filesystem` ↔ `atlas::filesystem`, Hybrid Strict+POSIX coexistence |
| **M7** | Platform adapters (Bare-metal sync/event, FreeRTOS, ThreadX, Zephyr, Linux/POSIX + optional FUSE, Elysium) + external FS backend seam (FatFs/FileX) | **Done** | 42/42 Debug+ASan/UBSan tests; POSIX worker, C-callback bridge, FreeRTOS/ThreadX/Zephyr/Bare-Metal headers |
| **M8** | Fault-injection, multi-client chaos/soak, libFuzzer, bidirectional interop, benchmarks (vs FatFs/LittleFS/FileX), ARM M0+/M4F/M7/A9 footprint, security review | **Done** | 44/44 Debug+ASan/UBSan tests, TSan 0-race, `-O3` benchmarks, ARM M0+/M4F/M7/A9 0 B RAM & 0 alloc verified |
