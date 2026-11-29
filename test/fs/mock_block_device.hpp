// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file mock_block_device.hpp
/// @brief In-memory block device for filesystem tests.

// In-memory block device for testing the FAT filesystem driver.
//
// Simulates a small SD card with configurable sector count.
// Can inject I/O errors for error-path testing.

#include "fs/fat.hpp"

#include <vector>

// ── mocks ────────────────────────────────────────────────────
namespace elysium
{
namespace test
{
/// @brief Default test device size: 16384 sectors = 8MB, large enough for FAT16 (>4085 data
/// clusters).
static constexpr std::uint32_t k_default_test_sectors = 16384;

/// @brief Sector storage and injected errors.
struct mock_block_device_state
{
    std::vector<std::uint8_t> storage;
    std::uint32_t sector_count;
    /// @brief Inject read error at this sector (-1 = none).
    std::int32_t read_error_at;
    /// @brief Inject write error at this sector (-1 = none).
    std::int32_t write_error_at;
    bool fail_all_writes;
    std::uint32_t read_count;
    std::uint32_t write_count;
};

extern mock_block_device_state g_mock_disk;

/// @brief Initialize mock disk.
/// @param sectors Number of sectors.
void init_mock_disk(std::uint32_t sectors = k_default_test_sectors);

/// @brief Read mock.
/// @param sector Sector index.
/// @param buf Byte buffer.
/// @param count Number of sectors.
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t mock_read(std::uint32_t sector, std::uint8_t* buf, std::uint32_t count);

/// @brief Write mock.
/// @param sector Sector index.
/// @param buf Byte buffer.
/// @param count Number of sectors.
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t mock_write(std::uint32_t sector, const std::uint8_t* buf,
                                      std::uint32_t count);

/// @brief Return the number of sectors in the mock disk.
/// @return The number of sectors in the mock disk.
std::uint32_t mock_sector_count();

extern ::elysium::fs::block_device g_mock_block_dev;

} // namespace test
} // namespace elysium
