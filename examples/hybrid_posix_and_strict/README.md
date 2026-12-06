# Hybrid POSIX & Strict API Example

Demonstrates Atlas's **Hybrid** deployment profile where allocation-free Strict APIs and POSIX file descriptors coexist on the exact same mounted VFS volume.

## What It Shows

- Writing a file from a time-critical component using zero-alloc `atlas::filesystem::file` with `share_mode::read_write`.
- Reading the same file from a POSIX-oriented component via `atlas::posix::fd_table`.
- Using an optional caller-supplied `atlas::compat::bounded_heap` with explicit capacity and high-water telemetry (without overriding global `malloc` or `operator new`).

## Build & Run

```bash
cmake -S . -B build/examples -G Ninja -DATLAS_BUILD_EXAMPLES=ON -DATLAS_BUILD_TESTS=OFF
cmake --build build/examples --target example_hybrid_posix_and_strict
./build/examples/examples/example_hybrid_posix_and_strict
```

## Expected Output

```text
[hybrid_posix_and_strict] POSIX read 17 bytes: ts=100,temp=24.5
[hybrid_posix_and_strict] compat heap high_water=128/992 B
```
