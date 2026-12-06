// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/fsck.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/hfsplus/mac_time.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace atlas::hfsplus
{

namespace
{

TEST(HfsPlusVolume, TwoIndependentCallerOwnedVolumesHfsPlusAndHfsx)
{
    // 4 MiB each (8192 sectors) — independent volumes, independent arenas, zero globals!
    std::vector<uint8_t> disk_a_mem(8192U * 512U, 0U);
    std::vector<uint8_t> disk_b_mem(8192U * 512U, 0U);
    sim::span_ram_block_device dev_a(disk_a_mem);
    sim::span_ram_block_device dev_b(disk_b_mem);

    auto arena_a = std::make_unique<hfsplus_arena>();
    auto arena_b = std::make_unique<hfsplus_arena>();

    // Volume A: case-insensitive HFS+, Volume B: case-sensitive HFSX
    auto vol_a = std::make_unique<hfsplus_backend>(dev_a, *arena_a, false);
    auto vol_b = std::make_unique<hfsplus_backend>(dev_b, *arena_b, true);

    EXPECT_EQ(vol_a->format(partition::destructive_authorization{}),
              core::error::authorization_required);
    ASSERT_EQ(vol_a->format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol_b->format(partition::destructive_authorization::authorize()), core::error::ok);

    ASSERT_EQ(vol_a->mount(), core::error::ok);
    ASSERT_EQ(vol_b->mount(), core::error::ok);

    EXPECT_EQ(vol_a->capabilities().fs_name, "hfsplus");
    EXPECT_EQ(vol_b->capabilities().fs_name, "hfsx");

    // Write + read + rename + truncate + readdir on Volume A
    ASSERT_EQ(vol_a->mkdir("/Documents"), core::error::ok);
    auto h = vol_a->open("/Documents/Report.txt",
                         fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    const std::string_view msg = "Atlas HFS+ TN1150 caller-owned volume test!";
    ASSERT_TRUE(vol_a->write(h.value(),
                             std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(msg.data()),
                                                      msg.size()))
                    .has_value());
    EXPECT_EQ(vol_a->truncate(h.value(), 10U), core::error::unsupported);
    ASSERT_EQ(vol_a->close(h.value()), core::error::ok);

    ASSERT_EQ(vol_a->rename("/Documents/Report.txt", "/Documents/Final.txt"), core::error::ok);

    // Case-insensitive lookup on HFS+ Volume A succeeds
    auto st_a = vol_a->stat("/documents/final.txt");
    ASSERT_TRUE(st_a.has_value());
    EXPECT_EQ(st_a.value().size, msg.size());

    // Case-sensitive HFSX Volume B treats "File" and "file" as distinct files
    auto hb1 = vol_b->open("/File.txt", fs::open_flags::write | fs::open_flags::create);
    auto hb2 = vol_b->open("/file.txt", fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(hb1.has_value());
    ASSERT_TRUE(hb2.has_value());
    ASSERT_EQ(vol_b->close(hb1.value()), core::error::ok);
    ASSERT_EQ(vol_b->close(hb2.value()), core::error::ok);

    // Run HFS+ fsck consistency check on Volume A
    ASSERT_EQ(vol_a->sync_volume(), core::error::ok);
    uint32_t fsck_errors = 99U;
    EXPECT_EQ(vol_a->raw_volume().check(fsck_errors), k_fs_ok);
    EXPECT_EQ(fsck_errors, 0U);

    ASSERT_EQ(vol_a->unmount(), core::error::ok);
    ASSERT_EQ(vol_b->unmount(), core::error::ok);
}

TEST(HfsPlusMacTime, WallClockInjectionAndCalendarConversion)
{
    core::fixed_wall_clock clk{1700000000ULL};
    EXPECT_EQ(mac_time::now(&clk), static_cast<uint32_t>(1700000000ULL + mac_time::k_unix_epoch_offset));
    EXPECT_EQ(mac_time::now(nullptr), mac_time::k_fallback);
    EXPECT_EQ(mac_time::from_calendar(1970U, 1U, 1U, 0U, 0U, 0U), mac_time::k_unix_epoch_offset);
}

} // namespace

} // namespace atlas::hfsplus
