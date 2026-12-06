# Atlas Examples

Build and run all examples:

```bash
cmake -S . -B build/examples -G Ninja -DATLAS_BUILD_EXAMPLES=ON -DATLAS_BUILD_TESTS=OFF
cmake --build build/examples
./build/examples/examples/example_strict_bare_metal
./build/examples/examples/example_multi_volume_concurrent
./build/examples/examples/example_hybrid_posix_and_strict
./build/examples/examples/example_async_scheduler
```

| Example | Demonstrates |
| :--- | :--- |
| `example_strict_bare_metal` | Zero-alloc Strict profile over simulated NOR flash + `atlas::filesystem` + observability |
| `example_multi_volume_concurrent` | Uncoordinated multi-threaded clients across independent LittleFS (`/flash`) + FAT16 (`/sd`) mounts |
| `example_hybrid_posix_and_strict` | Hybrid coexistence of Strict `atlas::filesystem::file`, POSIX `fd_table`, and `bounded_heap` |
| `example_async_scheduler` | Optional bounded `request_scheduler` with priority ordering and POSIX background worker thread |
