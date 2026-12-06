# Atlas Specification Manifest

Authoritative specifications governing Atlas on-disk formats, protocols, and API semantics. Restricted or portal-gated specification documents are kept outside the public repository under `references/` (gitignored).

| Spec ID | Title | Scope in Atlas | Availability / Provenance |
| :--- | :--- | :--- | :--- |
| `FATGEN103` | Microsoft Extensible Firmware Initiative FAT32 File System Specification (v1.03, Dec 2000) | FAT16/FAT32 BPB, FAT tables, 8.3 directory entries, FSInfo, cluster allocation | Public specification (Microsoft) |
| `TN1150` | Apple Technical Note TN1150: HFS Plus Volume Format (Mar 2004) | HFS+/HFSX Volume Header, B-trees, Catalog, Extents Overflow, Allocation, Attributes, Journal, Unicode NFD/case-folding, `decmpfs` | Public technical note (Apple Developer Archive) |
| `UEFI-GPT` | UEFI Specification v2.10 §5 (GUID Partition Table & Protective MBR) | Protective MBR, Primary/Backup GPT headers, CRC32 verification, partition entry arrays | Public specification (UEFI Forum) |
| `SD-PHYS` | SD Specifications Part 1: Physical Layer Simplified Specification (v2.00 / v9.10) | Native SD/SDHC/SDXC init (CMD0/8/55/41/2/3/9/7/16/17/18/24/25/12/13), CSD v1/v2, SPI mode (CMD0/8/58/55/41/16/17/24/9) | Portal-gated (SD Association; kept out of repo) |
| `LFS-SPEC` | littlefs Technical Specification (v2.11.2, disk format v2.1) | Metadata pairs, CTZ skip-lists, wear leveling, power-loss atomic commits | Open-source upstream (`vendor/littlefs/`, BSD-3-Clause) |
| `POSIX-2017` | IEEE Std 1003.1-2017 (POSIX.1) | File descriptors, open flags, `O_RDONLY`/`O_WRONLY`/`O_RDWR`/`O_CREAT`/`O_TRUNC`/`O_APPEND`, `stat`, `rename`, `unlink`, `fsync` | Public standard (Open Group) |
| `CXX20-FS` | ISO/IEC 14882:2020 `[fs]` (C++20 `<filesystem>`) | `path`, `file_status`, `file_type`, `space_info`, `directory_entry`, `error_code` non-throwing common subset | ISO standard (working draft N4860) |
