# Embedded ARM Cortex-M4F Hybrid Example (`qemu_arm_hybrid`)

This example builds and executes a real bare-metal ARM Cortex-M4F (`-mcpu=cortex-m4 -mfloat-abi=hard`) ELF firmware on QEMU (`mps2-an386`) demonstrating **Hybrid** coexistence of:

- Native zero-allocation `atlas::filesystem::context` + `atlas::vfs::vfs_instance`
- Newlib libc `FILE*` (`fopen`/`fwrite`/`fread`/`fclose`)
- ARM `libstdc++` `std::ofstream` / `std::ifstream`
- ARM `libstdc++` `std::filesystem` (`exists`, `file_size`, `create_directory`)

All four APIs operate concurrently on the **exact same in-RAM LittleFS volume** through `atlas::compat::register_syscall_bridge()` and a bounded `_sbrk_r` arena initialized before `__libc_init_array()`.

## Build and Run

Requires `arm-none-eabi-g++` and `qemu-system-arm` (provided by `nix develop`):

```bash
nix develop --command ./examples/qemu_arm_hybrid/run_qemu.sh
```

## Measured Footprint (GCC 12.3.1, `-Os`, Cortex-M4F)

| Metric | Measured Value |
| :--- | ---: |
| `.text` (Flash) | 403,756 bytes (includes `libstdc++` `<fstream>` + `<filesystem>`) |
| `.data` | 8,552 bytes |
| `.bss` | 179,488 bytes (includes 32 KiB RAM disk + 128 KiB bounded `_sbrk_r` arena) |
| `_sbrk_r` heap during CRT init (`__libc_init_array`) | 6,016 bytes |
| Additional `_sbrk_r` heap during `FILE*` / `std::fstream` / `std::filesystem` | 0 bytes (reused initial Newlib pool) |
| Peak `_sbrk_r` heap | 6,016 bytes |

## Documented Bare-Metal Toolchain Findings

1. **CRT Initialization Ordering:** `libstdc++` `<fstream>` global constructors invoke `malloc` → `_sbrk_r` before `main()`. Firmware must initialize the bounded `_sbrk_r` arena in `Reset_Handler` prior to `__libc_init_array()`.
2. **64-Bit Atomics on Cortex-M4:** `atlas::observability::storage_metrics` uses `std::atomic<uint64_t>`. Cortex-M4 lacks hardware 64-bit `LDREXD`/`STREXD`; `startup.cpp` provides PRIMASK-guarded `__atomic_*_8` builtins.
3. **Directory Iteration (`std::filesystem::directory_iterator`):** Newlib does not provide standard POSIX `opendir`/`readdir`/`closedir` or `getcwd` syscall stubs on bare-metal `arm-none-eabi`; consequently `std::filesystem::directory_iterator` and relative-path `current_path()` are unsupported by the bare-metal Newlib toolchain. Use `atlas::vfs::vfs_instance::opendir()` / `atlas::filesystem::context` for directory iteration on bare-metal targets.
