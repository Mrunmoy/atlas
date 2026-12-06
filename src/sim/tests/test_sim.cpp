// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/block/device_manager.hpp"
#include "atlas/sim/fault_block_device.hpp"
#include "atlas/sim/file_block_device.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/sim/sim_raw_flash.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstdio>

namespace atlas::sim
{

namespace
{

TEST(SimRamBlock, ReadWriteBoundsAndPartitionWindow)
{
    static_ram_block_device<16U> disk;
    EXPECT_EQ(disk.info().sector_count, 16U);
    EXPECT_EQ(disk.info().sector_size, 512U);

    block::partition_block_device part(disk, 4U, 8U);
    EXPECT_EQ(part.info().sector_count, 8U);

    std::array<uint8_t, 512> wbuf{};
    wbuf.fill(0xA5U);
    ASSERT_EQ(part.write_sectors(2U, 1U, wbuf), core::error::ok);

    // Verify mapped to parent LBA 6
    std::array<uint8_t, 512> rbuf{};
    ASSERT_EQ(disk.read_sectors(6U, 1U, rbuf), core::error::ok);
    EXPECT_EQ(rbuf, wbuf);

    // Out-of-bounds partition access rejected
    EXPECT_EQ(part.read_sectors(8U, 1U, rbuf), core::error::out_of_range);
}

TEST(SimDeviceManager, RegisterLookupUnregister)
{
    static_ram_block_device<4U> d0;
    static_ram_block_device<4U> d1;
    block::device_manager<2U> mgr;

    ASSERT_EQ(mgr.register_device("sd0", d0), core::error::ok);
    ASSERT_EQ(mgr.register_device("sd1", d1), core::error::ok);
    EXPECT_EQ(mgr.register_device("sd0", d0), core::error::already_exists);
    EXPECT_EQ(mgr.register_device("sd2", d0), core::error::pool_exhausted);
    EXPECT_EQ(mgr.find("sd0"), &d0);
    EXPECT_EQ(mgr.find("sd1"), &d1);
    ASSERT_EQ(mgr.unregister_device("sd0"), core::error::ok);
    EXPECT_EQ(mgr.find("sd0"), nullptr);
}

TEST(SimFaultBlock, LatencyRemovalCorruptionPartialAndPowerCut)
{
    static_ram_block_device<16U> backing;
    core::steady_stub_clock clk{0U};
    fault_block_device<16U> dev(backing, &clk);
    dev.config().read_latency_us = 250U;
    dev.config().write_latency_us = 1000U;
    dev.config().volatile_write_cache = true;

    std::array<uint8_t, 512> s0{};
    std::array<uint8_t, 512> s1{};
    std::array<uint8_t, 512> out{};
    s0.fill(0x11U);
    s1.fill(0x22U);

    // Unsynced writes visible before power cut, lost on power cut
    ASSERT_EQ(dev.write_sectors(0U, 1U, s0), core::error::ok);
    ASSERT_EQ(dev.write_sectors(1U, 1U, s1), core::error::ok);
    EXPECT_EQ(clk.now_us(), 2000U);
    EXPECT_EQ(dev.staged_write_count(), 2U);

    ASSERT_EQ(dev.read_sectors(1U, 1U, out), core::error::ok);
    EXPECT_EQ(out[0], 0x22U);

    // Power cut keeping only 1 write in reverse order -> LBA 1 survives, LBA 0 lost!
    dev.trigger_power_cut(1U, true);
    ASSERT_EQ(dev.read_sectors(0U, 1U, out), core::error::ok);
    EXPECT_EQ(out[0], 0x00U);
    ASSERT_EQ(dev.read_sectors(1U, 1U, out), core::error::ok);
    EXPECT_EQ(out[0], 0x22U);

    // Corruption injection
    dev.config().corrupt_read_lba = 1U;
    dev.config().corrupt_byte_offset = 0U;
    dev.config().corrupt_xor_mask = 0x80U;
    ASSERT_EQ(dev.read_sectors(1U, 1U, out), core::error::ok);
    EXPECT_EQ(out[0], static_cast<uint8_t>(0x22U ^ 0x80U));
    dev.config().corrupt_read_lba = UINT64_MAX;

    // Partial write (torn sector)
    dev.config().volatile_write_cache = false;
    dev.config().partial_write_bytes = 64U;
    EXPECT_EQ(dev.write_sectors(0U, 1U, s0), core::error::partial_transfer);
    ASSERT_EQ(backing.read_sectors(0U, 1U, out), core::error::ok);
    EXPECT_EQ(out[63], 0x11U);
    EXPECT_EQ(out[64], 0x00U);

    // Unexpected device removal
    dev.set_removed(true);
    EXPECT_FALSE(dev.is_present());
    EXPECT_EQ(dev.read_sectors(0U, 1U, out), core::error::device_removed);
}

TEST(SimNorFlash, EnforcesOneToZeroPhysicsAndWearCounters)
{
    static_nor_flash<4U, 256U> flash;
    std::array<uint8_t, 16> data{};
    data.fill(0xF0U);
    ASSERT_EQ(flash.program(0U, 0U, data), core::error::ok);

    // Trying to set cleared bits back to 1 without erase must fail
    data.fill(0xFFU);
    EXPECT_EQ(flash.program(0U, 0U, data), core::error::io_error);

    // Clearing additional bits succeeds
    data.fill(0xA0U);
    ASSERT_EQ(flash.program(0U, 0U, data), core::error::ok);

    // Erase resets to 0xFF and increments wear counter
    ASSERT_EQ(flash.erase(0U), core::error::ok);
    EXPECT_EQ(flash.erase_count(0U), 1U);
    data.fill(0xFFU);
    ASSERT_EQ(flash.program(0U, 0U, data), core::error::ok);
}

TEST(SimFileBlock, SparseLargeCapacityDisk)
{
    const char* path = "/tmp/atlas_test_sparse_disk.img";
    std::remove(path);

    {
        file_block_device img;
        // 1 GiB sparse image (2,097,152 sectors) using near-zero physical disk blocks
        ASSERT_EQ(img.open_or_create(path, 2097152ULL, 512U, false), core::error::ok);
        std::array<uint8_t, 512> wbuf{};
        wbuf.fill(0x5AU);
        ASSERT_EQ(img.write_sectors(2000000ULL, 1U, wbuf), core::error::ok);
        ASSERT_EQ(img.sync(), core::error::ok);

        std::array<uint8_t, 512> rbuf{};
        ASSERT_EQ(img.read_sectors(2000000ULL, 1U, rbuf), core::error::ok);
        EXPECT_EQ(rbuf, wbuf);

        // Unwritten sparse sector reads as zero
        ASSERT_EQ(img.read_sectors(100ULL, 1U, rbuf), core::error::ok);
        EXPECT_EQ(rbuf[0], 0U);
    }
    std::remove(path);
}

} // namespace

} // namespace atlas::sim
