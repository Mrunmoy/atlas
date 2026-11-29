// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/mbr.hpp"
#include "mock_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <vector>

// ── file-local ───────────────────────────────────────────────
namespace
{
void write_le16(std::uint8_t* p, std::uint16_t v)
{
    p[0] = static_cast<std::uint8_t>(v & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
}

void write_le32(std::uint8_t* p, std::uint32_t v)
{
    p[0] = static_cast<std::uint8_t>(v & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
}

void put_signature(std::uint8_t* sector)
{
    sector[510] = 0x55;
    sector[511] = 0xAA;
}

// Minimal FAT32-ish BPB that passes find_first_fat_partition heuristics.
void fill_fat_boot_sector(std::uint8_t* sector, std::uint32_t total_sectors)
{
    std::memset(sector, 0, 512);
    sector[0] = 0xEB;
    sector[1] = 0x58;
    sector[2] = 0x90;
    write_le16(sector + 11, 512); // bytes per sector
    sector[13] = 8;               // sectors per cluster
    write_le16(sector + 14, 32);  // reserved
    sector[16] = 2;               // num FATs
    write_le16(sector + 17, 0);   // root entries (FAT32)
    write_le16(sector + 22, 0);   // fat_sz16
    write_le32(sector + 32, total_sectors);
    write_le32(sector + 36, 1000); // fat_sz32
    put_signature(sector);
}

void write_mbr_partition(std::uint8_t* mbr, int index, std::uint8_t type, std::uint32_t start_lba,
                         std::uint32_t num_sectors)
{
    std::uint8_t* e = mbr + 446 + index * 16;
    std::memset(e, 0, 16);
    e[0] = 0x80; // bootable
    e[4] = type;
    write_le32(e + 8, start_lba);
    write_le32(e + 12, num_sectors);
}
} // namespace

// ── fixture ──────────────────────────────────────────────────
class mbr_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        elysium::test::init_mock_disk(8192); // 4 MiB
    }
};

// ── cases ────────────────────────────────────────────────────
TEST_F(mbr_test, rejects_null_args)
{
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(elysium::fs::find_first_fat_partition(nullptr, &first, &count),
              elysium::fs::k_fs_err_invalid);
    EXPECT_EQ(
        elysium::fs::find_first_fat_partition(&elysium::test::g_mock_block_dev, nullptr, &count),
        elysium::fs::k_fs_err_invalid);
    EXPECT_EQ(
        elysium::fs::find_first_fat_partition(&elysium::test::g_mock_block_dev, &first, nullptr),
        elysium::fs::k_fs_err_invalid);
}

TEST_F(mbr_test, superfloppy_at_lba0)
{
    fill_fat_boot_sector(elysium::test::g_mock_disk.storage.data(), 8192);

    std::uint32_t first = 99;
    std::uint32_t count = 0;
    ASSERT_EQ(
        elysium::fs::find_first_fat_partition(&elysium::test::g_mock_block_dev, &first, &count),
        elysium::fs::k_fs_ok);
    EXPECT_EQ(first, 0u);
    EXPECT_EQ(count, 8192u);
}

TEST_F(mbr_test, mbr_fat32_lba_partition)
{
    std::uint8_t* mbr = elysium::test::g_mock_disk.storage.data();
    std::memset(mbr, 0, 512);
    put_signature(mbr);
    write_mbr_partition(mbr, 0, 0x0C, 2048, 4096);

    // Put a BPB at the partition start so a later mount would succeed; finder
    // only needs the MBR entry.
    fill_fat_boot_sector(elysium::test::g_mock_disk.storage.data() + 2048 * 512, 4096);

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    ASSERT_EQ(
        elysium::fs::find_first_fat_partition(&elysium::test::g_mock_block_dev, &first, &count),
        elysium::fs::k_fs_ok);
    EXPECT_EQ(first, 2048u);
    EXPECT_EQ(count, 4096u);
}

TEST_F(mbr_test, skips_non_fat_partition_types)
{
    std::uint8_t* mbr = elysium::test::g_mock_disk.storage.data();
    std::memset(mbr, 0, 512);
    put_signature(mbr);
    write_mbr_partition(mbr, 0, 0x83, 2048, 1024); // Linux
    write_mbr_partition(mbr, 1, 0x0B, 4096, 2048); // FAT32 CHS

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    ASSERT_EQ(
        elysium::fs::find_first_fat_partition(&elysium::test::g_mock_block_dev, &first, &count),
        elysium::fs::k_fs_ok);
    EXPECT_EQ(first, 4096u);
    EXPECT_EQ(count, 2048u);
}

TEST_F(mbr_test, empty_disk_not_found)
{
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(
        elysium::fs::find_first_fat_partition(&elysium::test::g_mock_block_dev, &first, &count),
        elysium::fs::k_fs_err_not_found);
}

TEST_F(mbr_test, signature_without_fat_or_mbr_payload_not_found)
{
    std::uint8_t* s0 = elysium::test::g_mock_disk.storage.data();
    std::memset(s0, 0, 512);
    put_signature(s0);
    // No BPB fields, no partition entries.

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(
        elysium::fs::find_first_fat_partition(&elysium::test::g_mock_block_dev, &first, &count),
        elysium::fs::k_fs_err_not_found);
}
