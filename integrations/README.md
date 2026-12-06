# Atlas Third-Party RTOS & Filesystem Integrations (`integrations/`)

Opt-in reproducible integration and head-to-head benchmark suite using pinned `FetchContent` release tags:

| Integration | Upstream Repository & Pinned Tag | Validation Target |
| :--- | :--- | :--- |
| **ChaN FatFs** | `https://github.com/abbrev/fatfs.git` (`R0.16`) | `atlas_integration_fatfs_bench` (`external_fs_backend` CRUD + head-to-head benchmark vs `atlas::fat` and upstream LittleFS) |
| **FreeRTOS-Kernel** | `https://github.com/FreeRTOS/FreeRTOS-Kernel.git` (`V11.3.3`, `GCC_POSIX` port) | `atlas_integration_freertos` (2 concurrent FreeRTOS tasks sharing `atlas::vfs::vfs_instance` via `atlas::adapters::freertos_mutex`) |
| **Eclipse FileX** | `https://github.com/eclipse-threadx/filex.git` (`v6.5.2.202603_rel`, `FX_STANDALONE_ENABLE=ON`) | `atlas_integration_filex_bench` (`external_fs_backend` CRUD + head-to-head benchmark vs `atlas::fat` and ChaN FatFs) |

## Build and Run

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

## Notes on ThreadX Linux and Zephyr `native_sim`

- **Eclipse ThreadX Linux port:** ThreadX's `ports/linux/gnu` targets 32-bit x86 (`-m32`). Linking C++20 Atlas code with `-m32` requires 32-bit `libstdc++` (`g++-multilib` / `lib32stdc++-dev`), which is not installed in the default host image; Eclipse FileX is validated natively on 64-bit Linux using `FX_STANDALONE_ENABLE=ON`, and `atlas::adapters::threadx_mutex` is verified via `test_atlas_adapters`.
- **Zephyr `native_sim`:** Running a full Zephyr kernel image requires an external `west` workspace and Zephyr SDK. `atlas::adapters::zephyr_vfs_driver`, `zephyr_mutex`, and `zephyr_disk_block_device` are provided and unit-tested against the Zephyr VFS contract in `src/adapters/tests/`.
