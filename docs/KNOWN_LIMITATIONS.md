# Atlas Known Limitations & Honest Tradeoffs

1. **Per-Volume Serialization & Queued (Non-Resumable) Bare-Metal Execution**
   - Independent physical devices / volumes progress completely concurrently via separate `mount_options::volume_mutex` locks (verified in `test_stall_isolation.cpp`: during a 2,500 ms stall on Device A, Device B completes 50/50 full R/W cycles in 0.50 ms total).
   - Operations targeting the *same* stalled volume (including cached reads and buffered writes) wait on that volume's `volume_mutex` because all three filesystem backends require single-threaded mutable state access.
   - `request_scheduler` provides priority queuing, aging, deadlines, bounce buffering, and immediate cancellation of `queued` requests, but `step_one()` executes synchronous filesystem backends to completion rather than yielding mid-I/O on a single-threaded bare-metal superloop. See `docs/NON_BLOCKING_REVIEW.md`.
2. **FAT12 Not Implemented; FAT16/32 Non-Journaled & Uncached Write Amplification**
   - `atlas::fat` supports FAT16 and FAT32 with VFAT Long File Names (LFN) verified clean by `fsck.vfat -n`. FAT12 (<4,085 clusters) is outside current scope (use ChaN FatFs via `external_fs_backend` if FAT12 is required).
   - Without `block_cache`, `atlas::fat` has high write amplification (`5.12×` vs ChaN FatFs `1.38×`); pairing `atlas::fat` with write-back `block_cache<32>` reduces write amplification to `1.38×` (within 7.3% of FatFs). See `docs/PERFORMANCE_REPORT.md`.
3. **HFS+ Maximum Single-File Size & `hfsprogs` Interop Warnings**
   - While Atlas block devices and GPT support 64-bit LBAs (>4 GiB volumes verified on 5 GiB sparse images with `sgdisk -v`), `hfsplus_backend::capabilities().max_file_size` is currently `0xFFFFFFFFULL` (4 GiB − 1) due to 32-bit `file_stat::size` in the HFS+ layer.
   - Under `fsck.hfsplus -f -n`: both unjournaled and journaled Atlas HFS+ images pass B-tree/bitmap/hierarchy/free-block checks (with 2 repairable catalog reserved-field warnings); `mkfs.hfsplus` → Atlas supports `mount`/`stat`/`statvfs`/`opendir`, while creating new files on externally formatted `mkfs.hfsplus` images currently returns `k_fs_err_invalid`. See `docs/HFSPLUS_INTEROP.md`.
4. **Bare-Metal `arm-none-eabi` Newlib `std::filesystem::directory_iterator`**
   - Live execution on `qemu-system-arm -M mps2-an386` (`examples/qemu_arm_hybrid`) proves Newlib `FILE*`, ARM `libstdc++` `std::ofstream`/`std::ifstream`, `std::filesystem::exists`/`file_size`/`create_directory`, and native `atlas::filesystem` all work on the same LittleFS volume (`peak _sbrk_r = 6,016 B`).
   - Stock bare-metal Newlib does not provide POSIX `opendir`/`readdir`/`closedir`/`getcwd` syscall stubs, so `std::filesystem::directory_iterator` and relative `current_path()` are unavailable on `arm-none-eabi` (use `atlas::vfs::vfs_instance::opendir()`).
   - On Linux hosts, `atlas::fuse` (FUSE3) provides complete `std::filesystem`, `std::fstream`, and libc `FILE*` runtime interoperability against Atlas-managed volumes.
5. **Remaining Externally Blocked RTOS Kernel Simulations**
   - **Verified live:** ChaN FatFs R0.16 (`external_fs_backend`), Eclipse FileX v6.5.2 (`external_fs_backend`, `FX_STANDALONE_ENABLE=ON`), FreeRTOS-Kernel V11.3.3 (`GCC_POSIX` port), ARM Cortex-M4F QEMU, and AArch64 (`aarch64-unknown-linux-gnu-g++ 13.2.0`) zero-alloc cross-compilation.
   - **Externally blocked:** Eclipse ThreadX Linux (`ports/linux/gnu` requires 32-bit `-m32` `libstdc++` / `g++-multilib` not installed on this host) and Zephyr `native_sim` (requires an external `west` + Zephyr SDK workspace). Their adapters (`threadx_mutex`, `zephyr_vfs_driver`, `zephyr_mutex`, `zephyr_disk_block_device`) remain contract-tested in `src/adapters/tests/`.
