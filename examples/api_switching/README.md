# Application-Level API Switching Example (`api_switching`)

Demonstrates writing **one** application storage workflow (`run_app_config_workflow`) that compiles and runs unchanged against either:

1. **Native Atlas Strict Profile (`atlas_storage_adapter`):** Zero dynamic allocation, zero exceptions, explicit caller-owned `atlas::vfs::vfs_instance` + `atlas::filesystem::context` (no hidden mutable globals).
2. **Standard C++ Profile (`std_storage_adapter`):** Standard `std::filesystem` + `std::fstream` (targeting a Linux host path, Linux FUSE3 Atlas mount, or bare-metal Newlib-bridged Atlas volume).

## Build and Run

```bash
cmake --preset host-debug -DATLAS_BUILD_EXAMPLES=ON
cmake --build build/host-debug --target atlas_example_api_switching -j
./build/host-debug/examples/atlas_example_api_switching
```
