// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/diskio_sdio.hpp"
#include "hal/sdio.hpp"

#include <gtest/gtest.h>

#include <array>

// ── fixture ──────────────────────────────────────────────────
class diskio_sdio_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ASSERT_EQ(elysium::hal::sdio_init(), elysium::hal::sdio_error::ok);
    }
};

// ── cases ────────────────────────────────────────────────────
TEST_F(diskio_sdio_test, zero_length_read_write_are_no_ops)
{
    elysium::fs::block_device* dev = elysium::fs::sdio_block_device();

    EXPECT_EQ(dev->read(0, nullptr, 0), 0);
    EXPECT_EQ(dev->write(0, nullptr, 0), 0);
}

TEST_F(diskio_sdio_test, null_buffers_fail_for_non_zero_transfers)
{
    elysium::fs::block_device* dev = elysium::fs::sdio_block_device();

    EXPECT_LT(dev->read(0, nullptr, 1), 0);
    EXPECT_LT(dev->write(0, nullptr, 1), 0);
}

TEST_F(diskio_sdio_test, offset_device_maps_logical_sectors_to_physical_sectors)
{
    static constexpr std::uint32_t k_offset = 32;
    elysium::fs::block_device* dev = elysium::fs::sdio_block_device_with_offset(k_offset);

    std::array<std::uint8_t, elysium::fs::k_sector_size> write_buf{};
    write_buf[0] = 0xa5;
    write_buf[elysium::fs::k_sector_size - 1] = 0x5a;
    ASSERT_EQ(dev->write(0, write_buf.data(), 1), 0);

    std::array<std::uint8_t, elysium::fs::k_sector_size> physical{};
    ASSERT_EQ(elysium::hal::sdio_read_block(k_offset, physical.data()),
              elysium::hal::sdio_error::ok);
    EXPECT_EQ(physical[0], 0xa5);
    EXPECT_EQ(physical[elysium::fs::k_sector_size - 1], 0x5a);

    physical.fill(0xff);
    ASSERT_EQ(elysium::hal::sdio_read_block(0, physical.data()), elysium::hal::sdio_error::ok);
    EXPECT_EQ(physical[0], 0u);
    EXPECT_EQ(physical[elysium::fs::k_sector_size - 1], 0u);
}

TEST_F(diskio_sdio_test, offset_device_reports_reduced_sector_count)
{
    static constexpr std::uint32_t k_offset = 32;
    elysium::fs::block_device* dev = elysium::fs::sdio_block_device_with_offset(k_offset);

    EXPECT_EQ(dev->sector_count(), 4096u - k_offset);
}

TEST_F(diskio_sdio_test, multi_block_read_rejects_physical_end_sector_overflow)
{
    elysium::fs::block_device* dev = elysium::fs::sdio_block_device();

    std::array<std::uint8_t, elysium::fs::k_sector_size> buf{};
    EXPECT_LT(dev->read(0xFFFFFFFEu, buf.data(), 3), 0);
}

TEST_F(diskio_sdio_test, multi_block_write_rejects_physical_end_sector_overflow)
{
    elysium::fs::block_device* dev = elysium::fs::sdio_block_device();

    std::array<std::uint8_t, elysium::fs::k_sector_size> buf{};
    EXPECT_LT(dev->write(0xFFFFFFFEu, buf.data(), 3), 0);
}

TEST_F(diskio_sdio_test, offset_multi_block_transfer_rejects_physical_end_sector_overflow)
{
    static constexpr std::uint32_t k_offset = 32;
    elysium::fs::block_device* dev = elysium::fs::sdio_block_device_with_offset(k_offset);

    std::array<std::uint8_t, elysium::fs::k_sector_size> buf{};
    EXPECT_LT(dev->read(0xFFFFFFDFu, buf.data(), 2), 0);
    EXPECT_LT(dev->write(0xFFFFFFDFu, buf.data(), 2), 0);
}
