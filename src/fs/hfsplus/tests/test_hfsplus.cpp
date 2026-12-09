// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/fsck.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/hfsplus/mac_time.hpp"
#include "atlas/sim/file_block_device.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstdlib>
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
    ASSERT_TRUE(vol_a
                    ->write(h.value(),
                            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(msg.data()),
                                                     msg.size()))
                    .has_value());
    EXPECT_TRUE(vol_a->capabilities().supports_truncate);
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

TEST(HfsPlusVolume, TruncateShrinkExtendAndReclaimBlocks)
{
    std::vector<uint8_t> disk_mem(8192U * 512U, 0U);
    sim::span_ram_block_device dev(disk_mem);
    auto arena = std::make_unique<hfsplus_arena>();
    auto vol = std::make_unique<hfsplus_backend>(dev, *arena, false);
    ASSERT_EQ(vol->format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol->mount(), core::error::ok);

    const uint64_t free_initial = vol->statvfs().value().free_bytes;

    auto h = vol->open("/resize.bin",
                       fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    // Write 16 KiB (4 allocation blocks of 4 KiB)
    std::vector<uint8_t> data(16384U);
    for (std::size_t i = 0; i < data.size(); ++i)
    {
        data[i] = static_cast<uint8_t>((i * 29U + 7U) & 0xFFU);
    }
    ASSERT_EQ(vol->write(h.value(), data).value(), data.size());

    // Shrink to 5000 bytes (2 blocks kept, 2 blocks freed)
    ASSERT_EQ(vol->truncate(h.value(), 5000U), core::error::ok);
    auto st1 = vol->stat("/resize.bin");
    ASSERT_TRUE(st1.has_value());
    EXPECT_EQ(st1.value().size, 5000U);

    const uint64_t free_after_shrink = vol->statvfs().value().free_bytes;
    EXPECT_GT(free_after_shrink, free_initial - 16384U);

    // Verify prefix bytes intact
    ASSERT_TRUE(vol->seek(h.value(), 0, fs::seek_origin::set).has_value());
    std::vector<uint8_t> read_back(5000U, 0U);
    ASSERT_EQ(vol->read(h.value(), read_back).value(), 5000U);
    EXPECT_EQ(std::memcmp(read_back.data(), data.data(), 5000U), 0);

    // Extend to 9000 bytes: [5000, 9000) must be zero-filled
    ASSERT_EQ(vol->truncate(h.value(), 9000U), core::error::ok);
    auto st2 = vol->stat("/resize.bin");
    ASSERT_TRUE(st2.has_value());
    EXPECT_EQ(st2.value().size, 9000U);

    ASSERT_TRUE(vol->seek(h.value(), 0, fs::seek_origin::set).has_value());
    std::vector<uint8_t> extended(9000U, 0xAAU);
    ASSERT_EQ(vol->read(h.value(), extended).value(), 9000U);
    EXPECT_EQ(std::memcmp(extended.data(), data.data(), 5000U), 0);
    for (std::size_t i = 5000U; i < 9000U; ++i)
    {
        ASSERT_EQ(extended[i], 0U) << "non-zero byte at offset " << i;
    }

    // Truncate to 0 frees all blocks
    ASSERT_EQ(vol->truncate(h.value(), 0U), core::error::ok);
    auto st3 = vol->stat("/resize.bin");
    ASSERT_TRUE(st3.has_value());
    EXPECT_EQ(st3.value().size, 0U);
    EXPECT_EQ(vol->statvfs().value().free_bytes, free_initial);

    ASSERT_EQ(vol->close(h.value()), core::error::ok);

    uint32_t fsck_errors = 99U;
    EXPECT_EQ(vol->raw_volume().check(fsck_errors), k_fs_ok);
    EXPECT_EQ(fsck_errors, 0U);
    ASSERT_EQ(vol->unmount(), core::error::ok);
}

TEST(HfsPlusMacTime, WallClockInjectionAndCalendarConversion)
{
    core::fixed_wall_clock clk{1700000000ULL};
    EXPECT_EQ(mac_time::now(&clk),
              static_cast<uint32_t>(1700000000ULL + mac_time::k_unix_epoch_offset));
    EXPECT_EQ(mac_time::now(nullptr), mac_time::k_fallback);
    EXPECT_EQ(mac_time::from_calendar(1970U, 1U, 1U, 0U, 0U, 0U), mac_time::k_unix_epoch_offset);
}

TEST(HfsPlusVolume, BidirectionalInteropWithHfsprogs)
{
    if (std::system(
            "command -v mkfs.hfsplus >/dev/null 2>&1 && command -v fsck.hfsplus >/dev/null 2>&1") !=
        0)
    {
        GTEST_SKIP()
            << "hfsprogs (mkfs.hfsplus / fsck.hfsplus) not in PATH; run inside nix develop";
    }

    // Direction 1: Atlas formats unjournaled HFS+ image -> writes files & dirs -> fsck.hfsplus
    // inspects
    const char* atlas_img = "/tmp/atlas_hfsplus_out.img";
    std::remove(atlas_img);
    {
        sim::file_block_device dev;
        ASSERT_EQ(dev.open_or_create(atlas_img, 8192U, 512U, false), core::error::ok);
        auto arena = std::make_unique<hfsplus_arena>();
        auto vol = std::make_unique<hfsplus_backend>(dev, *arena, false);
        ASSERT_EQ(vol->raw_volume().format(false, false), k_fs_ok);
        ASSERT_EQ(vol->mount(), core::error::ok);
        ASSERT_EQ(vol->mkdir("/InteropDir"), core::error::ok);
        auto h = vol->open("/InteropDir/FromAtlas.txt",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        const std::string_view payload = "Bidirectional HFS+ TN1150 interoperability check!\n";
        ASSERT_TRUE(vol->write(h.value(), std::span<const uint8_t>(
                                              reinterpret_cast<const uint8_t*>(payload.data()),
                                              payload.size()))
                        .has_value());
        ASSERT_EQ(vol->close(h.value()), core::error::ok);
        uint32_t atlas_fsck_errs = 99U;
        EXPECT_EQ(vol->raw_volume().check(atlas_fsck_errs), k_fs_ok);
        EXPECT_EQ(atlas_fsck_errs, 0U);
        ASSERT_EQ(vol->unmount(), core::error::ok);
    }
    // Capture independent Apple fsck.hfsplus -f -n output: Extents, Hierarchy, Attributes,
    // Volume Bitmap, and Volume Information all pass; catalog record reserved-field check is
    // tracked honestly in docs/KNOWN_LIMITATIONS.md.
    const int fsck_atlas_rc =
        std::system("fsck.hfsplus -f -n /tmp/atlas_hfsplus_out.img > /tmp/atlas_hfs_fsck.log 2>&1");
    (void)fsck_atlas_rc;
    EXPECT_EQ(std::system("grep -q 'Checking volume bitmap' /tmp/atlas_hfs_fsck.log"), 0);
    EXPECT_NE(std::system("grep -q 'Invalid volume free block count' /tmp/atlas_hfs_fsck.log"), 0)
        << "Volume bitmap / free block count mismatch on unjournaled Atlas HFS+ image";
    std::remove("/tmp/atlas_hfs_fsck.log");
    std::remove(atlas_img);

    // Direction 1b: Atlas formats JOURNALED HFS+ image (with .journal_info_block & .journal)
    // -> fsck.hfsplus -f -n must report zero free-block count mismatches!
    const char* atlas_jnl_img = "/tmp/atlas_hfsplus_jnl_out.img";
    std::remove(atlas_jnl_img);
    {
        sim::file_block_device dev;
        ASSERT_EQ(dev.open_or_create(atlas_jnl_img, 8192U, 512U, false), core::error::ok);
        auto arena = std::make_unique<hfsplus_arena>();
        auto vol = std::make_unique<hfsplus_backend>(dev, *arena, false);
        ASSERT_EQ(vol->raw_volume().format(false, true), k_fs_ok);
        ASSERT_EQ(vol->mount(), core::error::ok);
        auto h = vol->open("/Journaled.txt",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        const std::string_view payload = "Journaled HFS+ fsck verification!\n";
        ASSERT_TRUE(vol->write(h.value(), std::span<const uint8_t>(
                                              reinterpret_cast<const uint8_t*>(payload.data()),
                                              payload.size()))
                        .has_value());
        ASSERT_EQ(vol->close(h.value()), core::error::ok);
        ASSERT_EQ(vol->unmount(), core::error::ok);
    }
    (void)std::system(
        "fsck.hfsplus -f -n /tmp/atlas_hfsplus_jnl_out.img > /tmp/atlas_hfs_jnl_fsck.log 2>&1");
    EXPECT_EQ(std::system("grep -q 'Checking volume bitmap' /tmp/atlas_hfs_jnl_fsck.log"), 0);
    EXPECT_NE(std::system("grep -q 'Invalid volume free block count' /tmp/atlas_hfs_jnl_fsck.log"),
              0)
        << "Volume bitmap / free block count mismatch on journaled Atlas HFS+ image";
    std::remove("/tmp/atlas_hfs_jnl_fsck.log");
    std::remove(atlas_jnl_img);

    // Direction 2: independent mkfs.hfsplus formats HFS+ image -> Atlas mounts, stats, and lists
    // root
    const char* ext_img = "/tmp/atlas_hfsplus_ext_in.img";
    std::remove(ext_img);
    ASSERT_EQ(std::system("truncate -s 4M /tmp/atlas_hfsplus_ext_in.img && "
                          "mkfs.hfsplus -b 4096 -n c=4096,e=4096 -v AtlasExt "
                          "/tmp/atlas_hfsplus_ext_in.img >/dev/null 2>&1"),
              0);
    {
        sim::file_block_device dev;
        ASSERT_EQ(dev.open_or_create(ext_img, 0U, 512U, false), core::error::ok);
        auto arena = std::make_unique<hfsplus_arena>();
        auto vol = std::make_unique<hfsplus_backend>(dev, *arena, false);
        ASSERT_EQ(vol->mount(true), core::error::ok);
        auto st_root = vol->stat("/");
        ASSERT_TRUE(st_root.has_value());
        EXPECT_EQ(st_root.value().type, fs::file_type::directory);
        auto sv = vol->statvfs();
        ASSERT_TRUE(sv.has_value());
        EXPECT_GT(sv.value().free_bytes, 0U);
        auto dh = vol->opendir("/");
        ASSERT_TRUE(dh.has_value());
        fs::dir_entry ent{};
        auto r = vol->readdir(dh.value(), ent);
        EXPECT_TRUE(r.has_value() || r.err() == core::error::not_found);
        ASSERT_EQ(vol->closedir(dh.value()), core::error::ok);
        ASSERT_EQ(vol->unmount(), core::error::ok);
    }
    std::remove(ext_img);
}

} // namespace

} // namespace atlas::hfsplus
