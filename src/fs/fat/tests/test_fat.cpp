// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/fat/fat_volume.hpp"
#include "atlas/sim/file_block_device.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace atlas::fat
{

namespace
{

TEST(FatVolume, MultipleIndependentVolumesCrudRenameTruncateReaddir)
{
    // Two independent FAT16 volumes (16,384 sectors = 8 MiB each)
    std::vector<uint8_t> buf_a(16384U * 512U, 0U);
    std::vector<uint8_t> buf_b(16384U * 512U, 0U);
    sim::span_ram_block_device dev_a(buf_a);
    sim::span_ram_block_device dev_b(buf_b);

    fat_volume vol_a(dev_a);
    fat_volume vol_b(dev_b);

    EXPECT_EQ(vol_a.format(partition::destructive_authorization{}),
              core::error::authorization_required);
    ASSERT_EQ(vol_a.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol_b.format(partition::destructive_authorization::authorize()), core::error::ok);

    ASSERT_EQ(vol_a.mount(), core::error::ok);
    ASSERT_EQ(vol_b.mount(), core::error::ok);

    ASSERT_EQ(vol_a.mkdir("/DOCS"), core::error::ok);
    auto h = vol_a.open("/DOCS/HELLO.TXT", fs::open_flags::read | fs::open_flags::write |
                                               fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    const std::string_view payload = "Atlas FAT16/32 caller-owned test payload!";
    auto wn = vol_a.write(
        h.value(), std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(payload.data()),
                                            payload.size()));
    ASSERT_TRUE(wn.has_value());
    EXPECT_EQ(wn.value(), payload.size());

    // Truncate to 11 bytes ("Atlas FAT16")
    ASSERT_EQ(vol_a.truncate(h.value(), 11U), core::error::ok);
    ASSERT_EQ(vol_a.close(h.value()), core::error::ok);

    // Rename across directories
    ASSERT_EQ(vol_a.rename("/DOCS/HELLO.TXT", "/RENAMED.TXT"), core::error::ok);

    // Verify vol_b is completely unaffected
    EXPECT_EQ(vol_b.stat("/RENAMED.TXT").err(), core::error::not_found);

    // Enumerate root of vol_a
    auto dh = vol_a.opendir("/");
    ASSERT_TRUE(dh.has_value());
    std::vector<std::string> names;
    fs::dir_entry ent{};
    while (true)
    {
        auto more = vol_a.readdir(dh.value(), ent);
        ASSERT_TRUE(more.has_value());
        if (!more.value())
        {
            break;
        }
        names.emplace_back(ent.name.view());
    }
    ASSERT_EQ(vol_a.closedir(dh.value()), core::error::ok);
    EXPECT_EQ(names.size(), 2U); // DOCS + RENAMED.TXT

    // Verify truncated content
    auto hr = vol_a.open("/RENAMED.TXT", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::array<uint8_t, 32> out{};
    auto rn = vol_a.read(hr.value(), out);
    ASSERT_TRUE(rn.has_value());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(out.data()), rn.value()), "Atlas FAT16");
    ASSERT_EQ(vol_a.close(hr.value()), core::error::ok);
}

TEST(FatVolume, BidirectionalInteropWithLinuxMkfsAndFsckVfat)
{
    if (std::system("command -v mkfs.vfat >/dev/null 2>&1 && command -v fsck.vfat >/dev/null 2>&1") !=
        0)
    {
        GTEST_SKIP() << "dosfstools (mkfs.vfat / fsck.vfat) not installed";
    }

    // Direction 1: Atlas formats FAT16 + writes files -> Linux fsck.vfat validates zero errors
    const char* atlas_img = "/tmp/atlas_fat_interop_out.img";
    std::remove(atlas_img);
    {
        sim::file_block_device dev;
        ASSERT_EQ(dev.open_or_create(atlas_img, 16384U, 512U, false), core::error::ok);
        fat_volume vol(dev);
        ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
        ASSERT_EQ(vol.mount(), core::error::ok);
        ASSERT_EQ(vol.mkdir("/LOGS"), core::error::ok);
        auto h = vol.open("/LOGS/BOOT.LOG", fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        const std::string_view msg = "Atlas FAT interop OK\n";
        ASSERT_TRUE(vol.write(h.value(),
                              std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(msg.data()),
                                                       msg.size()))
                        .has_value());
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }
    const int fsck_rc = std::system("fsck.vfat -n /tmp/atlas_fat_interop_out.img");
    std::remove(atlas_img);
    EXPECT_EQ(fsck_rc, 0) << "fsck.vfat reported errors on Atlas-formatted FAT image";

    // Direction 2: Linux mkfs.vfat creates FAT32 image -> Atlas mounts, writes, unmounts -> fsck.vfat validates
    const char* linux_img = "/tmp/atlas_fat32_linux_in.img";
    std::remove(linux_img);
    ASSERT_EQ(std::system("truncate -s 40M /tmp/atlas_fat32_linux_in.img && "
                          "mkfs.vfat -F 32 /tmp/atlas_fat32_linux_in.img >/dev/null 2>&1"),
              0);
    {
        sim::file_block_device dev;
        ASSERT_EQ(dev.open_or_create(linux_img, 0U, 512U, false), core::error::ok);
        fat_volume vol(dev);
        ASSERT_EQ(vol.mount(), core::error::ok);
        EXPECT_EQ(vol.capabilities().fs_name, "fat32");
        auto h = vol.open("/FROMATLS.TXT", fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        const std::string_view msg = "Written by Atlas onto Linux mkfs.vfat FAT32!\n";
        ASSERT_TRUE(vol.write(h.value(),
                              std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(msg.data()),
                                                       msg.size()))
                        .has_value());
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }
    const int fsck32_rc =
        std::system("fsck.vfat -n /tmp/atlas_fat32_linux_in.img >/dev/null 2>&1");
    std::remove(linux_img);
    EXPECT_EQ(fsck32_rc, 0) << "fsck.vfat reported errors after Atlas wrote to Linux FAT32 image";
}

TEST(FatVolume, VfatLongFileNamesAndFsckVfatValidation)
{
    const char* lfn_img = "/tmp/atlas_vfat_lfn_test.img";
    std::remove(lfn_img);
    {
        sim::file_block_device dev;
        ASSERT_EQ(dev.open_or_create(lfn_img, 16384U, 512U, false), core::error::ok);
        fat_volume vol(dev);
        ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
        ASSERT_EQ(vol.mount(), core::error::ok);
        EXPECT_GE(vol.capabilities().max_name_len, 63U);

        ASSERT_EQ(vol.mkdir("/Telemetry Archive 2026"), core::error::ok);

        const std::string_view f1 = "/Telemetry Archive 2026/sensor_reading_alpha.v1.json";
        const std::string_view f2 = "/Telemetry Archive 2026/sensor_reading_beta.v2.json";
        const std::string_view f3 = "/Telemetry Archive 2026/sensor_reading_gamma.v3.json";

        for (std::string_view p : {f1, f2, f3})
        {
            auto h = vol.open(p, fs::open_flags::read | fs::open_flags::write |
                                     fs::open_flags::create);
            ASSERT_TRUE(h.has_value()) << "Failed to create " << p;
            ASSERT_TRUE(vol.write(h.value(),
                                  std::span<const uint8_t>(
                                      reinterpret_cast<const uint8_t*>(p.data()), p.size()))
                            .has_value());
            ASSERT_EQ(vol.close(h.value()), core::error::ok);
        }

        // Case-insensitive lookup of long filename
        auto st = vol.stat("/telemetry archive 2026/SENSOR_READING_ALPHA.V1.JSON");
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st.value().size, f1.size());

        // Rename long name -> different long name, and unlink another (must not leave orphan LFN slots)
        ASSERT_EQ(vol.rename(f2, "/Telemetry Archive 2026/renamed_sensor_beta_final.json"),
                  core::error::ok);
        ASSERT_EQ(vol.unlink(f3), core::error::ok);

        // Verify readdir returns exact case-preserved long names
        auto dh = vol.opendir("/Telemetry Archive 2026");
        ASSERT_TRUE(dh.has_value());
        std::vector<std::string> names;
        fs::dir_entry ent{};
        while (true)
        {
            auto r = vol.readdir(dh.value(), ent);
            ASSERT_TRUE(r.has_value());
            if (!r.value())
            {
                break;
            }
            names.emplace_back(ent.name.view());
        }
        ASSERT_EQ(vol.closedir(dh.value()), core::error::ok);
        ASSERT_EQ(names.size(), 2U);
        EXPECT_EQ(names[0], "sensor_reading_alpha.v1.json");
        EXPECT_EQ(names[1], "renamed_sensor_beta_final.json");

        ASSERT_EQ(vol.unmount(), core::error::ok);
    }

    if (std::system("command -v fsck.vfat >/dev/null 2>&1") == 0)
    {
        const int fsck_rc = std::system("fsck.vfat -n /tmp/atlas_vfat_lfn_test.img");
        EXPECT_EQ(fsck_rc, 0) << "fsck.vfat reported LFN errors on Atlas VFAT image";
    }
    std::remove(lfn_img);
}

TEST(FatVolume, RenameCaseOnlyCrossDirDotDotAndCycleGuard)
{
    const char* img = "/tmp/atlas_vfat_rename_test.img";
    std::remove(img);
    {
        sim::file_block_device dev;
        ASSERT_EQ(dev.open_or_create(img, 16384U, 512U, false), core::error::ok);
        fat_volume vol(dev);
        ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
        ASSERT_EQ(vol.mount(), core::error::ok);

        // 1. Case-only rename updates on-disk LFN casing
        {
            auto h = vol.open("/ReportData.txt",
                              fs::open_flags::write | fs::open_flags::create |
                                  fs::open_flags::truncate);
            ASSERT_TRUE(h.has_value());
            const std::array<uint8_t, 4> d = {'t', 'e', 's', 't'};
            ASSERT_TRUE(vol.write(h.value(), d).has_value());
            ASSERT_EQ(vol.close(h.value()), core::error::ok);
        }
        ASSERT_EQ(vol.rename("/ReportData.txt", "/reportdata.txt"), core::error::ok);
        {
            auto dh = vol.opendir("/");
            ASSERT_TRUE(dh.has_value());
            bool found_lower = false;
            fs::dir_entry ent{};
            for (;;)
            {
                auto r = vol.readdir(dh.value(), ent);
                ASSERT_TRUE(r.has_value());
                if (!r.value())
                {
                    break;
                }
                if (ent.name.view() == "reportdata.txt")
                {
                    found_lower = true;
                }
            }
            ASSERT_EQ(vol.closedir(dh.value()), core::error::ok);
            EXPECT_TRUE(found_lower);
        }

        // 2. Cross-directory move updates ".." and rejects ancestor cycle & type mismatch
        ASSERT_EQ(vol.mkdir("/dirA"), core::error::ok);
        ASSERT_EQ(vol.mkdir("/dirA/sub"), core::error::ok);
        ASSERT_EQ(vol.mkdir("/dirB"), core::error::ok);

        // Moving /dirA into its own descendant /dirA/sub/cycle must fail with invalid_argument
        EXPECT_EQ(vol.rename("/dirA", "/dirA/sub/cycle"), core::error::invalid_argument);
        // Replacing a file with a directory (or vice versa) must fail
        EXPECT_EQ(vol.rename("/dirB", "/reportdata.txt"), core::error::not_a_directory);
        EXPECT_EQ(vol.rename("/reportdata.txt", "/dirB"), core::error::is_a_directory);

        // Valid cross-directory move: /dirA/sub -> /dirB/sub
        ASSERT_EQ(vol.rename("/dirA/sub", "/dirB/sub"), core::error::ok);
        EXPECT_FALSE(vol.stat("/dirA/sub").has_value());
        ASSERT_TRUE(vol.stat("/dirB/sub").has_value());

        ASSERT_EQ(vol.unmount(), core::error::ok);
    }

    if (std::system("command -v fsck.vfat >/dev/null 2>&1") == 0)
    {
        const int fsck_rc = std::system("fsck.vfat -n /tmp/atlas_vfat_rename_test.img");
        EXPECT_EQ(fsck_rc, 0) << "fsck.vfat reported errors after cross-dir rename / case-only rename";
    }
    std::remove(img);
}

} // namespace

} // namespace atlas::fat
