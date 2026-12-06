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

All 10 core static archives (including `libatlas_strict_instantiation_check.a` covering every header-only Strict template) are verified with **0 B static RAM** and **0 dynamic allocation / exception / RTTI symbols** on both x86-64 and ARM Cortex-M0+/M4F/M7/A9.

## 2. Sequential 256 KiB (1 KiB × 256) Throughput (Zero-Latency RAM Disk, `-O3`)

| Backend / Configuration | Write + Sync | Read |
|---|---:|---:|
| LittleFS (direct) | 491.4 µs (508.72 MiB/s) | 159.4 µs (1,568.49 MiB/s) |
| LittleFS + `block_cache<32>` | 763.7 µs (327.36 MiB/s) | 303.0 µs (825.17 MiB/s) |
| FAT16 (direct) | 268.4 µs (931.39 MiB/s) | 34.2 µs (7,313.36 MiB/s) |
| FAT16 + `block_cache<32>` | 476.4 µs (524.80 MiB/s) | 99.9 µs (2,501.28 MiB/s) |
| HFS+ (direct) | 991.8 µs (252.06 MiB/s) | 3,113.4 µs (80.30 MiB/s) |
| HFS+ + `block_cache<32>` | 1,833.2 µs (136.38 MiB/s) | 7,553.5 µs (33.10 MiB/s) |

> **Honest observation:** On a zero-latency RAM disk, adding `block_cache<32>` adds sector-copy and LRU bookkeeping overhead, making sequential RAM throughput 35–55% slower than direct access. `block_cache` is designed for real non-volatile media (SD/eMMC/NOR flash) where physical sector latency dominates CPU copy cost.

## 3. Realistic Simulated SD/Flash Hot-File Workload (150 µs Read / 600 µs Write per Sector)

Workload: 64 repeated 512 B hot-file writes + 256 repeated 512 B reads + final `sync()`.

| Backend / Cache | Physical Sector Reads | Physical Sector Writes | Write Amplification | Simulated Media Time | Speedup |
|---|---:|---:|---:|---:|---:|
| FAT16 (uncached) | 264 | 69 | 1.08× | 81.00 ms | 1.0× |
| FAT16 + `block_cache<32>` | 3 | 4 | 0.06× | **2.85 ms** | **28.4×** |
| LittleFS (uncached) | 327 | 132 | 2.06× | 128.25 ms | 1.0× |
| LittleFS + `block_cache<32>` | 1 | 65 | 1.02× | **39.15 ms** | **3.3×** |

## 4. Standard-Profile `bounded_heap` Fragmentation & Exhaustion (16 KiB Arena)

- Mixed 256 B / 512 B allocation until exhaustion: `alloc_ok=40`, `alloc_exhausted=24` (deterministic `nullptr` with zero corruption).
- Checkerboard deallocation (every other block freed): 256 B reuse `pass`.
- Full deallocation coalescing test: single 15 KiB contiguous allocation `pass`.

## 5. Multi-Threaded Fault-Injected Soak Runner (`atlas_soak`)

Command: `./build/host-debug/tests/acceptance/atlas_soak --seed 0x2026 --threads 4 --ops 500 --fault-every 37`

- `target_ops=2000`, `completed=1772`, `errors_handled=228`, `injected_storage_faults=270`
- `integrity_violations=0`, `leaked_handles=0`, `sync=ok`, `elapsed_ms=83.81`
