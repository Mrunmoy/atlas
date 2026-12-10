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
#include <set>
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
    // Independent Apple fsck.hfsplus -f -n must pass cleanly with zero errors/warnings.
    const int fsck_atlas_rc =
        std::system("fsck.hfsplus -f -n /tmp/atlas_hfsplus_out.img > /tmp/atlas_hfs_fsck.log 2>&1");
    EXPECT_EQ(fsck_atlas_rc, 0) << "fsck.hfsplus failed on unjournaled Atlas HFS+ image";
    EXPECT_EQ(std::system("grep -q 'appears to be OK' /tmp/atlas_hfs_fsck.log"), 0);
    EXPECT_NE(
        std::system("grep -q 'Reserved fields in the catalog record' /tmp/atlas_hfs_fsck.log"), 0);
    EXPECT_NE(std::system("grep -q 'Invalid volume free block count' /tmp/atlas_hfs_fsck.log"), 0)
        << "Volume bitmap / free block count mismatch on unjournaled Atlas HFS+ image";
    std::remove("/tmp/atlas_hfs_fsck.log");
    std::remove(atlas_img);

    // Direction 1b: Atlas formats JOURNALED HFS+ image (with .journal_info_block & .journal)
    // -> fsck.hfsplus -f -n must report zero warnings and zero free-block mismatches.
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
    const int fsck_jnl_rc = std::system(
        "fsck.hfsplus -f -n /tmp/atlas_hfsplus_jnl_out.img > /tmp/atlas_hfs_jnl_fsck.log 2>&1");
    EXPECT_EQ(fsck_jnl_rc, 0) << "fsck.hfsplus failed on journaled Atlas HFS+ image";
    EXPECT_EQ(std::system("grep -q 'appears to be OK' /tmp/atlas_hfs_jnl_fsck.log"), 0);
    EXPECT_NE(
        std::system("grep -q 'Reserved fields in the catalog record' /tmp/atlas_hfs_jnl_fsck.log"),
        0);
    EXPECT_NE(std::system("grep -q 'Invalid volume free block count' /tmp/atlas_hfs_jnl_fsck.log"),
              0)
        << "Volume bitmap / free block count mismatch on journaled Atlas HFS+ image";
    std::remove("/tmp/atlas_hfs_jnl_fsck.log");
    std::remove(atlas_jnl_img);

    // Direction 2: independent mkfs.hfsplus formats HFS+ image -> Atlas mounts RW, creates
    // directory + file, writes data, reads back, unmounts -> fsck.hfsplus -f -n passes cleanly.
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
        ASSERT_EQ(vol->mount(false), core::error::ok);
        auto st_root = vol->stat("/");
        ASSERT_TRUE(st_root.has_value());
        EXPECT_EQ(st_root.value().type, fs::file_type::directory);
        auto sv = vol->statvfs();
        ASSERT_TRUE(sv.has_value());
        EXPECT_GT(sv.value().free_bytes, 0U);

        ASSERT_EQ(vol->mkdir("/FromAtlasDir"), core::error::ok);
        auto h = vol->open("/FromAtlasDir/hello.txt",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        const std::string_view msg = "Written by Atlas onto mkfs.hfsplus volume!\n";
        auto wr = vol->write(
            h.value(),
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(msg.data()), msg.size()));
        ASSERT_TRUE(wr.has_value());
        EXPECT_EQ(wr.value(), msg.size());
        ASSERT_EQ(vol->close(h.value()), core::error::ok);

        auto hr = vol->open("/FromAtlasDir/hello.txt", fs::open_flags::read);
        ASSERT_TRUE(hr.has_value());
        std::array<uint8_t, 64> rbuf{};
        auto rd = vol->read(hr.value(), rbuf);
        ASSERT_TRUE(rd.has_value());
        EXPECT_EQ(rd.value(), msg.size());
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(rbuf.data()), rd.value()), msg);
        ASSERT_EQ(vol->close(hr.value()), core::error::ok);

        auto dh = vol->opendir("/");
        ASSERT_TRUE(dh.has_value());
        fs::dir_entry ent{};
        auto r = vol->readdir(dh.value(), ent);
        EXPECT_TRUE(r.has_value());
        ASSERT_EQ(vol->closedir(dh.value()), core::error::ok);
        ASSERT_EQ(vol->unmount(), core::error::ok);
    }
    const int fsck_ext_rc = std::system(
        "fsck.hfsplus -f -n /tmp/atlas_hfsplus_ext_in.img > /tmp/atlas_hfs_ext_fsck.log 2>&1");
    EXPECT_EQ(fsck_ext_rc, 0) << "fsck.hfsplus failed after Atlas RW writes on mkfs.hfsplus image";
    EXPECT_EQ(std::system("grep -q 'appears to be OK' /tmp/atlas_hfs_ext_fsck.log"), 0);
    std::remove("/tmp/atlas_hfs_ext_fsck.log");
    std::remove(ext_img);
}

TEST(HfsPlusVolume, MultiLeafLargeDirectoryReaddir)
{
    // 8 MiB volume so 260 files comfortably split catalog B-tree across multiple leaves.
    std::vector<uint8_t> mem(16384U * 512U, 0U);
    sim::span_ram_block_device dev(mem);
    auto arena = std::make_unique<hfsplus_arena>();
    auto vol = std::make_unique<hfsplus_backend>(dev, *arena, false);

    ASSERT_EQ(vol->raw_volume().format(false, false), k_fs_ok);
    ASSERT_EQ(vol->mount(), core::error::ok);
    ASSERT_EQ(vol->mkdir("/bigdir"), core::error::ok);

    constexpr int k_num_files = 260;
    for (int i = 0; i < k_num_files; ++i)
    {
        char path[64]{};
        std::snprintf(path, sizeof(path), "/bigdir/entry_%04d.dat", i);
        auto h = vol->open(path, fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value()) << "failed at i=" << i;
        ASSERT_EQ(vol->close(h.value()), core::error::ok);
    }

    auto dh = vol->opendir("/bigdir");
    ASSERT_TRUE(dh.has_value());
    std::set<std::string> seen;
    for (;;)
    {
        fs::dir_entry ent{};
        auto r = vol->readdir(dh.value(), ent);
        ASSERT_TRUE(r.has_value());
        if (!r.value())
        {
            break;
        }
        seen.emplace(ent.name.view());
    }
    ASSERT_EQ(vol->closedir(dh.value()), core::error::ok);
    EXPECT_EQ(seen.size(), static_cast<std::size_t>(k_num_files));

    uint32_t fsck_errs = 99U;
    EXPECT_EQ(vol->raw_volume().check(fsck_errs), k_fs_ok);
    EXPECT_EQ(fsck_errs, 0U);
    ASSERT_EQ(vol->unmount(), core::error::ok);
}

TEST(HfsPlusVolume, OverflowExtentPartialTruncateAndFsck)
{
    std::vector<uint8_t> mem(8192U * 512U, 0U);
    sim::span_ram_block_device dev(mem);
    auto arena = std::make_unique<hfsplus_arena>();
    auto vol = std::make_unique<hfsplus_backend>(dev, *arena, false);

    ASSERT_EQ(vol->raw_volume().format(false, true), k_fs_ok);
    ASSERT_EQ(vol->mount(), core::error::ok);

    // Interleave 1-block (4 KiB) writes between /target and /interleave so /target gets 12
    // non-contiguous extents (8 inline + 4 in the Extents Overflow B-tree).
    auto ha =
        vol->open("/target", fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    auto hb = vol->open("/interleave",
                        fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(ha.has_value());
    ASSERT_TRUE(hb.has_value());

    constexpr std::uint32_t k_blk = 4096U;
    constexpr int k_extents = 12;
    std::array<uint8_t, k_blk> block_buf{};
    for (int i = 0; i < k_extents; ++i)
    {
        block_buf.fill(static_cast<uint8_t>(0x10 + i));
        auto wa = vol->write(ha.value(), block_buf);
        ASSERT_TRUE(wa.has_value());
        ASSERT_EQ(wa.value(), k_blk);

        block_buf.fill(static_cast<uint8_t>(0xA0 + i));
        auto wb = vol->write(hb.value(), block_buf);
        ASSERT_TRUE(wb.has_value());
        ASSERT_EQ(wb.value(), k_blk);
    }
    ASSERT_EQ(vol->close(hb.value()), core::error::ok);

    // 1. Partial shrink still spanning into Extents Overflow B-tree (12 -> 10 blocks).
    const auto sv_before = vol->statvfs();
    ASSERT_TRUE(sv_before.has_value());
    ASSERT_EQ(vol->truncate(ha.value(), 10U * k_blk), core::error::ok);
    const auto sv_after_10 = vol->statvfs();
    ASSERT_TRUE(sv_after_10.has_value());
    EXPECT_EQ(sv_after_10.value().free_bytes, sv_before.value().free_bytes + 2U * k_blk);

    // Verify all 10 surviving blocks read back intact.
    for (int i = 0; i < 10; ++i)
    {
        ASSERT_TRUE(vol->seek(ha.value(), static_cast<int64_t>(i) * k_blk, fs::seek_origin::set)
                        .has_value());
        std::array<uint8_t, k_blk> rbuf{};
        auto rd = vol->read(ha.value(), rbuf);
        ASSERT_TRUE(rd.has_value());
        EXPECT_EQ(rd.value(), k_blk);
        EXPECT_EQ(rbuf[0], static_cast<uint8_t>(0x10 + i));
        EXPECT_EQ(rbuf[k_blk - 1], static_cast<uint8_t>(0x10 + i));
    }
    uint32_t errs = 99U;
    EXPECT_EQ(vol->raw_volume().check(errs), k_fs_ok);
    EXPECT_EQ(errs, 0U);

    // 2. Shrink from overflow down into inline extents (10 -> 5 blocks).
    ASSERT_EQ(vol->truncate(ha.value(), 5U * k_blk), core::error::ok);
    const auto sv_after_5 = vol->statvfs();
    ASSERT_TRUE(sv_after_5.has_value());
    EXPECT_EQ(sv_after_5.value().free_bytes, sv_after_10.value().free_bytes + 5U * k_blk);
    for (int i = 0; i < 5; ++i)
    {
        ASSERT_TRUE(vol->seek(ha.value(), static_cast<int64_t>(i) * k_blk, fs::seek_origin::set)
                        .has_value());
        std::array<uint8_t, k_blk> rbuf{};
        auto rd = vol->read(ha.value(), rbuf);
        ASSERT_TRUE(rd.has_value());
        EXPECT_EQ(rbuf[0], static_cast<uint8_t>(0x10 + i));
    }
    errs = 99U;
    EXPECT_EQ(vol->raw_volume().check(errs), k_fs_ok);
    EXPECT_EQ(errs, 0U);

    // 3. Shrink to 0 bytes.
    ASSERT_EQ(vol->truncate(ha.value(), 0U), core::error::ok);
    const auto sv_after_0 = vol->statvfs();
    ASSERT_TRUE(sv_after_0.has_value());
    EXPECT_EQ(sv_after_0.value().free_bytes, sv_after_5.value().free_bytes + 5U * k_blk);
    ASSERT_EQ(vol->close(ha.value()), core::error::ok);

    errs = 99U;
    EXPECT_EQ(vol->raw_volume().check(errs), k_fs_ok);
    EXPECT_EQ(errs, 0U);
    ASSERT_EQ(vol->unmount(), core::error::ok);
}

TEST(HfsPlusVolume, FragmentedMultiExtentGrowAndSeekPastEofZeroFill)
{
    // Small 2 MiB volume so we can fragment all user blocks into 1-block holes cleanly.
    std::vector<uint8_t> mem(4096U * 512U, 0U);
    sim::span_ram_block_device dev(mem);
    auto arena = std::make_unique<hfsplus_arena>();
    auto vol = std::make_unique<hfsplus_backend>(dev, *arena, false);

    ASSERT_EQ(vol->raw_volume().format(false, false), k_fs_ok);
    ASSERT_EQ(vol->mount(), core::error::ok);

    // Fill the volume with 1-block files containing non-zero pattern (0xEE) so reclaimed blocks
    // have dirty non-zero bytes on disk.
    constexpr std::uint32_t k_blk = 4096U;
    std::array<uint8_t, k_blk> dirty{};
    dirty.fill(0xEEu);

    int created = 0;
    for (int i = 0; i < 600; ++i)
    {
        char path[32]{};
        std::snprintf(path, sizeof(path), "/f%03d", i);
        auto h = vol->open(path, fs::open_flags::write | fs::open_flags::create);
        if (!h.has_value())
        {
            break;
        }
        auto wr = vol->write(h.value(), dirty);
        ASSERT_EQ(vol->close(h.value()), core::error::ok);
        if (!wr.has_value())
        {
            (void)vol->unlink(path);
            break;
        }
        ++created;
    }
    ASSERT_GE(created, 20);

    // Delete every even-numbered file so free space consists ONLY of isolated 1-block holes.
    for (int i = 0; i < created; i += 2)
    {
        char path[32]{};
        std::snprintf(path, sizeof(path), "/f%03d", i);
        ASSERT_EQ(vol->unlink(path), core::error::ok);
    }

    // Create a new file, seek past EOF (0 -> 3 * 4096 + 123), and write 5000 bytes in one shot.
    // This requires 5 blocks allocated across fragmented 1-block holes AND zero-filling the
    // [0, 3*4096+123) gap over previously 0xEE-filled blocks!
    auto h = vol->open("/frag.bin",
                       fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    constexpr std::uint32_t k_gap = 3U * k_blk + 123U;
    ASSERT_TRUE(
        vol->seek(h.value(), static_cast<int64_t>(k_gap), fs::seek_origin::set).has_value());

    std::vector<uint8_t> payload(5000U, 0x42u);
    auto wr = vol->write(h.value(), payload);
    ASSERT_TRUE(wr.has_value()) << "fragmented multi-extent grow_fork() failed";
    EXPECT_EQ(wr.value(), payload.size());

    // Read back from offset 0: gap must be strictly zeroed, payload must be 0x42.
    ASSERT_TRUE(vol->seek(h.value(), 0, fs::seek_origin::set).has_value());
    std::vector<uint8_t> readback(k_gap + payload.size(), 0xAAu);
    auto rd = vol->read(h.value(), readback);
    ASSERT_TRUE(rd.has_value());
    EXPECT_EQ(rd.value(), readback.size());
    for (std::size_t i = 0; i < k_gap; ++i)
    {
        ASSERT_EQ(readback[i], 0x00u) << "non-zero stale byte in seek-past-EOF gap at " << i;
    }
    for (std::size_t i = 0; i < payload.size(); ++i)
    {
        ASSERT_EQ(readback[k_gap + i], 0x42u) << "payload mismatch at " << i;
    }

    ASSERT_EQ(vol->close(h.value()), core::error::ok);
    uint32_t errs = 99U;
    EXPECT_EQ(vol->raw_volume().check(errs), k_fs_ok);
    EXPECT_EQ(errs, 0U);
    ASSERT_EQ(vol->unmount(), core::error::ok);
}

TEST(HfsPlusVolume, EightKiBAllocationBlockJournaledWrite)
{
    // Part 1 (host-independent): Exercise allocation_bitmap + journal directly with 8 KiB
    // allocation blocks (pre-fix: allocation.cpp:254,311 returned k_fs_err_corrupt because
    // k_bitmap_window_bytes was 4096 and (4096 % 8192) != 0).
    constexpr std::uint32_t k_blk_8k = 8192U;
    constexpr std::uint32_t k_total_blocks = 128U;
    std::vector<uint8_t> mem(static_cast<std::size_t>(k_total_blocks) * k_blk_8k, 0U);
    sim::span_ram_block_device dev(mem);
    auto arena = std::make_unique<hfsplus_arena>();

    block_io io{};
    io.bind(&dev, k_blk_8k, 0U, arena.get());
    io.set_total_blocks(k_total_blocks);

    fork_data alloc_fork{};
    alloc_fork.logical_size = k_blk_8k;
    alloc_fork.total_blocks = 1U;
    alloc_fork.extents[0].start_block = 1U;
    alloc_fork.extents[0].block_count = 1U;

    std::array<std::uint8_t, k_blk_8k> jnl_stage{};
    journal jnl{};
    const std::uint64_t jnl_off = 10ULL * k_blk_8k;
    const std::uint64_t jnl_size = 16ULL * k_blk_8k;
    jnl.bind_apple(&io, 9U, jnl_stage.data(), jnl_off, jnl_size);
    ASSERT_EQ(jnl.create_empty(), k_fs_ok);

    allocation_bitmap bmp{};
    bmp.bind(&io, &alloc_fork, k_total_blocks);
    ASSERT_EQ(bmp.zero_all(), k_fs_ok);
    bmp.set_journal(&jnl);

    ASSERT_EQ(jnl.begin(), k_fs_ok);
    ASSERT_EQ(bmp.set_range(20U, 5U), k_fs_ok);
    ASSERT_EQ(bmp.flush(), k_fs_ok);
    // Force a fresh window reload while still inside the transaction to exercise ensure_window().
    bmp.discard_window();
    EXPECT_TRUE(bmp.is_used(20U));
    EXPECT_TRUE(bmp.is_used(24U));
    EXPECT_FALSE(bmp.is_used(25U));
    ASSERT_EQ(jnl.commit(), k_fs_ok);

    // Reload after commit and verify persistence on 8 KiB blocks.
    ASSERT_EQ(bmp.load(), k_fs_ok);
    EXPECT_EQ(bmp.free_count(), k_total_blocks - 5U);
    for (std::uint32_t b = 20U; b < 25U; ++b)
    {
        EXPECT_TRUE(bmp.is_used(b));
    }

    // Part 2 (when hfsprogs is available): End-to-end 8 KiB allocation-block volume formatted by
    // mkfs.hfsplus -b 8192 -> Atlas RW mount -> write -> check -> unmount -> fsck.hfsplus.
    // (Note: mkfs.hfsplus -J sets kJIJournalNeedInitMask with an uninitialized journal header,
    // which Atlas safely mounts read-only; Part 1 above exercises the 8 KiB journaled bitmap path.)
    if (std::system("command -v mkfs.hfsplus >/dev/null 2>&1 && "
                    "command -v fsck.hfsplus >/dev/null 2>&1") == 0)
    {
        const char* img8k = "/tmp/atlas_hfsplus_8k.img";
        std::remove(img8k);
        ASSERT_EQ(std::system("truncate -s 8M /tmp/atlas_hfsplus_8k.img && "
                              "mkfs.hfsplus -b 8192 -n c=4096,e=4096 -v Atlas8K "
                              "/tmp/atlas_hfsplus_8k.img >/dev/null 2>&1"),
                  0);
        {
            sim::file_block_device fdev;
            ASSERT_EQ(fdev.open_or_create(img8k, 0U, 512U, false), core::error::ok);
            auto arena8 = std::make_unique<hfsplus_arena>();
            auto vol8 = std::make_unique<hfsplus_backend>(fdev, *arena8, false);
            ASSERT_EQ(vol8->mount(false), core::error::ok);
            ASSERT_EQ(vol8->mkdir("/dir8k"), core::error::ok);
            auto h = vol8->open("/dir8k/test8k.bin", fs::open_flags::read | fs::open_flags::write |
                                                         fs::open_flags::create);
            ASSERT_TRUE(h.has_value());
            std::vector<uint8_t> data(20000U);
            for (std::size_t i = 0; i < data.size(); ++i)
            {
                data[i] = static_cast<uint8_t>((i * 31U) & 0xFFU);
            }
            auto wr = vol8->write(h.value(), data);
            ASSERT_TRUE(wr.has_value());
            EXPECT_EQ(wr.value(), data.size());
            ASSERT_EQ(vol8->close(h.value()), core::error::ok);
            uint32_t errs = 99U;
            EXPECT_EQ(vol8->raw_volume().check(errs), k_fs_ok);
            EXPECT_EQ(errs, 0U);
            ASSERT_EQ(vol8->unmount(), core::error::ok);
        }
        const int rc8k = std::system(
            "fsck.hfsplus -f -n /tmp/atlas_hfsplus_8k.img > /tmp/atlas_hfs_8k_fsck.log 2>&1");
        EXPECT_EQ(rc8k, 0) << "fsck.hfsplus failed on 8 KiB image";
        std::remove("/tmp/atlas_hfs_8k_fsck.log");
        std::remove(img8k);
    }
}

} // namespace

} // namespace atlas::hfsplus
