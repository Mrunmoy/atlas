// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/diskio_spi.hpp"
#include "hal/sd_spi.hpp"
#include "mock_registers.hpp"

#include <gtest/gtest.h>

#include <array>

// ── fixture ──────────────────────────────────────────────────
class diskio_spi_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        elysium::test::reset_mock_state();
        ASSERT_EQ(elysium::hal::sd_spi_init(), elysium::hal::sdio_error::ok);
    }
};

// ── cases ────────────────────────────────────────────────────
TEST_F(diskio_spi_test, zero_length_read_write_are_no_ops)
{
    elysium::fs::block_device* dev = elysium::fs::spi_block_device();

    EXPECT_EQ(dev->read(0, nullptr, 0), 0);
    EXPECT_EQ(dev->write(0, nullptr, 0), 0);
}

TEST_F(diskio_spi_test, null_buffers_fail_for_non_zero_transfers)
{
    elysium::fs::block_device* dev = elysium::fs::spi_block_device();

    EXPECT_LT(dev->read(0, nullptr, 1), 0);
    EXPECT_LT(dev->write(0, nullptr, 1), 0);
}

TEST_F(diskio_spi_test, offset_device_maps_logical_sectors_to_physical_sectors)
{
    static constexpr std::uint32_t k_offset = 32;
    elysium::fs::block_device* dev = elysium::fs::spi_block_device_with_offset(k_offset);

    std::array<std::uint8_t, 512> write_buf{};
    write_buf[0] = 0xa5;
    ASSERT_EQ(dev->write(0, write_buf.data(), 1), 0);

    ASSERT_EQ(elysium::test::g_sd_spi_write_block_calls.size(), 1u);
    EXPECT_EQ(elysium::test::g_sd_spi_write_block_calls[0].block, k_offset);
}

TEST_F(diskio_spi_test, offset_device_reports_reduced_sector_count)
{
    elysium::test::g_sd_spi_block_count = 100;
    elysium::fs::block_device* dev = elysium::fs::spi_block_device_with_offset(32);
    EXPECT_EQ(dev->sector_count(), 68u);
}
