# Multi-Volume Concurrent Access Example

Demonstrates transparent concurrent storage access by four uncoordinated client threads across two independently mounted volumes (`/flash` on cached LittleFS and `/sd` on cached FAT16).

## What It Shows

- Mounting heterogeneous filesystems (`atlas::littlefs::littlefs_volume` and `atlas::fat::fat_volume`) under one `atlas::vfs::vfs_instance`.
- Per-volume locking (`mount_options::volume_mutex`) so independent devices progress concurrently without application-managed filesystem mutexes.
- Composing `atlas::cache::block_cache` beneath each filesystem backend.
- Aggregating logical read/write counts via `atlas::observability::storage_metrics`.

## Build & Run

```bash
cmake -S . -B build/examples -G Ninja -DATLAS_BUILD_EXAMPLES=ON -DATLAS_BUILD_TESTS=OFF
cmake --build build/examples --target example_multi_volume_concurrent
./build/examples/examples/example_multi_volume_concurrent
```

## Expected Output

```text
[multi_volume_concurrent] completed 60 writes and 60 reads across 4 threads
```
