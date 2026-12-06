# Atlas Known Limitations & Honest Tradeoffs

1. **Per-Volume Serialization Inside Backends**
   - Independent volumes (e.g., `/lfs` on NOR flash and `/sd` on SD card) progress concurrently via separate `mount_options::volume_mutex` locks, while operations targeting the *same* volume serialize at the volume mutex. The `request_scheduler` offloads callers from waiting when run on a worker thread, but does not make a blocking filesystem backend internally non-blocking.
2. **FAT12 Not Implemented; FAT16/32 Non-Journaled**
   - `atlas::fat` supports FAT16 and FAT32 with VFAT Long File Names (LFN) verified clean by `fsck.vfat -n`. FAT12 (<4,085 clusters) is outside current scope. FAT16/32 is inherently non-journaled; power loss mid-write can leave orphan clusters. Use LittleFS or journaled HFS+ for power-loss-atomic storage.
3. **HFS+ Maximum Single-File Size**
   - While Atlas block devices and GPT support 64-bit LBAs (>4 GiB volumes verified on 5 GiB sparse images with `sgdisk -v`), `hfsplus_backend::capabilities().max_file_size` is currently `0xFFFFFFFFULL` (4 GiB − 1) due to 32-bit `file_stat::size` in the HFS+ layer.
4. **Bare-Metal `std::filesystem` vs. Newlib Syscalls**
   - `atlas_compat_syscalls` supplies Newlib reentrant syscalls (`_open_r`, `_close_r`, `_read_r`, `_write_r`, `_lseek_r`, `_fstat_r`, `_stat_r`, `_unlink_r`, `_rename_r`, `_sbrk_r`, `mkdir`, `rmdir`) verified on `arm-none-eabi-g++ 12.3.1`. Full `std::filesystem::directory_iterator` on bare-metal Newlib additionally requires `opendir`/`readdir`/`closedir`/`getcwd` POSIX extensions not shipped in stock `newlib` `libc.a`. On Linux hosts, `atlas::fuse` (FUSE3) provides complete `std::filesystem`, `std::fstream`, and libc `FILE*` runtime interoperability against Atlas-managed volumes.
5. **External Benchmark & Toolchain Availability**
   - Standalone third-party FatFs and Azure RTOS FileX source trees are not vendored in Atlas; instead, `atlas::adapters::external_fs_backend` provides a concrete C-vtable adapter for integrating them.
   - `aarch64-none-elf-g++` / `aarch64-linux-gnu-g++` is not installed in the local Nix/host environment; ARM cross-compilation is verified on Cortex-M0+, Cortex-M4F, Cortex-M7, and Cortex-A9 via `arm-none-eabi-g++ 12.3.1`.
   - Live RTOS kernel execution (FreeRTOS/ThreadX/Zephyr) requires target BSP/SDK toolchains; Atlas validates all RTOS/Zephyr adapters via host compilation and unit tests (`test_atlas_adapters`).
