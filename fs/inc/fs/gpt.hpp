// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// Minimal GPT writer for removable HFS+ media (macOS interop).
// Writes protective MBR + primary/backup GPT with one Apple_HFS partition.
//
// Thread safety: none. Caller serializes block-device access.

#include "fs/types.hpp"

#include <cstdint>

namespace fs
{
// Apple partition type GUID 48465300-0000-11AA-AA11-00306543ECAC (on-disk bytes).
extern const std::uint8_t k_gpt_type_guid_apple_hfs_plus[16];

// Backup GPT entry array (32) + backup header (1). Primary usable starts at LBA 34.
static constexpr std::uint32_t k_gpt_backup_reserved_sectors = 33;
static constexpr std::uint32_t k_gpt_first_usable_lba = 34;

// Sector count used by HfsPlusVolume::format for a device of this size
// (4 KiB allocation blocks; full device, no artificial size cap).
std::uint32_t hfs_plus_formatted_sector_count(std::uint32_t device_sector_count);

// Write GPT covering [partitionFirstLba, partitionFirstLba + partitionSectorCount).
// `dev` must address the whole disk (logical sector 0 == physical LBA 0).
// Returns kFsOk, kFsErrInvalid, or kFsErrIo.
std::int32_t write_protective_gpt_for_hfs_plus(block_device* dev, std::uint32_t partition_first_lba,
                                          std::uint32_t partition_sector_count);

// Locate the first Apple_HFS GPT partition. Outputs starting LBA and length.
// Falls back to the backup header/entry array at the tail of the disk if
// the primary copy is unreadable or fails validation.
std::int32_t find_apple_hfs_partition(block_device* dev, std::uint32_t* first_lba,
                                   std::uint32_t* sector_count);

// Test-only: resets the per-process GUID format-sequence counter to 0,
// simulating a fresh boot (the counter is a plain static that would
// otherwise keep incrementing for the lifetime of one test binary run,
// unlike on real hardware where it is zeroed by every reset).
void reset_gpt_format_seq_for_test();

} // namespace fs
