# Atlas Engineering Progress

| Workstream | Scope | Status | Evidence |
|---|---|---|---|
| **M0: Provenance & Extraction** | Filtered Git history, zero legacy identifiers, SPDX headers | Done | 80 filtered commits preserved; clean tree |
| **M1: Core, Block, Sim, Partition, SD** | `core`, `block`, `sim`, MBR/GPT (`sgdisk -v`), >4 GiB 64-bit LBA, SD/SPI | Done | `test_atlas_core`, `test_atlas_block`, `test_atlas_sim`, `test_atlas_partition`, `test_atlas_sd` |
| **M2: Filesystems (LittleFS, FAT+VFAT LFN, HFS+/HFSX)** | LittleFS v2.11.2, FAT16/32 + VFAT LFN (`fsck.vfat -n`), HFS+ `truncate()` + 8 restored HFS+ suites | Done | 107/107 HFS+ tests, VFAT LFN `fsck.vfat -n` clean, bidirectional `mkfs.vfat` interop |
| **M3: Cache, VFS, Scheduler & Concurrency** | LRU `block_cache`, hardened VFS `in_flight` lifecycle, case-insensitive sharing, in-flight cancellation & quiescence | Done | 12/12 `test_atlas_vfs` passing under Debug, ASan/UBSan, and TSan |
| **M4: Profiles, Syscalls, FUSE3 & Platform Adapters** | `ATLAS_PROFILE` (`STRICT`/`STANDARD`/`HYBRID`), Newlib syscalls (`arm-none-eabi-g++`), live Linux FUSE3 mount (`std::filesystem` + `std::fstream` + `FILE*` + native Atlas), Zephyr VFS, external C-vtable FS | Done | `test_atlas_adapters` (5/5), live `test_atlas_fuse` (62 ms), ARM M4F `_open_r.._sbrk_r` verified |
| **M5: Fault-Injected Stress, Soak & Fuzzing** | Real fault-injected chaos acceptance, power-cut/cache-exhaustion/removal recovery, CLI `atlas_soak`, 4 Clang 17 `libFuzzer`+ASan+UBSan targets | Done | `test_atlas_acceptance` (3/3), `atlas_soak` (2000 ops / 270 faults / 0 corruption), >9M libFuzzer execs (0 crashes) |
| **M6: Benchmarks, Packaging, Zero-Alloc & CI** | Realistic SD latency & `bounded_heap` benchmarks, installable CMake package (`find_package(atlas)`), instantiated-template zero-alloc check, GCC + Clang + ARM CI, Security Review & Spec Traceability | Done | `atlas_verify_no_alloc` (10/10 archives on x86-64 & ARM), out-of-tree `find_package(atlas)` consumer OK |
