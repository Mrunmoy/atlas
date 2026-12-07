# Atlas Platform Integrations & Verification Matrix

This document records the empirically verified status, reproducible build/run commands, measurements, and honest limitations for every OS, RTOS, toolchain, and third-party filesystem integration supported by Atlas.

## 1. Platform Verification Matrix

| Platform / Integration | Adapter / Target | Verified Status | Toolchain / Environment |
| :--- | :--- | :--- | :--- |
| **FreeRTOS V11.3.3** (`GCC_POSIX`) | `freertos_mutex`, `freertos_condvar`, `atlas_integration_freertos` | **Verified Live (PASS)** | Host GCC / Nix `default` |
| **Eclipse ThreadX v6.5.2** (`ports/linux/gnu`) | `threadx_mutex`, `threadx_condvar`, `atlas_integration_threadx` | **Verified Live (PASS)** | Nix `.#threadx` (`pkgsi686Linux.gcc` 13.2.0, 32-bit x86) |
| **Zephyr RTOS** (`native_sim` / VFS) | `zephyr_vfs_driver`, `zephyr_mutex`, `zephyr_disk_block_device` | **Contract Unit-Tested (6/6 in `test_atlas_adapters`)**; full `native_sim` kernel build blocked by absent `west` workspace & Zephyr SDK | Host GCC (`test_atlas_adapters`) |
| **POSIX / Linux** | `posix_mutex`, `posix_monotonic_clock`, `posix_wall_clock`, `posix_scheduler_worker`, optional FUSE3 | **Verified Live (PASS)** | Host GCC / Clang / Nix `default` |
| **Bare-Metal (Sync / Event)** | `core::null_mutex`, `bare_metal_poll()`, `c_callback_block_device` | **Verified Live (PASS)** | Host + ARM Cortex-M0+/M4F/M7/A9 + AArch64 |
| **ARM Newlib / Cortex-M4F QEMU Hybrid** | `atlas_compat_syscalls`, `examples/qemu_arm_hybrid/run_qemu.sh` | **Verified Live on QEMU `mps2-an386` (PASS)** | Nix `default` (`arm-none-eabi-g++ 12.3.1`, `qemu-system-arm 8.2.7`) |
| **ARM Cortex-M0+/M4F/M7/A9 Cross-Compile** | `arm-cortex-m0plus`, `arm-cortex-m4`, `arm-cortex-m7`, `arm-cortex-a9` | **Verified Zero-Alloc (10/10 archives)** | Nix `default` / `.#arm` (`arm-none-eabi-g++ 12.3.1`) |
| **AArch64 Cross-Compile** | `aarch64-linux-gnu` | **Verified Zero-Alloc (10/10 archives)** | Nix `default` / `.#arm` (`aarch64-unknown-linux-gnu-g++ 13.2.0`) |
| **ChaN FatFs R0.16** | `external_fs_backend`, `atlas_integration_fatfs_bench` | **Verified Live + Benchmarked (PASS)** | Host GCC / Nix `default` |
| **Eclipse FileX v6.5.2** (`FX_STANDALONE_ENABLE=ON`) | `external_fs_backend`, `atlas_integration_filex_bench` | **Verified Live + Benchmarked (PASS)** | Host GCC / Nix `default` |

---

## 2. Reproducible Nix Environments (`flake.nix`)

`flake.nix` provides three development shells pinned to `nixos-24.05`:

- **`nix develop` (`default`):** Full host & embedded shell including `gcc-arm-embedded` (12.3.rel1), `aarch64-unknown-linux-gnu-gcc` (13.2.0), `qemu` (8.2.7), `cmake`, `ninja`, `clang`, `clang-tools`, `gdb`, `python3`, `pkg-config`, `fuse3`, and filesystem interop tools:
  - `dosfstools` (`mkfs.fat`, `fsck.fat`)
  - `exfatprogs` (`mkfs.exfat`, `fsck.exfat`)
  - `e2fsprogs` (`mke2fs`, `e2fsck`, `debugfs`)
  - `mtools`, `gptfdisk`, `hfsprogs`
- **`nix develop .#arm` (`arm`):** Slim CI shell for ARM and AArch64 cross-compilation and zero-allocation symbol verification.
- **`nix develop .#threadx` (`threadx`):** 32-bit x86 shell (`pkgsi686Linux.gcc` 13.2.0 + `cmake`, `ninja`, `git`, `python3`) on `x86_64-linux` / `i686-linux` for building and executing the Eclipse ThreadX Linux POSIX port (`ports/linux/gnu`).

Verify filesystem interop tools in the default shell:

```bash
nix develop --command bash -c '
  for t in mkfs.exfat fsck.exfat mke2fs e2fsck debugfs mkfs.fat; do
    which "$t"
  done
'
```

---

## 3. Detailed Platform Verification & Commands

### 3.1 FreeRTOS-Kernel V11.3.3 (`GCC_POSIX`)

- **Target:** `atlas_integration_freertos` (`integrations/freertos/test_freertos_posix.cpp`)
- **What is verified:**
  1. Concurrent multi-priority VFS read/write (`tskIDLE_PRIORITY + 1` vs `tskIDLE_PRIORITY + 3`) over `atlas::littlefs::littlefs_volume` using static-storage `freertos_mutex` and `freertos_condvar`.
  2. Priority-safe `vfs.close()` quiescence: high-priority task preempts mid-read (`in_flight == 1`) and drains low-priority in-flight I/O via `freertos_condvar` without livelock.
  3. Priority-safe forced `vfs.unmount("/vol", true)` quiescence while low-priority task is in-flight.
  4. Multi-waiter, multi-priority broadcast (`notify_all()` wakes two waiters at `+2` and `+4` priorities).
  5. Priority-safe Newlib syscall bridge (`atlas_sys_open` / `atlas_sys_write` / `atlas_sys_close`) with injected `freertos_mutex` and `freertos_condvar`.
- **Command:**
  ```bash
  cmake -S . -B build/host-integrations -G Ninja \
      -DCMAKE_BUILD_TYPE=Release -DATLAS_BUILD_TESTS=OFF -DATLAS_BUILD_INTEGRATIONS=ON
  cmake --build build/host-integrations --target atlas_integration_freertos -j
  ./build/host-integrations/integrations/atlas_integration_freertos
  ```

### 3.2 Eclipse ThreadX v6.5.2 (`ports/linux/gnu`)

- **Target:** `atlas_integration_threadx` (`integrations/threadx/test_threadx_posix.cpp`)
- **Host toolchain note:** Eclipse ThreadX's `ports/linux/gnu` targets 32-bit x86 (`-m32`). On a stock 64-bit Ubuntu host without `g++-multilib`, compiling C++20 with `-m32` fails at link time:
  ```text
  /usr/bin/ld: skipping incompatible /usr/lib/gcc/x86_64-linux-gnu/11/libstdc++.so when searching for -lstdc++
  /usr/bin/ld: cannot find -lstdc++: No such file or directory
  ```
- **Reproducible solution:** `flake.nix` exposes the `.#threadx` devShell backed by `pkgsi686Linux.gcc` (GCC 13.2.0, 32-bit x86 glibc + libstdc++). When CMake detects `CMAKE_SIZEOF_VOID_P == 4`, `ATLAS_BUILD_THREADX_INTEGRATION` enables automatically and fetches `eclipse-threadx/threadx` tag `v6.5.2.202603_rel`.
- **What is verified:**
  1. Concurrent multi-priority ThreadX threads (priority 10 = low, priority 5 = high; priority 1 = watchdog) sharing `atlas::vfs::vfs_instance` over `atlas::littlefs::littlefs_volume` via `atlas::adapters::threadx_mutex` and `atlas::adapters::threadx_condvar`.
  2. Priority-safe `vfs.close()` and forced `vfs.unmount("/vol", true)` quiescence while the low-priority thread sleeps inside `read_sectors()`.
  3. Newlib syscall bridge (`atlas_sys_open` / `atlas_sys_write` / `atlas_sys_close`) with injected `threadx_mutex` and `threadx_condvar`.
  4. Built cleanly with strict warnings (`-O2 -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Werror`).
- **Command:**
  ```bash
  nix develop .#threadx --command bash -c '
    cmake -S . -B build/threadx-i686 -G Ninja \
        -DCMAKE_BUILD_TYPE=Release -DATLAS_BUILD_TESTS=OFF \
        -DATLAS_BUILD_EXAMPLES=OFF -DATLAS_BUILD_INTEGRATIONS=ON
    cmake --build build/threadx-i686 --target atlas_integration_threadx -j
    ./build/threadx-i686/integrations/atlas_integration_threadx
  '
  ```

### 3.3 Zephyr RTOS (`native_sim` / VFS / Disk Access)

- **Adapters provided:** `atlas::adapters::zephyr_vfs_driver` (`src/adapters/include/atlas/adapters/zephyr_vfs_adapter.hpp`), `atlas::adapters::zephyr_mutex`, and `atlas::adapters::zephyr_disk_block_device` (`src/adapters/include/atlas/adapters/rtos_adapters.hpp`).
- **Current verification:** Unit-tested against the Zephyr VFS mount/open/read/write/seek/readdir/unlink/stat contract in `test_atlas_adapters` (`PlatformAdapters.ZephyrVfsDriverRoundTrip`, 6/6 adapter tests passing).
- **Empirical `west` / Zephyr SDK / Nixpkgs 24.05 investigation:**
  - Verified host tools, filesystem paths, environment variables, and `nixpkgs` (`nixos-24.05`) package availability:
    ```text
    $ which west && west --version
    /home/mrumoy/.local/bin/west
    West version: v1.5.0

    $ west status
    FATAL ERROR: no west workspace found from "..."; "west status" requires one.
    ZEPHYR_BASE=<unset>
    ZEPHYR_SDK_INSTALL_DIR=<unset>

    $ ls -ld /opt/zephyr* ~/zephyr* ~/.local/share/zephyr*
    ls: cannot access '/opt/zephyr*': No such file or directory
    ls: cannot access '/home/mrumoy/zephyr*': No such file or directory
    ls: cannot access '/home/mrumoy/.local/share/zephyr*': No such file or directory

    $ nix eval --raw github:NixOS/nixpkgs/nixos-24.05#zephyr-sdk.version
    error: flake 'github:NixOS/nixpkgs/nixos-24.05' does not provide attribute 'packages.x86_64-linux.zephyr-sdk.version', 'legacyPackages.x86_64-linux.zephyr-sdk.version' or 'zephyr-sdk.version'

    $ nix search --json github:NixOS/nixpkgs/nixos-24.05 '^zephyr'
    legacyPackages.x86_64-linux.python311Packages.west (1.2.0)
    legacyPackages.x86_64-linux.python312Packages.west (1.2.0)
    ```
  - **Honest blocker:** Neither a pre-installed Zephyr `west` workspace (`ZEPHYR_BASE`) nor a Zephyr SDK (`ZEPHYR_SDK_INSTALL_DIR`) is present on the host, and `nixpkgs` 24.05 only packages `west` (not `zephyr-sdk`). Bootstrapping an upstream Zephyr workspace (`west init` + `west update`) requires a multi-GB upstream checkout and SDK download outside the self-contained CMake/Nix build.
- **Reproducible setup steps to execute a live Zephyr `native_sim` build (on a host with Zephyr installed):**
  ```bash
  # 1. Initialize a Zephyr workspace (multi-GB checkout) & install Zephyr SDK:
  west init ~/zephyrproject && cd ~/zephyrproject && west update --narrow -o=--depth=1
  west zephyr-export
  west sdk install --toolchains x86_64-zephyr-elf

  # 2. Build a Zephyr native_sim app linking Atlas as an external module:
  export ZEPHYR_BASE=~/zephyrproject/zephyr
  west build -b native_sim <path-to-zephyr-app> -- -DEXTRA_ZEPHYR_MODULES=<path-to-atlas>
  ./build/zephyr/zephyr.exe
  ```

### 3.4 ChaN FatFs R0.16 & Eclipse FileX v6.5.2 (`external_fs_backend`)

- **Targets:** `atlas_integration_fatfs_bench` and `atlas_integration_filex_bench`
- **What is verified:**
  - Mounting unmodified third-party C filesystems (`ChaN FatFs R0.16` and `Eclipse FileX v6.5.2` with `FX_STANDALONE_ENABLE=ON`) inside `atlas::vfs::vfs_instance` through `atlas::adapters::external_fs_backend` without modifying Atlas core.
  - Head-to-head benchmark (32 x 4 KiB write + sync + close + readback = 128 KiB on simulated SD latency model):
    - `atlas::fat (direct)`: `wall=0.22 ms`, `sim_sd=1629.70 ms`, `WA=5.12x`
    - `atlas::fat + block_cache<32> (WB)`: `wall=0.32 ms`, `sim_sd=325.00 ms`, `WA=1.38x`
    - `ChaN FatFs R0.16 (direct)`: `wall=0.04 ms`, `sim_sd=302.80 ms`, `WA=1.38x`
    - `Eclipse FileX v6.5.2 (4KiB cache)`: `wall=0.18 ms`, `sim_sd=126.10 ms`, `WA=1.25x`
    - `atlas::littlefs (direct)`: `wall=2.15 ms`, `sim_sd=1037.45 ms`, `WA=2.77x`
    - `Upstream LittleFS C API (direct)`: `wall=1.60 ms`, `sim_sd=1856.00 ms`, `WA=1.28x`
- **Command:**
  ```bash
  cmake -S . -B build/host-integrations -G Ninja \
      -DCMAKE_BUILD_TYPE=Release -DATLAS_BUILD_TESTS=OFF -DATLAS_BUILD_INTEGRATIONS=ON
  cmake --build build/host-integrations \
      --target atlas_integration_fatfs_bench atlas_integration_filex_bench -j
  ./build/host-integrations/integrations/atlas_integration_fatfs_bench
  ./build/host-integrations/integrations/atlas_integration_filex_bench
  ```

### 3.5 ARM Cortex-M4F QEMU Hybrid Firmware (`arm-none-eabi` + Newlib)

- **Script:** `examples/qemu_arm_hybrid/run_qemu.sh`
- **Board:** QEMU `mps2-an386` (ARM Cortex-M4F, semihosting enabled)
- **What is verified:**
  - Bare-metal `arm-none-eabi-g++ 12.3.1` firmware linking `atlas_littlefs`, `atlas_compat_syscalls`, `atlas_partition`, and `atlas_core` in `ATLAS_PROFILE_HYBRID=1`.
  - Live execution of `libc` `FILE*`, `libstdc++` `std::ofstream`/`std::ifstream`, `std::filesystem` (`exists`, `file_size`, `create_directory`), and Hybrid native Atlas + standard C++ APIs on the same LittleFS volume.
  - Verified ELF size: `text=410692`, `data=8616`, `bss=179760` (`dec=599068` bytes); peak `_sbrk` usage: `5696` bytes (zero additional heap growth across `FILE*`, `std::fstream`, and `std::filesystem` operations).
- **Command:**
  ```bash
  nix develop --command ./examples/qemu_arm_hybrid/run_qemu.sh
  ```

### 3.6 ARM Cortex-M0+/M4F/M7/A9 & AArch64 Cross-Compile + Zero-Alloc Checks

- **Presets:** `arm-cortex-m0plus`, `arm-cortex-m4`, `arm-cortex-m7`, `arm-cortex-a9`, `aarch64-linux-gnu`
- **What is verified:**
  - All 5 presets compile cleanly in `MinSizeRel` + `STRICT` profile.
  - `atlas_verify_no_alloc` verifies **zero dynamic allocation (`malloc`/`free`/`operator new`/`operator delete`/`_ZdlPvm`), zero exceptions, and zero RTTI** across all **10/10** core static archives (`libatlas_core.a`, `libatlas_partition.a`, `libatlas_sd.a`, `libatlas_fat.a`, `libatlas_littlefs.a`, `libatlas_vendor_littlefs.a`, `libatlas_hfsplus.a`, `libatlas_vendor_miniz.a`, `libatlas_vendor_lzfse.a`, `libatlas_strict_instantiation_check.a`).
  - `atlas_compat_syscalls` compiles cleanly for every target.
- **Command:**
  ```bash
  nix develop --command bash -c '
    for p in arm-cortex-m0plus arm-cortex-m4 arm-cortex-m7 arm-cortex-a9 aarch64-linux-gnu; do
      cmake --preset "$p"
      cmake --build "build/$p" --target atlas_verify_no_alloc atlas_compat_syscalls -j"$(nproc)"
    done
  '
  ```

### 3.7 POSIX / Linux & Bare-Metal

- **POSIX / Linux:** Verified via `test_atlas_adapters` (`AdaptersPosix.AsyncWorkerExecutesScheduledRequestsAndClocksAdvance`) with `posix_mutex`, `posix_monotonic_clock`, `posix_wall_clock`, and `posix_scheduler_worker`. Optional FUSE3 mounting (`-DATLAS_ENABLE_FUSE=ON`) is supported via `fuse3` + `pkg-config` in `flake.nix`.
- **Bare-Metal:** Verified via `core::null_mutex`, `bare_metal_poll()`, and `c_callback_block_device` (`AdaptersCBridge.WrapsLegacyCBlockDriverIntoAtlas`), plus bare-metal execution on ARM Cortex-M4F QEMU.
