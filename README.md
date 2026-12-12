<p align="center">
  <img src="assets/banner.png" alt="Atlas — Modular C++20 Embedded Storage Subsystem" width="100%">
</p>

<p align="center">
  <a href="https://github.com/Mrunmoy/atlas/actions/workflows/ci.yml"><img src="https://github.com/Mrunmoy/atlas/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="https://github.com/Mrunmoy/atlas/releases"><img src="https://img.shields.io/github/v/release/Mrunmoy/atlas?label=release" alt="Release"></a>
  <img src="https://img.shields.io/badge/C%2B%2B-20-blue" alt="C++20">
  <img src="https://img.shields.io/badge/heap%20alloc-0%20bytes-brightgreen" alt="Zero Heap Alloc">
  <img src="https://img.shields.io/badge/static%20RAM-0%20bytes-brightgreen" alt="Static RAM">
  <img src="https://img.shields.io/badge/sanitizers-ASan%20%2B%20UBSan%20%2B%20TSan-brightgreen" alt="Sanitizers">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-green" alt="License: MIT"></a>
</p>

Modular, OS-independent C++20 embedded storage subsystem for bare-metal microcontrollers, RTOS targets, and Linux systems.

## Highlights

- **Zero dynamic allocation & zero hidden globals in Strict core:** Core static archives compile with `-fno-exceptions -fno-rtti` and are verified automatically via ELF symbol inspection (`tools/check_no_alloc.py`) across x86-64, ARM Cortex-M0+/M4F/M7/A9, and AArch64.
- **Six native filesystems:** FAT16/32/VFAT (`atlas::fat`), Microsoft exFAT (`atlas::exfat`), LittleFS (`atlas::littlefs`), journaled HFS+/HFSX (`atlas::hfsplus`), and ext2/ext4 with bounded JBD2 write transactions and crash recovery (`atlas::ext`).
- **Three portable storage protocols:** SD/SPI-SD (`atlas::sd`), JEDEC JESD84-B51 MMC/eMMC (`atlas::mmc`), and NVMe Base Spec 2.0 (`atlas::nvme`), decoupled from hardware controllers via injected transport interfaces.
- **Concurrent VFS, page cache, and resumable bare-metal async I/O:** Per-volume locking (`atlas::vfs`), optional zero-alloc VFS file-data page cache (`vfs_page_cache`) for same-volume stall isolation, bounded priority/deadline `request_scheduler`, and stackless `async_block_device` / `async_extent_file` / `async_bare_metal_daq_recorder` for zero-drop continuous acquisition across prolonged storage stalls.
- **One engine, three CMake deployment profiles (`ATLAS_PROFILE`):**
  - `STRICT`: Zero heap, freestanding C++20 `atlas::filesystem` + RAII handles.
  - `STANDARD`: POSIX descriptor table (`atlas::posix::fd_table`), bounded compatibility heap (`atlas::compat::bounded_heap`), and standard C/C++ integration where supported.
  - `HYBRID`: Strict and POSIX/Standard APIs sharing the same mounted volumes, caches, and locks.

## Quick Start

```bash
./tools/build.sh                  # host-debug, host-sanitizers, release, examples, package-consumer, ARM
./tools/build.sh debug            # Strict Debug + zero-alloc check + full unit/interop suite
./tools/build.sh sanitizers       # ASan + UBSan suite
./tools/build.sh tsan             # ThreadSanitizer concurrency suite
./tools/build.sh clang            # Clang (Standard profile) + live fsck interop
./tools/build.sh examples         # Build and run all host-runnable user examples
./tools/build.sh package-consumer # Install Atlas and verify standalone find_package(atlas REQUIRED)
./tools/build.sh arm              # Cross-compile ARM Cortex-M0+/M4F/M7/A9 + zero-alloc + footprint
./tools/build.sh aarch64          # Cross-compile Linux aarch64 + zero-alloc
./tools/build.sh format           # clang-format + static hygiene check
```

### Consuming an Installed Package

```cmake
find_package(atlas REQUIRED)
target_link_libraries(my_app PRIVATE atlas::vfs atlas::ext atlas::exfat atlas::sim)
```

See [examples/README.md](examples/README.md) for the complete example catalog and validation matrix.

### Packaging & Releases

```bash
./tools/release.sh next-version        # Print the next tag (the CMake project version when no tag exists)
./tools/release.sh package v0.2.0      # Build & verify source + multi-arch tarballs + SHA256SUMS.txt in dist/
./tools/release.sh source HEAD         # Generate deterministic commit-pinned source archives
./tools/release.sh trigger v0.2.0      # Dispatch GitHub Release workflow on main (requires passing CI)
```

## Documentation

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — Layered architecture and durability/concurrency contracts
- [docs/CAPABILITY_MATRIX.md](docs/CAPABILITY_MATRIX.md) — Component-level verification status and honest limitations
- [docs/SHARED_INTERFACES.md](docs/SHARED_INTERFACES.md) — Shared contracts across block, filesystem, VFS, and scheduler layers
- [docs/VFS_PAGE_CACHE_DESIGN.md](docs/VFS_PAGE_CACHE_DESIGN.md) — Optional VFS file-data page cache and stall isolation
- [docs/ASYNC_BARE_METAL.md](docs/ASYNC_BARE_METAL.md) — Resumable bare-metal async extent files and DAQ recording
- [docs/PLATFORM_INTEGRATIONS.md](docs/PLATFORM_INTEGRATIONS.md) — Bare-metal, FreeRTOS, ThreadX, Zephyr, Linux/POSIX, and cross-compilation
- [docs/REMOTE_VALIDATION.md](docs/REMOTE_VALIDATION.md) — Reusable remote ARM endurance validation workflow
- [docs/PERFORMANCE_REPORT.md](docs/PERFORMANCE_REPORT.md) — Throughput, caller-owned RAM budgets, and ARM footprint tables
- [docs/KNOWN_LIMITATIONS.md](docs/KNOWN_LIMITATIONS.md) — Explicit scope boundaries and remaining limitations
- [docs/QUALIFICATION_H743_8H.md](docs/QUALIFICATION_H743_8H.md) — Accepted STM32H743 eight-hour acquisition record
- [examples/README.md](examples/README.md) — Compilable user examples and validation tiers
