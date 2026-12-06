# Atlas Provenance & Third-Party Licensing

## Salvaged Elysium History

Atlas preserves filtered Git history extracted read-only via `git filter-repo` from the local Elysium repository (`~/sandbox/embedded/rtos/ms-os/`):

- **Source repository:** `~/sandbox/embedded/rtos/ms-os/` (branch `main`)
- **Source HEAD commit at extraction:** `774af00` ("Consume Hephaestus as the sole HAL driver package")
- **Filtered commits preserved:** 80 commits spanning FAT16/32 (`edda2fd`), LittleFS integration (`82d31c5`), HFS+/HFSX (`459843c`), GPT/MBR, power-cut simulation, and SD card protocol separation (`e4edd4b`)
- **License of all Elysium-authored files:** MIT (`Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>`)

## Third-Party Vendor Libraries

| Component | Path | Upstream Version | License | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **littlefs** | `vendor/littlefs/` | v2.11.2 (`LFS_VERSION 0x0002000b`, disk `2.1`) | BSD-3-Clause | Unmodified upstream `lfs.{c,h}`, `lfs_util.{c,h}` |
| **Apple LZFSE / LZVN** | `vendor/lzfse/` | Apple LZFSE decode-only subset | BSD-3-Clause | Used for HFS+ `decmpfs` compressed files |
| **miniz (`tinfl`)** | `vendor/miniz/` | miniz inflate-only subset | MIT | Used for HFS+ `decmpfs` zlib-compressed files |
