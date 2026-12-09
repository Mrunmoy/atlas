# Atlas Examples

Self-contained C++20 examples demonstrating Atlas storage volumes, filesystems, VFS page caching, resumable bare-metal asynchronous I/O, storage protocol stacks, and OS/RTOS integration using public `atlas::*` CMake targets.

All host-runnable examples execute directly in memory with zero root privileges or physical block devices.

## Quick Start

### 1. Build and Run In-Tree

```bash
cmake -S . -B build/examples -G Ninja -DATLAS_BUILD_EXAMPLES=ON -DATLAS_BUILD_TESTS=OFF
cmake --build build/examples

./build/examples/examples/example_minimal_mount_crud
./build/examples/examples/example_all_filesystems
./build/examples/examples/example_strict_bare_metal
./build/examples/examples/example_multi_volume_concurrent
./build/examples/examples/example_hybrid_posix_and_strict
./build/examples/examples/example_api_switching
./build/examples/examples/example_page_cache_durability
./build/examples/examples/example_async_block_and_file
./build/examples/examples/example_bare_metal_daq_stalls
./build/examples/examples/example_async_scheduler
./build/examples/examples/example_protocols_sd_mmc_nvme
./build/examples/examples/example_rtos_and_posix_integration
```

### 2. Build Standalone Against an Installed Atlas Package

```bash
# Install Atlas to a local prefix
cmake -S . -B build/pkg -G Ninja -DATLAS_BUILD_TESTS=OFF -DCMAKE_INSTALL_PREFIX=/tmp/atlas-prefix
cmake --build build/pkg
cmake --install build/pkg

# Configure and build examples/ as an independent consumer project via find_package(atlas REQUIRED)
cmake -S examples -B build/examples-installed -G Ninja -DCMAKE_PREFIX_PATH=/tmp/atlas-prefix
cmake --build build/examples-installed

./build/examples-installed/example_minimal_mount_crud
./build/examples-installed/example_all_filesystems
```

## Example Coverage Matrix

| Example | Source | Topics Demonstrated | Public Targets | Validation Tier |
| :--- | :--- | :--- | :--- | :--- |
| **`example_minimal_mount_crud`** | [minimal_mount_crud/main.cpp](minimal_mount_crud/main.cpp) | Minimal VFS mounting + full file/directory CRUD (`open`, `write`, `seek`, `read`, `stat`, `mkdir`, `readdir`, `rename`, `unlink`, `rmdir`) | `atlas::littlefs`, `atlas::vfs`, `atlas::sim` | Host Runnable |
| **`example_all_filesystems`** | [all_filesystems/main.cpp](all_filesystems/main.cpp) | Formatting, mounting, and verifying FAT16, FAT32, exFAT, LittleFS, HFS+, ext2, and JBD2-journaled ext4 (`format_ext4(auth, true)`) | `atlas::fat`, `atlas::exfat`, `atlas::littlefs`, `atlas::hfsplus`, `atlas::ext`, `atlas::vfs`, `atlas::sim` | Host Runnable |
| **`example_strict_bare_metal`** | [strict_bare_metal/main.cpp](strict_bare_metal/main.cpp) | Zero-allocation Strict profile over simulated NOR flash + `atlas::filesystem` + observability metrics | `atlas::api`, `atlas::cache`, `atlas::littlefs`, `atlas::sim` | Host Runnable |
| **`example_multi_volume_concurrent`** | [multi_volume_concurrent/main.cpp](multi_volume_concurrent/main.cpp) | Uncoordinated multi-threaded clients across independent LittleFS (`/flash`) and FAT16 (`/sd`) mounts | `atlas::adapters`, `atlas::api`, `atlas::cache`, `atlas::littlefs`, `atlas::fat`, `atlas::sim` | Host Runnable |
| **`example_hybrid_posix_and_strict`** | [hybrid_posix_and_strict/main.cpp](hybrid_posix_and_strict/main.cpp) | Hybrid coexistence of Strict `atlas::filesystem::file`, POSIX `fd_table`, C/Newlib `vfs_bridge` syscalls, Standard C `FILE*`, and `bounded_heap` | `atlas::api`, `atlas::compat_syscalls`, `atlas::littlefs`, `atlas::sim` | Host Runnable |
| **`example_api_switching`** | [api_switching/main.cpp](api_switching/main.cpp) | Running identical application logic unchanged over zero-alloc `atlas::filesystem` and C++ `std::filesystem` / `std::fstream` | `atlas::api`, `atlas::littlefs`, `atlas::sim` | Host Runnable |
| **`example_page_cache_durability`** | [page_cache_durability/main.cpp](page_cache_durability/main.cpp) | Optional VFS `vfs_page_cache`, `write_back` vs `write_through` policies, explicit durability (`sync` / `sync_all`), and cross-handle coherence | `atlas::ext`, `atlas::vfs`, `atlas::sim` | Host Runnable |
| **`example_async_block_and_file`** | [async_block_and_file/main.cpp](async_block_and_file/main.cpp) | Non-blocking `async_block_device`, multi-chunk `async_block_transfer`, multi-extent `async_extent_file`, durable sync, and cancellation | `atlas::vfs`, `atlas::block`, `atlas::core` | Host Runnable |
| **`example_bare_metal_daq_stalls`** | [bare_metal_daq_stalls/main.cpp](bare_metal_daq_stalls/main.cpp) | Continuous bare-metal `async_bare_metal_daq_recorder`, prolonged storage stalls, `queue_full` backpressure, overrun reporting, cancellation, safe shutdown, and unrelated device operation during stalls | `atlas::vfs`, `atlas::block`, `atlas::core` | Host Runnable |
| **`example_async_scheduler`** | [async_scheduler/main.cpp](async_scheduler/main.cpp) | Optional bounded `request_scheduler` with priority ordering and POSIX background worker thread | `atlas::adapters`, `atlas::scheduler`, `atlas::littlefs`, `atlas::sim` | Host Runnable |
| **`example_protocols_sd_mmc_nvme`** | [protocols_sd_mmc_nvme/main.cpp](protocols_sd_mmc_nvme/main.cpp) | SD (`native_sd_block_device`), eMMC 5.1 (`emmc_protocol` + `emmc_block_device`), and NVMe 2.0 (`nvme_controller` + `nvme_block_device`) over deterministic in-memory simulators | `atlas::sd`, `atlas::mmc`, `atlas::nvme`, `atlas::block`, `atlas::core` | Simulated Controller |
| **`example_rtos_and_posix_integration`** | [rtos_and_posix_integration/main.cpp](rtos_and_posix_integration/main.cpp) | Live POSIX/Linux adapters (`posix_mutex`, `posix_condvar`, `posix_scheduler_worker`, `fd_table`), host-exercised `zephyr_vfs_driver`, plus compile-guarded FreeRTOS, ThreadX, and Zephyr adapter wiring | `atlas::adapters`, `atlas::api`, `atlas::scheduler`, `atlas::littlefs`, `atlas::sim` | Compiled API / RTOS Port |
| **`qemu_arm_hybrid`** | [qemu_arm_hybrid/main.cpp](qemu_arm_hybrid/main.cpp) | Bare-metal ARM Cortex-M4 (`mps2-an386`) hybrid Newlib + Strict runtime running on QEMU | `atlas::api`, `atlas::compat_syscalls`, `atlas::littlefs`, `atlas::sim` | QEMU Bare-Metal |
