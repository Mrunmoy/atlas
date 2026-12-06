# atlas

![C++20](https://img.shields.io/badge/C%2B%2B-20-blue)
![Zero Heap Alloc](https://img.shields.io/badge/heap%20alloc-0%20bytes-brightgreen)
![Static RAM](https://img.shields.io/badge/static%20RAM-0%20bytes-brightgreen)
![ARM Cortex-M4F Flash](https://img.shields.io/badge/ARM%20Cortex--M4F%20Flash-129.0%20KiB-informational)
![Sanitizers](https://img.shields.io/badge/sanitizers-ASan%20%2B%20UBSan%20%2B%20TSan-brightgreen)
![License: MIT](https://img.shields.io/badge/license-MIT-green)

Modular, OS-independent modern C++20 embedded storage subsystem providing a Linux-like concurrent filesystem experience for bare-metal microcontrollers, RTOS targets, and Linux host simulation.

## Design Pillars

- **Zero dynamic allocation & zero hidden globals in core:** All 9 core static libraries (`core`, `partition`, `sd`, `fat`, `littlefs`, `hfsplus` + vendor `littlefs`/`lzfse`/`miniz`) compile with `-fno-exceptions -fno-rtti` and are verified automatically via ELF symbol inspection (`tools/check_no_alloc.py`) and `size` (`0 B` `.data + .bss`) across x86-64 and ARM Cortex-M0+/M4F/M7/A9.
- **Independently consumable modules:** Use `atlas::block`, `atlas::partition`, `atlas::sd`, `atlas::cache`, `atlas::observability`, or `atlas::sim` standalone without adopting Atlas's filesystems or VFS.
- **Transparent concurrent multi-client access:** Caller-owned `atlas::vfs::vfs_instance` with per-volume locking (no global I/O serialization across independent devices), generational handles, explicit file-sharing policies (`share_mode`), safe unmount/surprise-removal handling, and optional bounded `atlas::scheduler::request_scheduler`.
- **One engine, three CMake deployment profiles (`ATLAS_PROFILE`):**
  - `STRICT`: Zero heap, freestanding C++20 `atlas::filesystem` + RAII `atlas::filesystem::file`.
  - `STANDARD`: POSIX descriptor table (`atlas::posix::fd_table`), optional caller-supplied bounded compatibility heap (`atlas::compat::bounded_heap`), and `std::filesystem` integration where supported by the platform runtime.
  - `HYBRID`: Strict and POSIX/Standard APIs sharing the exact same mounted volumes, caches, and locks.

## Architecture Overview

```mermaid
flowchart TD
    apps["Applications (Strict C++20 / POSIX / Standard / Hybrid)"]
    api["APIs (atlas::filesystem, atlas::posix::fd_table, atlas::compat::bounded_heap)"]
    vfs["VFS, Mounts, Handles, File-Sharing & Per-Volume Concurrency (atlas::vfs)"]
    sched["Optional Bounded Priority/Deadline Request Scheduler (atlas::scheduler)"]
    fs["Caller-Owned Filesystems (atlas::fat, atlas::littlefs, atlas::hfsplus)"]
    cache["Bounded LRU Block Cache & Durability Barriers (atlas::cache)"]
    part["MBR & UEFI GPT Partitioning (atlas::partition)"]
    block["64-bit Block & Raw-Flash PAL + Device Manager (atlas::block)"]
    proto["Portable SD Native & SPI Protocols (atlas::sd)"]
    sim["RAM, Sparse File, NOR Flash & Fault/Power-Cut Simulators (atlas::sim)"]
    obs["Zero-Alloc Telemetry & Latency Histograms (atlas::observability)"]
    core["Core Utilities & CRC Primitives (atlas::core)"]

    apps --> api --> vfs
    vfs --> sched
    vfs --> fs --> cache --> part --> block
    block --> proto
    block --> sim
    vfs -.-> obs
    cache -.-> obs
    sched -.-> obs
    block -.-> obs
    vfs --> core
    block --> core
```

## Measured Footprint & Performance Snapshot

Full measurements, methodology, and honest trade-offs live in **[docs/PERFORMANCE_REPORT.md](docs/PERFORMANCE_REPORT.md)** and **[docs/KNOWN_LIMITATIONS.md](docs/KNOWN_LIMITATIONS.md)**.

| Target (`-Os`, all 9 core archives) | Total Flash (`.text+.data`) | Static RAM (`.data+.bss`) | Dynamic Alloc / RTTI / Exceptions |
| :--- | ---: | ---: | :---: |
| **ARM Cortex-M0+** | **139,335 B (136.1 KiB)** | **0 B** | **0 symbols** |
| **ARM Cortex-M4F** | **132,069 B (129.0 KiB)** | **0 B** | **0 symbols** |
| **ARM Cortex-M7** | **132,165 B (129.1 KiB)** | **0 B** | **0 symbols** |
| **ARM Cortex-A9** | **190,259 B (185.8 KiB)** | **0 B** | **0 symbols** |

## Quick Start

Enter the reproducible Nix dev shell (provides `gcc-arm-embedded`, `cmake`, `ninja`, `clang`, `clang-tools`, `gdb`, `python3`, `dosfstools`, `gptfdisk`, `fuse3`):

```bash
nix develop
```

Build and run all tests (Debug and ASan + UBSan):

```bash
cmake --preset host-debug && cmake --build --preset host-debug && ctest --preset host-debug --output-on-failure
cmake --preset host-sanitizers && cmake --build --preset host-sanitizers && ctest --preset host-sanitizers --output-on-failure
```

Or use the convenience scripts for local verification, examples, benchmarks, and releases:

```bash
./tools/build.sh                  # host-debug, host-sanitizers, ARM Cortex-M0+/M4F/M7/A9
./tools/build.sh arm              # cross-compile all ARM targets + no-alloc + footprint tables
./tools/build.sh examples         # build & run all examples
./tools/build.sh benchmarks       # build & run -O3 throughput & sizeof RAM benchmarks
./tools/build.sh format           # clang-format + static hygiene check
./tools/release.sh next-version   # compute next SemVer tag
./tools/release.sh package        # build & package multi-arch release tarballs + SHA256SUMS.txt into dist/
./tools/release.sh trigger        # trigger a GitHub Release on main (auto-bumps patch SemVer)
```

## Documentation

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — Layered architecture and durability/concurrency/cancellation contracts
- [docs/PERFORMANCE_REPORT.md](docs/PERFORMANCE_REPORT.md) — `-O3` throughput, caller-owned `sizeof` RAM budgets, and ARM footprint tables
- [docs/PLATFORM_INTEGRATION.md](docs/PLATFORM_INTEGRATION.md) — Bare-metal, FreeRTOS, ThreadX, Zephyr, Linux/POSIX, Elysium, and `arm-none-eabi` runtime findings
- [docs/SPEC_MANIFEST.md](docs/SPEC_MANIFEST.md) — Authoritative specifications (`FATGEN103`, `TN1150`, `UEFI-GPT`, `SD-PHYS`, `LFS-SPEC`, `POSIX-2017`, `CXX20-FS`)
- [docs/PROVENANCE.md](docs/PROVENANCE.md) — Salvaged Elysium Git history provenance and third-party vendor licenses
- [docs/KNOWN_LIMITATIONS.md](docs/KNOWN_LIMITATIONS.md) — Explicit scope boundaries and backend limitations
