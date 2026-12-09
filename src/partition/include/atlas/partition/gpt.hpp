// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file gpt.hpp
/// @brief UEFI 2.10 §5 GUID Partition Table (GPT) reader, validator, and writer.

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/error.hpp"
#include "atlas/core/fixed_string.hpp"
#include "atlas/core/result.hpp"
#include "atlas/partition/mbr.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace atlas::partition
{

using guid_t = std::array<uint8_t, 16U>;

/// Apple HFS/HFS+ partition type GUID: 48465300-0000-11AA-AA11-00306543ECAC (on-disk LE mixed).
inline constexpr guid_t k_guid_apple_hfs_plus = {
    0x00U, 0x53U, 0x46U, 0x48U, 0x00U, 0x00U, 0xAAU, 0x11U,
    0xAAU, 0x11U, 0x00U, 0x30U, 0x65U, 0x43U, 0xECU, 0xACU,
};

/// Microsoft Basic Data (FAT/NTFS/exFAT): EBD0A0A2-B9E5-4433-87C0-68B6B72699C7.
inline constexpr guid_t k_guid_basic_data = {
    0xA2U, 0xA0U, 0xD0U, 0xEBU, 0xE5U, 0xB9U, 0x33U, 0x44U,
    0x87U, 0xC0U, 0x68U, 0xB6U, 0xB7U, 0x26U, 0x99U, 0xC7U,
};

/// Linux Filesystem Data: 0FC63DAF-8483-4772-8E79-3D69D8477DE4.
inline constexpr guid_t k_guid_linux_fs = {
    0xAFU, 0x3DU, 0xC6U, 0x0FU, 0x83U, 0x84U, 0x72U, 0x47U,
    0x8EU, 0x79U, 0x3DU, 0x69U, 0xD8U, 0x47U, 0x7DU, 0xE4U,
};

/// EFI System Partition: C12A7328-F81F-11D2-BA4B-00A0C93EC93B.
inline constexpr guid_t k_guid_efi_system = {
    0x28U, 0x73U, 0x2AU, 0xC1U, 0x1FU, 0xF8U, 0xD2U, 0x11U,
    0xBAU, 0x4BU, 0x00U, 0xA0U, 0xC9U, 0x3EU, 0xC9U, 0x3BU,
};

inline constexpr uint64_t k_gpt_first_usable_lba = 34U;
inline constexpr uint64_t k_gpt_backup_reserved_sectors = 33U;

/// Decoded GPT partition entry.
struct gpt_partition_entry
{
    guid_t type_guid{};
    guid_t unique_guid{};
    uint64_t first_lba{0U};
    uint64_t last_lba{0U};
    uint64_t attributes{0U};
    core::fixed_string<36U> name{};

    [[nodiscard]] constexpr uint64_t sector_count() const noexcept
    {
        return (last_lba >= first_lba) ? (last_lba - first_lba + 1U) : 0U;
    }

    [[nodiscard]] bool is_empty() const noexcept
    {
        for (uint8_t b : type_guid)
        {
            if (b != 0U)
            {
                return false;
            }
        }
        return true;
    }
};

/// Specification for writing a single-partition protective MBR + Primary/Backup GPT.
struct gpt_single_partition_spec
{
    guid_t type_guid{k_guid_basic_data};
    uint64_t first_lba{k_gpt_first_usable_lba};
    uint64_t sector_count{0U};
    std::string_view name{"Atlas"};
    uint64_t guid_seed{0x41544C4153000001ULL};
};

/// Scan GPT (primary LBA 1 with automatic CRC32-verified fallback to backup at last LBA).
/// Populates up to `out_entries.size()` non-empty entries and returns the count populated.
[[nodiscard]] core::result<std::size_t>
read_gpt_partitions(block::block_device& dev, std::span<gpt_partition_entry> out_entries,
                    bool* used_backup = nullptr) noexcept;

/// Find the first GPT partition matching `type_guid` (falls back to backup GPT if primary is
/// corrupt).
[[nodiscard]] core::result<partition_extent>
find_gpt_partition_by_type(block::block_device& dev, const guid_t& type_guid) noexcept;

/// Write protective MBR + Primary GPT + Backup GPT with one partition (requires explicit
/// authorization).
[[nodiscard]] core::error write_single_partition_gpt(block::block_device& dev,
                                                     const gpt_single_partition_spec& spec,
                                                     destructive_authorization auth) noexcept;

} // namespace atlas::partition
