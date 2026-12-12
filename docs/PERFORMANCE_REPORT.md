# Atlas Performance & Footprint Report

All measurements below were collected on this machine (`x86_64` Linux, GCC 11.4.0 `-O3` for host benchmarks; `arm-none-eabi-g++ 12.3.1` `-Os` for ARM Cortex-M4F).

## 1. Caller-Owned Instance Memory (`sizeof`, host x86-64)

| Type | `sizeof` (bytes) | Static `.bss`/`.data` |
|---|---:|---:|
| `atlas::littlefs::littlefs_volume` | 7,368 B | 0 B |
| `atlas::fat::fat_volume` | 2,088 B | 0 B |
| `atlas::hfsplus::hfsplus_arena` | 117,632 B | 0 B |
| `atlas::hfsplus::hfs_plus_volume` | 57,056 B | 0 B |
| `atlas::cache::block_cache<16>` | 8,784 B | 0 B |
| `atlas::vfs::vfs_instance<4,16,8>` | 6,328 B | 0 B |
| `atlas::compat::bounded_heap` | 56 B | 0 B |

All 10 core static archives (including `libatlas_strict_instantiation_check.a` covering every header-only Strict template) are verified with **0 B static RAM** and **0 dynamic allocation / exception / RTTI symbols** on `x86_64`, ARM Cortex-M0+/M4F/M7/A9, and **AArch64** (`aarch64-unknown-linux-gnu-g++ 13.2.0`).

## 2. Sequential 256 KiB (1 KiB × 256) Throughput (Zero-Latency RAM Disk, `-O3`)

| Backend / Configuration | Write + Sync | Read |
|---|---:|---:|
| LittleFS (direct) | 491.4 µs (508.72 MiB/s) | 159.4 µs (1,568.49 MiB/s) |
| LittleFS + `block_cache<32>` | 763.7 µs (327.36 MiB/s) | 303.0 µs (825.17 MiB/s) |
| FAT16 (direct) | 268.4 µs (931.39 MiB/s) | 34.2 µs (7,313.36 MiB/s) |
| FAT16 + `block_cache<32>` | 476.4 µs (524.80 MiB/s) | 99.9 µs (2,501.28 MiB/s) |
| HFS+ (direct) | 991.8 µs (252.06 MiB/s) | 3,113.4 µs (80.30 MiB/s) |
| HFS+ + `block_cache<32>` | 1,833.2 µs (136.38 MiB/s) | 7,553.5 µs (33.10 MiB/s) |

> **Honest observation:** On a zero-latency RAM disk, adding `block_cache<32>` adds sector-copy and LRU bookkeeping overhead, making sequential RAM throughput 36–66% slower than direct access. `block_cache` is designed for real non-volatile media (SD/eMMC/NOR flash) where physical sector latency dominates CPU copy cost.

## 3. Realistic Simulated SD/Flash Hot-File Workload (150 µs Read / 600 µs Write per Sector)

Workload: 64 repeated 512 B hot-file writes + 256 repeated 512 B reads + final `sync()`.

| Backend / Cache | Physical Sector Reads | Physical Sector Writes | Write Amplification | Simulated Media Time | Speedup |
|---|---:|---:|---:|---:|---:|
| FAT16 (uncached) | 264 | 69 | 1.08× | 81.00 ms | 1.0× |
| FAT16 + `block_cache<32>` | 3 | 4 | 0.06× | **2.85 ms** | **28.4×** |
| LittleFS (uncached) | 327 | 132 | 2.06× | 128.25 ms | 1.0× |
| LittleFS + `block_cache<32>` | 1 | 65 | 1.02× | **39.15 ms** | **3.3×** |

## 4. Independent Head-to-Head Benchmarks (FatFs R0.16, Eclipse FileX v6.5.2, Upstream LittleFS)

Reproducible via `-DATLAS_BUILD_INTEGRATIONS=ON` (`integrations/fatfs/test_fatfs_bench.cpp` and `integrations/filex/test_filex_bench.cpp`, `-O3`).
Workload: **32 files × 4 KiB write + explicit per-file `sync()`/`f_sync()`/`fx_media_flush()`/`lfs_file_sync()` + close + full 4 KiB readback + final volume sync** (128 KiB logical write payload) over a metered SD-card simulator (250 µs/read-op, 800 µs/write-op, 1,200 µs/sync-op).

| Filesystem | Host Wall Time | Simulated SD Time | Read Sectors | Write Sectors | Sync Ops | Write Amp |
|---|---:|---:|---:|---:|---:|---:|
| **Eclipse FileX v6.5.2** (4 KiB cache) | 0.23 ms | **126.10 ms** | 258 | 320 | 34 | **1.25×** |
| **ChaN FatFs R0.16** (direct) | 0.08 ms | **302.80 ms** | 464 | 352 | 33 | **1.38×** |
| **`atlas::fat` + `block_cache<32>` (WB)** | 0.41 ms | **325.00 ms** | 4 | 354 | 34 | **1.38×** |
| **`atlas::fat` (direct, uncached)** | 0.25 ms | 1,629.70 ms | 2,162 | 1,312 | 33 | 5.12× |
| **`atlas::littlefs` (direct)** | 8.62 ms | **1,037.45 ms** | 1,409 | 708 | 99 | 2.77× |
| **Upstream LittleFS C API (direct)** | 7.95 ms | 1,856.00 ms | 6,136 | 327 | 97 | 1.28× |

> **Honest performance findings:**
> 1. **`atlas::fat` without cache loses badly to FatFs and FileX** (`5.12×` write amplification, `1,629.70 ms` simulated SD time) because `atlas::fat` issues unbuffered single-sector FAT and directory updates directly to `block_device`.
> 2. **Pairing `atlas::fat` with `block_cache<32>` (write-back)** eliminates that penalty: write amplification drops from `5.12×` to **`1.38×`** (354 vs. FatFs's 352 sectors), reads drop to 4 sectors, and simulated SD time (`325.00 ms`) comes within **7.3%** of ChaN FatFs R0.16 (`302.80 ms`) at identical durability. The later in-volume FAT and partial-sector caches are a separate path. On the accepted H743 SD campaign the device wrote `5,043,579` KiB for `3,067,824 × 1,640` bytes of payload (`4,913,311.875` KiB), a ratio of `1.0265×`. That ratio is payload versus physical write bytes. It is not the simulated FatFs comparison above.
> 3. **Eclipse FileX v6.5.2 (`126.10 ms`)** outperforms both FatFs and `atlas::fat + block_cache<32>` on this workload because FileX issues contiguous multi-sector cluster writes in single `FX_DRIVER_WRITE` calls (paying one 800 µs media latency per 4 KiB cluster rather than per 512 B sector). Adding multi-sector write coalescing to `block_cache::sync()` is a clear future optimization.
> 4. **`atlas::littlefs` vs. Upstream LittleFS C API:** Host CPU time is `8.62 ms` vs. `7.95 ms`; note the two configurations differ in default block/cache geometry (`1,409` vs. `6,136` read sectors; `2.77×` vs. `1.28×` write amplification).

## 5. Standard-Profile Runtime Allocation & Embedded ARM QEMU Footprint

### Host C++ Standard-Library `bounded_heap` Profiler (`test_atlas_std_alloc_profile`)
Global `operator new` / `operator delete` routed through a 256 KiB `atlas::compat::bounded_heap` (`262,112 B` usable) during host `libstdc++` `std::filesystem::create_directories`, `std::ofstream` (16 KiB), `std::filesystem::file_size`, `std::ifstream` (16 KiB), and `std::filesystem::recursive_directory_iterator` against `/tmp` (note: measures C++ `operator new` allocations; glibc internal `malloc` calls are separate; for live `libstdc++` + Newlib allocations against an actual Atlas volume, see the ARM QEMU measurements below):

- **Phase 1 (C++ `operator new` under `libstdc++` I/O):** `peak_live_bytes = 25,056 B`, `total_allocs / frees = 78 / 78`, `after_scope_live_bytes = 0 B` (zero leaks).
- **Phase 2 (Checkerboard Fragmentation & Coalescing):** `mid_churn_used = 72,704 B`, `fragmented_used = 66,560 B`, 64 KiB contiguous allocation `yes`, post-free coalesced `used = 0 B`.
- **Phase 3 (Exhaustion & `std::bad_alloc` Recovery):** Exhausted cleanly at `254,720 B` (97.2% utilization), `caught_std_bad_alloc = yes`, `failed_alloc_count = 1`, post-recovery `used = 0 B`, 128 KiB post-recovery contiguous allocation `yes`.

### Bare-Metal ARM Cortex-M4F QEMU Hybrid Firmware (`examples/qemu_arm_hybrid`)
Built with `arm-none-eabi-g++ 12.3.1` (`-Os -mcpu=cortex-m4 -mfloat-abi=hard`) and executed on `qemu-system-arm -M mps2-an386`:

- **ELF size:** `.text = 403,756 B` (includes `libstdc++` `<fstream>` + `<filesystem>`), `.data = 8,552 B`, `.bss = 179,488 B` (includes **32 KiB** RAM disk + **128 KiB** bounded `_sbrk_r` arena).
- **Measured `_sbrk_r` heap:** `6,016 B` during `__libc_init_array()` CRT startup; **0 additional `_sbrk_r` bytes** during Newlib `FILE*`, `std::ofstream`/`std::ifstream`, and `std::filesystem` (`exists`/`file_size`/`create_directory`) on the shared LittleFS volume (`peak = 6,016 B`).

## 6. Fault-Injected Stress & Extended Soak Runs (`atlas_soak`)

- **Short CI Regression (`--seed 0x2026 --threads 4 --ops 500 --fault-every 37`):** `completed=1772`, `errors_handled=228`, `injected_storage_faults=270`, `integrity_violations=0`, `leaked_handles=0`, `sync=ok`, `elapsed_ms=83.81`.
- **Single Continuous 30-Minute Extended Soak (`DURATION_SECONDS=1800`, Release `-O3`, 4 threads, `--fault-every 53`, LittleFS fault-injected + FAT concurrent un-faulted, `build/soak_20261207_002148.log`):**
  - `completed=162,777,601`, `errors_handled=7,299,581`, `injected_storage_faults=7,830,184`, `integrity_violations=0`, `leaked_handles=0`, `elapsed_ms=1,800,158.35` (30.00 min), `sync=ok` (exit code 0).
- **3-Filesystem Endurance Soak including Journaled HFS+ (`--seed 0x2026 --threads 6 --fault-every 53 --duration-seconds 60`, Release `-O3`, LittleFS fault-injected + FAT16 + journaled HFS+ concurrent):**
  - `completed=4,119,883`, `errors_handled=169,022`, `injected_storage_faults=182,621`, `integrity_violations=0`, `hfs_fsck_errs=0`, `leaked_handles=0`, `elapsed_ms=60,016.62`, `sync=ok` (exit code 0).
- **Overnight Soak Runner:** `tools/run_overnight_soak.sh` defaults to 8 hours (`28800 s`, now exercising LittleFS + FAT16 + journaled HFS+ with post-soak `hfs_plus_volume::check()`).
