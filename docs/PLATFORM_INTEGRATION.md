# Atlas Platform & Runtime Integration Guide

## 1. Execution Environments (`atlas::adapters`)

Atlas core never spawns mandatory threads or depends on any OS primitive.

| Environment | Adapter Header | Primitives Provided |
| :--- | :--- | :--- |
| **Bare-Metal (Sync / Event)** | `atlas/core/sync.hpp`, `atlas/adapters/rtos_adapters.hpp` | `core::null_mutex`, `bare_metal_poll(sched, max_steps)` |
| **Linux / POSIX** | `atlas/adapters/posix_linux.hpp` | `posix_mutex` (`std::timed_mutex`), `CLOCK_MONOTONIC`, `CLOCK_REALTIME`, `posix_scheduler_worker` |
| **FreeRTOS** | `atlas/adapters/rtos_adapters.hpp` (`ATLAS_ADAPTER_FREERTOS`) | Static-storage `freertos_mutex` (`xSemaphoreCreateMutexStatic`, zero heap) |
| **Azure RTOS ThreadX** | `atlas/adapters/rtos_adapters.hpp` (`ATLAS_ADAPTER_THREADX`) | Static-storage `threadx_mutex` (`TX_MUTEX`, zero heap) |
| **Zephyr RTOS** | `atlas/adapters/rtos_adapters.hpp` (`ATLAS_ADAPTER_ZEPHYR`) | `zephyr_mutex` (`k_mutex`) + `zephyr_disk_block_device` bridging Zephyr's existing Disk Access API |
| **Elysium / Legacy C Drivers** | `atlas/adapters/rtos_adapters.hpp` | `c_callback_block_device` + `c_block_vtable` |

## 2. Empirical `arm-none-eabi` `newlib` / `libstdc++` `std::filesystem` Audit

Inspected `arm-none-eabi-g++ 12.3.1` (`thumb/v7e-m+fp/hard/libstdc++.a` and `libc.a`):
- `_GLIBCXX_FILESYSTEM` is enabled and `libstdc++.a` compiles `std::filesystem::status`, `create_directory`, `path`, etc.
- `newlib` `libc.a` defines `open`, `close`, `read`, `write`, `lseek`, `fstat`, `stat`, `unlink`, `rename` (forwarding to `_open_r`, `_read_r`, etc.), which can be bridged directly to `atlas::posix::fd_table`.
- **Important limitation:** Stock `newlib` does **not** ship POSIX `opendir`, `readdir`, `closedir`, `mkdir`, `rmdir`, `getcwd`, or `statvfs` implementations; enabling full `std::filesystem` directory iteration on bare-metal ARM requires providing those POSIX stubs alongside `atlas::posix::fd_table` and a bounded heap (e.g., `atlas::compat::bounded_heap`). Providing a heap alone does **not** make `std::filesystem` work on bare-metal `newlib`.

## 3. Linux FUSE3 Integration

`flake.nix` includes `fuse3` and `pkg-config` for optional host FUSE mounting (`-DATLAS_ENABLE_FUSE=ON`), allowing Atlas-managed FAT/LittleFS/HFS+ disk images to be mounted and exercised by unmodified Linux applications.
