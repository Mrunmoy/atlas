// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file mbr.hpp
/// @brief Master boot record partition lookup.

// Locate a FAT volume on a whole-disk block device (superfloppy or MBR).
//
// Thread safety: none. Caller serializes block-device access.

#include "fs/types.hpp"

#include <cstdint>

namespace elysium
{
namespace fs
{
/// @brief Find the first FAT volume on `dev` (logical sector 0 == physical LBA 0). Order: 1. If LBA
/// 0 looks like a FAT BPB, so first_lba is 0 and sector_count is the device
/// size. 2. Else if LBA 0 is an MBR, use the first
/// primary partition with a FAT type (0x01/04/06/0B/0C/0E) and non-zero length. Returns k_fs_ok,
/// k_fs_err_invalid, k_fs_err_io, k_fs_err_not_found, or k_fs_err_corrupt.
/// @param dev Block device.
/// @param first_lba First logical block.
/// @param sector_count Number of sectors.
// ── lookup ───────────────────────────────────────────────────
[[nodiscard]] std::int32_t find_first_fat_partition(block_device* dev, std::uint32_t* first_lba,
                                                    std::uint32_t* sector_count);

} // namespace fs
} // namespace elysium
