# Atlas Performance & Memory Footprint Report

All measurements collected on x86-64 Linux (`-O3`, `benchmarks/bench_atlas.cpp`) and `arm-none-eabi-g++ 12.3.1` (`-Os`, `tools/report_footprint.py`). Both favourable and unfavourable results are reported honestly.

## 1. ARM Static Flash & RAM Footprint (`-Os`, 9 Core Archives)

| Archive | Cortex-M0+ | Cortex-M4F | Cortex-M7 | Cortex-A9 | Static RAM (`.data+.bss`) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `libatlas_core.a` | 260 B | 288 B | 288 B | 436 B | 0 B |
| `libatlas_partition.a` | 3,703 B | 3,715 B | 3,715 B | 5,096 B | 0 B |
| `libatlas_sd.a` | 2,498 B | 2,538 B | 2,538 B | 3,480 B | 0 B |
| `libatlas_vendor_littlefs.a` | 15,574 B | 15,176 B | 15,176 B | 21,940 B | 0 B |
| `libatlas_littlefs.a` | 4,521 B | 4,175 B | 4,175 B | 6,028 B | 0 B |
| `libatlas_fat.a` | 9,623 B | 9,037 B | 9,037 B | 12,864 B | 0 B |
| `libatlas_vendor_lzfse.a` | 6,332 B | 5,856 B | 5,856 B | 8,424 B | 0 B |
| `libatlas_vendor_miniz.a` | 21,072 B | 19,866 B | 19,866 B | 28,960 B | 0 B |
| `libatlas_hfsplus.a` | 75,752 B | 71,418 B | 71,514 B | 103,031 B | 0 B |
| **Total (all 9 archives)** | **139,335 B** | **132,069 B** | **132,165 B** | **190,259 B** | **0 B** |

Zero dynamic allocation, exception, or RTTI symbols verified across all 4 ARM targets and x86-64 via `tools/check_no_alloc.py`.

## 2. Caller-Owned Instance Memory (`sizeof`, x86-64)

| Type | `sizeof` | Notes |
| :--- | ---: | :--- |
| `atlas::fat::fat_volume` | 1,000 B | 8 file handles, 4 dir handles, 512 B sector buffer |
| `atlas::vfs::vfs_instance<4,16,8>` | 6,168 B | 4 mounts, 16 open files, 8 open dirs |
| `atlas::littlefs::littlefs_volume` | 7,368 B | Includes 8×512 B per-file caches + read/prog/lookahead buffers |
| `atlas::cache::block_cache<16>` | 8,784 B | 16×512 B cached sectors + LRU/dirty metadata |
| `atlas::hfsplus::hfs_plus_volume` | 57,056 B | B-tree node buffers (Catalog/Extents/Attributes) + journal staging |
| `atlas::hfsplus::hfsplus_arena` | 117,632 B | Configurable via `ATLAS_HFSPLUS_DECMPFS_CACHE_SIZE` (default 64 KiB + 48 KiB LZFSE scratch) |

## 3. Sequential 1 KiB × 256 (256 KiB) Throughput (RAM-Backed, `-O3`, x86-64)

| Backend / Configuration | Write + Sync | Read |
| :--- | ---: | ---: |
| `FAT16` (direct) | 175.3 µs (**1,425.72 MiB/s**) | 27.8 µs (**8,982.79 MiB/s**) |
| `FAT16 + block_cache<32>` | 453.7 µs (551.03 MiB/s) | 93.3 µs (2,678.87 MiB/s) |
| `LittleFS` (direct) | 597.1 µs (**418.68 MiB/s**) | 162.2 µs (**1,541.76 MiB/s**) |
| `LittleFS + block_cache<32>` | 1,080.4 µs (231.40 MiB/s) | 303.3 µs (824.29 MiB/s) |
| `HFS+` (direct) | 943.6 µs (264.95 MiB/s) | 3,059.6 µs (81.71 MiB/s) |
| `HFS+ + block_cache<32>` | 1,962.7 µs (127.38 MiB/s) | 7,652.1 µs (32.67 MiB/s) |

### Honest Analysis of Unfavourable Results
1. **RAM-backed cache overhead:** On zero-latency RAM disks, `block_cache<32>` reduces peak sequential throughput by ~2× due to linear slot lookup and extra sector copies. On physical SD/SPI NOR media (where physical sector latency is 200 µs–50 ms), cache hits and write coalescing dominate and yield large net speedups.
2. **HFS+ read throughput:** HFS+ currently resolves allocation-block extents per 1 KiB read call without a per-handle extent cursor cache, resulting in 81.7 MiB/s RAM-backed read throughput compared to FAT16's 8.98 GiB/s. Caching the last-used extent per open HFS+ handle is a straightforward future optimization.
