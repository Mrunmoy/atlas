// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/diskio_usb.hpp"
#include "hal/usb_msc.hpp"
#include "mock_registers.hpp"

#include <gtest/gtest.h>

#include <array>

// ── fixture ──────────────────────────────────────────────────
class diskio_usb_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        elysium::test::reset_mock_state();
        elysium::test::enable_mock_usb_msc_stick(4096);
        ASSERT_EQ(elysium::hal::usb_msc_init(), 0);
    }

    void TearDown() override
    {
        elysium::hal::usb_msc_deinit();
    }
};

// ── cases ────────────────────────────────────────────────────
TEST_F(diskio_usb_test, zero_length_read_write_are_no_ops)
{
    elysium::fs::block_device* dev = elysium::fs::usb_block_device();
    EXPECT_EQ(dev->read(0, nullptr, 0), 0);
    EXPECT_EQ(dev->write(0, nullptr, 0), 0);
}

TEST_F(diskio_usb_test, null_buffers_fail_for_non_zero_transfers)
{
    elysium::fs::block_device* dev = elysium::fs::usb_block_device();
    EXPECT_LT(dev->read(0, nullptr, 1), 0);
    EXPECT_LT(dev->write(0, nullptr, 1), 0);
}

TEST_F(diskio_usb_test, offset_device_maps_logical_sectors_to_physical_sectors)
{
    static constexpr std::uint32_t k_offset = 32;
    elysium::fs::block_device* dev = elysium::fs::usb_block_device_with_offset(k_offset);

    std::array<std::uint8_t, elysium::fs::k_sector_size> write_buf{};
    write_buf[0] = 0xa5;
    write_buf[elysium::fs::k_sector_size - 1] = 0x5a;
    ASSERT_EQ(dev->write(0, write_buf.data(), 1), 0);

    std::array<std::uint8_t, elysium::fs::k_sector_size> physical{};
    ASSERT_EQ(elysium::hal::usb_msc_read(k_offset, physical.data(), 1), 0);
    EXPECT_EQ(physical[0], 0xa5);
    EXPECT_EQ(physical[elysium::fs::k_sector_size - 1], 0x5a);
}

TEST_F(diskio_usb_test, offset_device_reports_reduced_sector_count)
{
    static constexpr std::uint32_t k_offset = 32;
    elysium::fs::block_device* dev = elysium::fs::usb_block_device_with_offset(k_offset);
    EXPECT_EQ(dev->sector_count(), 4096u - k_offset);
}

TEST_F(diskio_usb_test, multi_block_read_rejects_physical_end_sector_overflow)
{
    elysium::fs::block_device* dev = elysium::fs::usb_block_device();
    std::array<std::uint8_t, elysium::fs::k_sector_size> buf{};
    EXPECT_LT(dev->read(0xFFFFFFFEu, buf.data(), 3), 0);
}
