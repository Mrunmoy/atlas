# Strict Bare-Metal Example

Demonstrates Atlas's **Strict** zero-allocation deployment profile on a simulated NOR flash device with LittleFS, `atlas::filesystem`, and zero-allocation observability.

## What It Shows

- Caller-owned `atlas::sim::static_nor_flash<16, 4096>` enforcing NOR `1 -> 0` program physics and tracking erase wear.
- Explicit destructive authorization (`partition::destructive_authorization::authorize()`) before formatting.
- Allocation-free `atlas::filesystem::context` and RAII `atlas::filesystem::file`.
- Zero-allocation `atlas::observability::storage_metrics` reporting logical reads, writes, and flash erases.

## Build & Run

```bash
cmake -S . -B build/examples -G Ninja -DATLAS_BUILD_EXAMPLES=ON -DATLAS_BUILD_TESTS=OFF
cmake --build build/examples --target example_strict_bare_metal
./build/examples/examples/example_strict_bare_metal
```

## Expected Output

```text
[strict_bare_metal] read 25 bytes: gain=1.025 offset=-0.004
[strict_bare_metal] logical_reads=1 logical_writes=1 block0_erases=1
```
