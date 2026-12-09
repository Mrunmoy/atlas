// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/block/block_device.hpp"
#include "atlas/core/byte_order.hpp"
#include "atlas/partition/gpt.hpp"
#include "atlas/partition/mbr.hpp"
#include "atlas/sim/file_block_device.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstdlib>

namespace atlas::partition
{

namespace
{

TEST(PartitionMbr, RejectsUnauthorizedDestructiveWrite)
{
    sim::static_ram_block_device<128U> disk;
    EXPECT_EQ(write_protective_mbr(disk, destructive_authorization{}),
              core::error::authorization_required);
    EXPECT_EQ(write_protective_mbr(disk, destructive_authorization::authorize()), core::error::ok);

    auto tbl = read_mbr(disk);
    ASSERT_TRUE(tbl.has_value());
    EXPECT_FALSE(tbl.value().is_superfloppy_fat);
    EXPECT_TRUE(tbl.value().entries[0].is_gpt_protective());
    EXPECT_EQ(tbl.value().entries[0].first_lba, 1U);
    EXPECT_EQ(tbl.value().entries[0].sector_count, 127U);
}

TEST(PartitionMbr, DetectsSuperfloppyAndPrimaryFat)
{
    sim::static_ram_block_device<256U> disk;
    std::array<uint8_t, 512> sec{};
    sec[0] = 0xEBU;
    sec[1] = 0x3CU;
    sec[2] = 0x90U;
    ASSERT_EQ(core::store_le16(sec, 11U, 512U), core::error::ok);
    sec[13] = 1U;
    ASSERT_EQ(core::store_le16(sec, 14U, 1U), core::error::ok);
    sec[16] = 2U;
    ASSERT_EQ(core::store_le16(sec, 19U, 256U), core::error::ok);
    sec[510] = 0x55U;
    sec[511] = 0xAAU;
    ASSERT_EQ(disk.write_sectors(0U, 1U, sec), core::error::ok);

    auto sf = find_first_fat_partition(disk);
    ASSERT_TRUE(sf.has_value());
    EXPECT_EQ(sf.value().first_lba, 0U);
    EXPECT_EQ(sf.value().sector_count, 256U);

    // Replace with MBR pointing to FAT32 partition at LBA 64..191
    sec.fill(0U);
    sec[446 + 4] = 0x0CU;
    ASSERT_EQ(core::store_le32(sec, 446 + 8, 64U), core::error::ok);
    ASSERT_EQ(core::store_le32(sec, 446 + 12, 128U), core::error::ok);
    sec[510] = 0x55U;
    sec[511] = 0xAAU;
    ASSERT_EQ(disk.write_sectors(0U, 1U, sec), core::error::ok);

    auto p = find_first_fat_partition(disk);
    ASSERT_TRUE(p.has_value());
    EXPECT_EQ(p.value().first_lba, 64U);
    EXPECT_EQ(p.value().sector_count, 128U);
}

TEST(PartitionGpt, WriteReadAndCorruptPrimaryFallback)
{
    sim::static_ram_block_device<256U> disk;
    gpt_single_partition_spec spec{};
    spec.type_guid = k_guid_apple_hfs_plus;
    spec.first_lba = 34U;
    spec.sector_count = 180U;
    spec.name = "AtlasHFS";

    EXPECT_EQ(write_single_partition_gpt(disk, spec, destructive_authorization{}),
              core::error::authorization_required);
    ASSERT_EQ(write_single_partition_gpt(disk, spec, destructive_authorization::authorize()),
              core::error::ok);

    std::array<gpt_partition_entry, 4U> entries{};
    bool used_backup = true;
    auto cnt = read_gpt_partitions(disk, entries, &used_backup);
    ASSERT_TRUE(cnt.has_value());
    EXPECT_EQ(cnt.value(), 1U);
    EXPECT_FALSE(used_backup);
    EXPECT_EQ(entries[0].type_guid, k_guid_apple_hfs_plus);
    EXPECT_EQ(entries[0].first_lba, 34U);
    EXPECT_EQ(entries[0].sector_count(), 180U);
    EXPECT_EQ(entries[0].name.view(), "AtlasHFS");

    // Corrupt Primary GPT header (LBA 1) -> must transparently fall back to Backup GPT
    std::array<uint8_t, 512> bad{};
    bad.fill(0xEEU);
    ASSERT_EQ(disk.write_sectors(1U, 1U, bad), core::error::ok);

    auto cnt2 = read_gpt_partitions(disk, entries, &used_backup);
    ASSERT_TRUE(cnt2.has_value());
    EXPECT_EQ(cnt2.value(), 1U);
    EXPECT_TRUE(used_backup);

    auto hfs = find_gpt_partition_by_type(disk, k_guid_apple_hfs_plus);
    ASSERT_TRUE(hfs.has_value());
    EXPECT_EQ(hfs.value().first_lba, 34U);
    EXPECT_EQ(hfs.value().sector_count, 180U);
}

TEST(PartitionGpt, InteropWithSgdiskVerify)
{
    if (std::system("command -v sgdisk >/dev/null 2>&1") != 0)
    {
        GTEST_SKIP() << "sgdisk not installed";
    }
    const char* img_path = "/tmp/atlas_gpt_sgdisk_interop.img";
    std::remove(img_path);

    {
        sim::file_block_device img;
        ASSERT_EQ(img.open_or_create(img_path, 4096U, 512U, false), core::error::ok);
        gpt_single_partition_spec spec{};
        spec.type_guid = k_guid_basic_data;
        spec.first_lba = 34U;
        spec.sector_count = 4000U;
        spec.name = "AtlasData";
        ASSERT_EQ(write_single_partition_gpt(img, spec, destructive_authorization::authorize()),
                  core::error::ok);
    }

    const int rc = std::system("sgdisk -v /tmp/atlas_gpt_sgdisk_interop.img >/dev/null 2>&1");
    std::remove(img_path);
    EXPECT_EQ(rc, 0) << "sgdisk -v reported GPT validation errors";
}

TEST(PartitionGpt, LargeVolumeAbove4GiB64BitLbaOffset)
{
    const char* img_path = "/tmp/atlas_gpt_large_5gib.img";
    std::remove(img_path);

    // 5 GiB sparse disk (10,485,760 sectors of 512 bytes)
    constexpr uint64_t k_5gib_sectors = 10485760ULL;
    // Partition starting past the 4 GiB byte boundary (LBA 8,500,000 = byte 4,352,000,000 >
    // UINT32_MAX)
    constexpr uint64_t k_high_lba = 8500000ULL;
    constexpr uint64_t k_part_sectors = 16384ULL;

    {
        sim::file_block_device img;
        ASSERT_EQ(img.open_or_create(img_path, k_5gib_sectors, 512U, false), core::error::ok);
        gpt_single_partition_spec spec{};
        spec.type_guid = k_guid_basic_data;
        spec.first_lba = k_high_lba;
        spec.sector_count = k_part_sectors;
        spec.name = "AtlasHigh64";
        ASSERT_EQ(write_single_partition_gpt(img, spec, destructive_authorization::authorize()),
                  core::error::ok);

        std::array<gpt_partition_entry, 4> entries{};
        bool used_backup = false;
        auto cnt = read_gpt_partitions(img, entries, &used_backup);
        ASSERT_TRUE(cnt.has_value());
        EXPECT_EQ(cnt.value(), 1U);
        EXPECT_FALSE(used_backup);
        EXPECT_EQ(entries[0].first_lba, k_high_lba);
        EXPECT_EQ(entries[0].sector_count(), k_part_sectors);

        // Read/write through partition_block_device past 4 GiB byte offset
        block::partition_block_device part(img, entries[0].first_lba, entries[0].sector_count());
        std::array<uint8_t, 512> wbuf{};
        for (std::size_t i = 0; i < wbuf.size(); ++i)
        {
            wbuf[i] = static_cast<uint8_t>((i * 19U + 5U) & 0xFFU);
        }
        ASSERT_EQ(part.write_sectors(123U, 1U, wbuf), core::error::ok);
        ASSERT_EQ(part.sync(), core::error::ok);

        std::array<uint8_t, 512> rbuf{};
        ASSERT_EQ(part.read_sectors(123U, 1U, rbuf), core::error::ok);
        EXPECT_EQ(rbuf, wbuf);

        // Verify LBA 123 on raw disk was NOT overwritten (no 32-bit wraparound)
        std::array<uint8_t, 512> low_buf{};
        ASSERT_EQ(img.read_sectors(123U, 1U, low_buf), core::error::ok);
        EXPECT_NE(low_buf, wbuf);
    }

    if (std::system("command -v sgdisk >/dev/null 2>&1") == 0)
    {
        const int rc = std::system("sgdisk -v /tmp/atlas_gpt_large_5gib.img >/dev/null 2>&1");
        EXPECT_EQ(rc, 0) << "sgdisk -v reported errors on 5 GiB GPT image";
    }
    std::remove(img_path);
}

} // namespace

} // namespace atlas::partition
