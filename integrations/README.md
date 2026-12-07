# Atlas Third-Party RTOS & Filesystem Integrations (`integrations/`)

Opt-in reproducible integration and head-to-head benchmark suite using pinned `FetchContent` release tags:

| Integration | Upstream Repository & Pinned Tag | Validation Target |
| :--- | :--- | :--- |
| **ChaN FatFs** | `https://github.com/abbrev/fatfs.git` (`R0.16`) | `atlas_integration_fatfs_bench` (`external_fs_backend` CRUD + head-to-head benchmark vs `atlas::fat` and upstream LittleFS) |
| **FreeRTOS-Kernel** | `https://github.com/FreeRTOS/FreeRTOS-Kernel.git` (`V11.3.3`, `GCC_POSIX` port) | `atlas_integration_freertos` (multi-priority VFS R/W, priority-safe `close()`/`unmount()` quiescence, multi-waiter broadcast, and Newlib syscall bridge via `freertos_mutex` + `freertos_condvar`) |
| **Eclipse FileX** | `https://github.com/eclipse-threadx/filex.git` (`v6.5.2.202603_rel`, `FX_STANDALONE_ENABLE=ON`) | `atlas_integration_filex_bench` (`external_fs_backend` CRUD + head-to-head benchmark vs `atlas::fat` and ChaN FatFs) |
| **Eclipse ThreadX** | `https://github.com/eclipse-threadx/threadx.git` (`v6.5.2.202603_rel`, `ports/linux/gnu` 32-bit x86) | `atlas_integration_threadx` (multi-priority VFS R/W, priority-safe `close()`/`unmount()` quiescence, and Newlib syscall bridge via `threadx_mutex` + `threadx_condvar`) |

## Build and Run

### 64-bit Host Integrations (ChaN FatFs, FreeRTOS, Eclipse FileX)

```bash
cmake -S . -B build/host-integrations -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DATLAS_BUILD_TESTS=OFF \
    -DATLAS_BUILD_INTEGRATIONS=ON

cmake --build build/host-integrations \
    --target atlas_integration_fatfs_bench atlas_integration_freertos atlas_integration_filex_bench -j

./build/host-integrations/integrations/atlas_integration_fatfs_bench
./build/host-integrations/integrations/atlas_integration_freertos
./build/host-integrations/integrations/atlas_integration_filex_bench
```

### 32-bit x86 Eclipse ThreadX Linux POSIX Integration

Eclipse ThreadX's `ports/linux/gnu` targets 32-bit x86 (`-m32`). When the host lacks 32-bit `libstdc++` (`g++-multilib`), use the reproducible Nix 32-bit shell (`flake.nix` `.#threadx`, backed by `pkgsi686Linux.gcc`):

```bash
nix develop .#threadx --command bash -c '
  cmake -S . -B build/threadx-i686 -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DATLAS_BUILD_TESTS=OFF \
      -DATLAS_BUILD_EXAMPLES=OFF \
      -DATLAS_BUILD_INTEGRATIONS=ON
  cmake --build build/threadx-i686 --target atlas_integration_threadx -j
  ./build/threadx-i686/integrations/atlas_integration_threadx
'
```

## Notes on Zephyr `native_sim`

- **Zephyr `native_sim`:** Running a full Zephyr kernel image requires an initialized `west` workspace (`ZEPHYR_BASE`) and an installed Zephyr SDK (`ZEPHYR_SDK_INSTALL_DIR`). `atlas::adapters::zephyr_vfs_driver`, `zephyr_mutex`, and `zephyr_disk_block_device` are provided and unit-tested against the Zephyr VFS contract in `src/adapters/tests/test_adapters.cpp`.

