// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// Locate a FAT volume on a whole-disk block device (superfloppy or MBR).
//
// Thread safety: none. Caller serializes block-device access.

#include "fs/types.hpp"

#include <cstdint>

namespace fs
{
// Find the first FAT volume on `dev` (logical sector 0 == physical LBA 0).
//
// Order:
//   1. If LBA 0 looks like a FAT BPB → firstLba=0, sectorCount=device size.
//   2. Else if LBA 0 is an MBR → first primary partition with a FAT type
//      (0x01/04/06/0B/0C/0E) and non-zero length.
//
// Returns kFsOk, kFsErrInvalid, kFsErrIo, kFsErrNotFound, or kFsErrCorrupt.
std::int32_t find_first_fat_partition(block_device* dev, std::uint32_t* first_lba,
                                   std::uint32_t* sector_count);

} // namespace fs
