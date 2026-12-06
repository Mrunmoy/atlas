// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file mbr.hpp
/// @brief MBR partition table parsing, superfloppy FAT detection, and protective MBR writing.

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/error.hpp"
#include "atlas/core/result.hpp"

#include <array>
#include <cstdint>

namespace atlas::partition
{

/// Explicit authorization token required before any destructive partition-table write.
struct destructive_authorization
{
    bool confirmed{false};

    [[nodiscard]] static constexpr destructive_authorization authorize() noexcept
    {
        return destructive_authorization{.confirmed = true};
    }
};

/// Decoded MBR primary partition entry (4 entries per MBR).
struct mbr_entry
{
    uint8_t boot_indicator{0U};
    uint8_t type{0U};
    uint32_t first_lba{0U};
    uint32_t sector_count{0U};

    [[nodiscard]] constexpr bool active() const noexcept
    {
        return type != 0U && sector_count != 0U;
    }

    [[nodiscard]] constexpr bool is_fat_type() const noexcept
    {
        return type == 0x01U || type == 0x04U || type == 0x06U || type == 0x0BU ||
               type == 0x0CU || type == 0x0EU;
    }

    [[nodiscard]] constexpr bool is_gpt_protective() const noexcept
    {
        return type == 0xEEU;
    }
};

/// Result of scanning an MBR or superfloppy FAT boot sector.
struct mbr_table
{
    std::array<mbr_entry, 4U> entries{};
    bool is_superfloppy_fat{false};
};

/// Partition extent (64-bit LBA start and sector count).
struct partition_extent
{
    uint64_t first_lba{0U};
    uint64_t sector_count{0U};
};

/// Inspect LBA 0 of `dev` and parse either a superfloppy FAT BPB or a 4-entry MBR.
[[nodiscard]] core::result<mbr_table> read_mbr(block::block_device& dev) noexcept;

/// Locate the first FAT volume on `dev` (superfloppy at LBA 0 or first FAT primary MBR partition).
[[nodiscard]] core::result<partition_extent> find_first_fat_partition(
    block::block_device& dev) noexcept;

/// Write a standard UEFI protective MBR (type 0xEE covering disk) to LBA 0.
[[nodiscard]] core::error write_protective_mbr(block::block_device& dev,
                                               destructive_authorization auth) noexcept;

} // namespace atlas::partition
