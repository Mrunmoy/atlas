// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

// Locate FAT volumes via superfloppy BPB or MBR primary partitions.

#include "fs/mbr.hpp"

#include <cstring>

namespace elysium
{
namespace fs
{
// ── file-local ───────────────────────────────────────────────
namespace
{
std::uint16_t read_le16(const std::uint8_t* p)
{
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) |
                                      (static_cast<std::uint16_t>(p[1]) << 8));
}

std::uint32_t read_le32(const std::uint8_t* p)
{
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

bool has_boot_signature(const std::uint8_t* sector)
{
    return sector[510] == 0x55 && sector[511] == 0xAA;
}

bool is_power_of_two(std::uint8_t v)
{
    return v != 0 && (v & static_cast<std::uint8_t>(v - 1)) == 0;
}

// Heuristic aligned with Fat::mount BPB basics (not a full mount).
bool looks_like_fat_boot_sector(const std::uint8_t* sector)
{
    if (!has_boot_signature(sector))
    {
        return false;
    }

    const std::uint16_t bytes_per_sec = read_le16(sector + 11);
    const std::uint8_t sec_per_clus = sector[13];
    const std::uint8_t num_fats = sector[16];
    const std::uint16_t fat_sz16 = read_le16(sector + 22);
    const std::uint32_t fat_sz32 = read_le32(sector + 36);
    const std::uint32_t fat_size = (fat_sz16 != 0) ? fat_sz16 : fat_sz32;

    if (bytes_per_sec != k_sector_size || !is_power_of_two(sec_per_clus) || num_fats == 0 ||
        fat_size == 0)
    {
        return false;
    }

    // Reject a pure MBR that happens to have zeros in BPB-ish fields but
    // already failed fat_size==0 above. Require a jump or near-jump opcode
    // typical of FAT boot code.
    const std::uint8_t jump = sector[0];
    return jump == 0xEB || jump == 0xE9;
}

bool is_fat_partition_type(std::uint8_t type)
{
    switch (type)
    {
        case 0x01: // FAT12
        case 0x04: // FAT16 <32M
        case 0x06: // FAT16
        case 0x0B: // FAT32 CHS
        case 0x0C: // FAT32 LBA
        case 0x0E: // FAT16 LBA
            return true;
        default: return false;
    }
}
} // namespace

// ── lookup ───────────────────────────────────────────────────
std::int32_t find_first_fat_partition(block_device* dev, std::uint32_t* first_lba,
                                      std::uint32_t* sector_count)
{
    if (dev == nullptr || first_lba == nullptr || sector_count == nullptr || dev->read == nullptr ||
        dev->sector_count == nullptr)
    {
        return k_fs_err_invalid;
    }

    const std::uint32_t device_sectors = dev->sector_count();
    if (device_sectors == 0)
    {
        return k_fs_err_io;
    }

    alignas(4) std::uint8_t sector[k_sector_size];
    if (dev->read(0, sector, 1) != 0)
    {
        return k_fs_err_io;
    }

    if (looks_like_fat_boot_sector(sector))
    {
        *first_lba = 0;
        *sector_count = device_sectors;
        return k_fs_ok;
    }

    if (!has_boot_signature(sector))
    {
        return k_fs_err_not_found;
    }

    // MBR primary partition table at offset 446.
    for (int i = 0; i < 4; ++i)
    {
        const std::uint8_t* entry = sector + 446 + i * 16;
        const std::uint8_t type = entry[4];
        const std::uint32_t start = read_le32(entry + 8);
        const std::uint32_t count = read_le32(entry + 12);
        if (!is_fat_partition_type(type) || count == 0)
        {
            continue;
        }
        if (start >= device_sectors || count > device_sectors - start)
        {
            return k_fs_err_corrupt;
        }
        *first_lba = start;
        *sector_count = count;
        return k_fs_ok;
    }

    return k_fs_err_not_found;
}

} // namespace fs
} // namespace elysium
