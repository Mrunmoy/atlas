// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/gpt.hpp"
#include "hal/rtc.hpp"
#include "mock_block_device.hpp"

#include <gtest/gtest.h>

#include <cstring>

using elysium::test::g_mock_block_dev;
using elysium::test::g_mock_disk;
using elysium::test::init_mock_disk;

// ── file-local ───────────────────────────────────────────────
namespace
{
std::uint32_t load_le32(const std::uint8_t* p)
{
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t load_le64(const std::uint8_t* p)
{
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i)
    {
        v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    }
    return v;
}

const std::uint8_t* sector(std::uint32_t lba)
{
    return g_mock_disk.storage.data() + lba * elysium::fs::k_sector_size;
}

void store_le32(std::uint8_t* p, std::uint32_t v)
{
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
    p[2] = static_cast<std::uint8_t>(v >> 16);
    p[3] = static_cast<std::uint8_t>(v >> 24);
}

void store_le64(std::uint8_t* p, std::uint64_t v)
{
    for (int i = 0; i < 8; ++i)
    {
        p[i] = static_cast<std::uint8_t>(v >> (8 * i));
    }
}

// Independent re-implementation of gpt.cpp's private crc32() (standard
// CRC-32/ISO-HDLC), so this test doesn't just call the code under test to
// validate itself.
std::uint32_t crc32(const std::uint8_t* data, std::size_t len)
{
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < len; ++i)
    {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b)
        {
            const std::uint32_t mask =
                static_cast<std::uint32_t>(-(static_cast<std::int32_t>(crc & 1u)));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

void fill_hfs_plus_entry(std::uint8_t* entry, std::uint64_t first_lba, std::uint64_t last_lba)
{
    std::memset(entry, 0, 128);
    std::memcpy(entry, elysium::fs::k_gpt_type_guid_apple_hfs_plus, 16);
    store_le64(entry + 32, first_lba);
    store_le64(entry + 40, last_lba);
}

// Recomputes and stores both the entry-array CRC32 (offset 88) and the
// header's own CRC32 (offset 16, computed with that field zeroed) in the
// primary GPT header sector, after a test has hand-edited entries.
void refresh_gpt_crcs(std::uint32_t entry_lba, std::uint32_t entry_count, std::uint32_t entry_size)
{
    std::uint32_t entries_crc = 0xFFFFFFFFu;
    {
        const std::uint32_t entries_bytes = entry_count * entry_size;
        const std::uint32_t entry_sectors =
            (entries_bytes + elysium::fs::k_sector_size - 1) / elysium::fs::k_sector_size;
        std::uint32_t crc = 0xFFFFFFFFu;
        for (std::uint32_t s = 0; s < entry_sectors; ++s)
        {
            const std::uint8_t* sec = sector(entry_lba + s);
            for (std::uint32_t b = 0; b < elysium::fs::k_sector_size; ++b)
            {
                crc ^= sec[b];
                for (int bit = 0; bit < 8; ++bit)
                {
                    const std::uint32_t mask =
                        static_cast<std::uint32_t>(-(static_cast<std::int32_t>(crc & 1u)));
                    crc = (crc >> 1) ^ (0xEDB88320u & mask);
                }
            }
        }
        entries_crc = ~crc;
    }

    std::uint8_t* hdr = g_mock_disk.storage.data() + 1 * elysium::fs::k_sector_size;
    store_le32(hdr + 88, entries_crc);
    store_le32(hdr + 16, 0);
    const std::uint32_t header_crc = crc32(hdr, 92);
    store_le32(hdr + 16, header_crc);
}
} // namespace

// ── cases ────────────────────────────────────────────────────
TEST(gpt_test, formatted_sector_count_uses_full_device)
{
    // 32 GiB card -> full capacity in 4 KiB blocks (no 256 MiB clamp).
    EXPECT_EQ(elysium::fs::hfs_plus_formatted_sector_count(62333952u), 62333952u);
    EXPECT_EQ(elysium::fs::hfs_plus_formatted_sector_count(1000u), 0u); // below min volume
}

TEST(gpt_test, write_protective_gpt_one_apple_hfs_partition)
{
    constexpr std::uint32_t k_disk_sectors = 600000;
    constexpr std::uint32_t k_part_first = 48;
    constexpr std::uint32_t k_part_count = 524288;
    init_mock_disk(k_disk_sectors);

    // Pretend leftover FAT MBR so we prove GPT overwrites it.
    g_mock_disk.storage[510] = 0x55;
    g_mock_disk.storage[511] = 0xAA;
    g_mock_disk.storage[450] = 0x0C;

    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, k_part_first,
                                                             k_part_count),
              elysium::fs::k_fs_ok);

    const std::uint8_t* mbr = sector(0);
    EXPECT_EQ(mbr[450], 0xEE);
    EXPECT_EQ(mbr[510], 0x55);
    EXPECT_EQ(mbr[511], 0xAA);
    EXPECT_EQ(load_le32(mbr + 454), 1u);

    const std::uint8_t* hdr = sector(1);
    EXPECT_EQ(std::memcmp(hdr, "EFI PART", 8), 0);
    EXPECT_EQ(load_le32(hdr + 12), 92u);
    EXPECT_EQ(load_le64(hdr + 24), 1u);
    EXPECT_EQ(load_le64(hdr + 32), k_disk_sectors - 1u);
    EXPECT_EQ(load_le64(hdr + 40), 34u);
    EXPECT_EQ(load_le64(hdr + 72), 2u);
    EXPECT_EQ(load_le32(hdr + 80), 128u);
    EXPECT_EQ(load_le32(hdr + 84), 128u);
    EXPECT_NE(load_le32(hdr + 16), 0u); // header CRC populated

    const std::uint8_t* entry = sector(2);
    EXPECT_EQ(std::memcmp(entry, elysium::fs::k_gpt_type_guid_apple_hfs_plus, 16), 0);
    EXPECT_EQ(load_le64(entry + 32), k_part_first);
    EXPECT_EQ(load_le64(entry + 40), k_part_first + k_part_count - 1u);

    const std::uint8_t* backup_hdr = sector(k_disk_sectors - 1);
    EXPECT_EQ(std::memcmp(backup_hdr, "EFI PART", 8), 0);
    EXPECT_EQ(load_le64(backup_hdr + 24), k_disk_sectors - 1u);
    EXPECT_EQ(load_le64(backup_hdr + 32), 1u);
}

TEST(gpt_test, successive_formats_get_distinct_guids)
{
    constexpr std::uint32_t k_disk_sectors = 600000;
    constexpr std::uint32_t k_part_first = 48;
    constexpr std::uint32_t k_part_count = 524288;
    init_mock_disk(k_disk_sectors);
    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, k_part_first,
                                                             k_part_count),
              elysium::fs::k_fs_ok);
    std::uint8_t disk_a[16]{};
    std::uint8_t part_a[16]{};
    std::memcpy(disk_a, sector(1) + 56, 16);
    std::memcpy(part_a, sector(2) + 16, 16);
    // Primary and backup copies must match within one format.
    EXPECT_EQ(std::memcmp(disk_a, sector(k_disk_sectors - 1) + 56, 16), 0);
    EXPECT_EQ(std::memcmp(part_a, sector(k_disk_sectors - 1 - 32) + 16, 16), 0);

    init_mock_disk(k_disk_sectors);
    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, k_part_first,
                                                             k_part_count),
              elysium::fs::k_fs_ok);
    EXPECT_NE(std::memcmp(disk_a, sector(1) + 56, 16), 0);
    EXPECT_NE(std::memcmp(part_a, sector(2) + 16, 16), 0);
}

TEST(gpt_test, find_apple_hfs_partition)
{
    constexpr std::uint32_t k_disk_sectors = 600000;
    constexpr std::uint32_t k_part_first = 40;
    constexpr std::uint32_t k_part_count = 100000;
    init_mock_disk(k_disk_sectors);
    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, k_part_first,
                                                             k_part_count),
              elysium::fs::k_fs_ok);

    // Volume header signature at partition LBA + 2 (byte offset 1024).
    std::uint8_t* vh = g_mock_disk.storage.data() + (k_part_first + 2) * elysium::fs::k_sector_size;
    vh[0] = 'H';
    vh[1] = '+';

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    ASSERT_EQ(elysium::fs::find_apple_hfs_partition(&g_mock_block_dev, &first, &count),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(first, k_part_first);
    EXPECT_EQ(count, k_part_count);
}

TEST(gpt_test, find_apple_hfs_partition_rejects_corrupted_entry_lba_in_both_copies)
{
    // A bit-flip confined to the partition entry's "last LBA" field (offset
    // 40) must be caught by the entry-array CRC32 -- the type GUID, first
    // LBA, and the volume-header magic at the (unaffected) first LBA would
    // otherwise all still look valid, letting a corrupted, inflated
    // sector_count through with k_fs_ok. Both the primary AND backup copies are
    // corrupted here so the P2-8 backup fallback cannot mask the failure
    // (see find_apple_hfs_partition_falls_back_to_backup_when_primary_entry_corrupted
    // for the fallback-recovers case).
    constexpr std::uint32_t k_disk_sectors = 600000;
    constexpr std::uint32_t k_part_first = 40;
    constexpr std::uint32_t k_part_count = 100000;
    init_mock_disk(k_disk_sectors);
    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, k_part_first,
                                                             k_part_count),
              elysium::fs::k_fs_ok);

    std::uint8_t* vh = g_mock_disk.storage.data() + (k_part_first + 2) * elysium::fs::k_sector_size;
    vh[0] = 'H';
    vh[1] = '+';

    std::uint8_t* entry = g_mock_disk.storage.data() + 2 * elysium::fs::k_sector_size;
    entry[40] ^= 0x01;
    std::uint8_t* backup_entry =
        g_mock_disk.storage.data() + (k_disk_sectors - 1 - 32) * elysium::fs::k_sector_size;
    backup_entry[40] ^= 0x01;

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(elysium::fs::find_apple_hfs_partition(&g_mock_block_dev, &first, &count),
              elysium::fs::k_fs_err_corrupt);
}

TEST(gpt_test, find_apple_hfs_partition_rejects_corrupted_header_in_both_copies)
{
    // A bit-flip in the header itself (e.g. entry_lba) must be caught by the
    // header's own CRC32 before any of its fields are trusted. Both copies
    // are corrupted so the backup fallback cannot rescue this case.
    constexpr std::uint32_t k_disk_sectors = 600000;
    init_mock_disk(k_disk_sectors);
    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, 40, 100000),
              elysium::fs::k_fs_ok);

    std::uint8_t* hdr = g_mock_disk.storage.data() + 1 * elysium::fs::k_sector_size;
    hdr[72] ^= 0x01; // entry_lba field
    std::uint8_t* backup_hdr =
        g_mock_disk.storage.data() + (k_disk_sectors - 1) * elysium::fs::k_sector_size;
    backup_hdr[72] ^= 0x01;

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(elysium::fs::find_apple_hfs_partition(&g_mock_block_dev, &first, &count),
              elysium::fs::k_fs_err_corrupt);
}

TEST(gpt_test, find_apple_hfs_partition_falls_back_to_backup_when_primary_header_corrupted)
{
    // P2-8: a corrupted/unreadable primary GPT header must not make the
    // volume unmountable when the mirrored backup at the tail of the disk
    // (written by the same write_protective_gpt_for_hfs_plus call) is intact.
    constexpr std::uint32_t k_disk_sectors = 600000;
    constexpr std::uint32_t k_part_first = 40;
    constexpr std::uint32_t k_part_count = 100000;
    init_mock_disk(k_disk_sectors);
    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, k_part_first,
                                                             k_part_count),
              elysium::fs::k_fs_ok);

    std::uint8_t* vh = g_mock_disk.storage.data() + (k_part_first + 2) * elysium::fs::k_sector_size;
    vh[0] = 'H';
    vh[1] = '+';

    std::uint8_t* hdr = g_mock_disk.storage.data() + 1 * elysium::fs::k_sector_size;
    hdr[72] ^= 0x01; // corrupt only the primary header's entry_lba field

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    ASSERT_EQ(elysium::fs::find_apple_hfs_partition(&g_mock_block_dev, &first, &count),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(first, k_part_first);
    EXPECT_EQ(count, k_part_count);
}

TEST(gpt_test, find_apple_hfs_partition_falls_back_to_backup_when_primary_entry_corrupted)
{
    // Same as above, but the corruption is in the primary entry array's CRC
    // rather than the header itself.
    constexpr std::uint32_t k_disk_sectors = 600000;
    constexpr std::uint32_t k_part_first = 40;
    constexpr std::uint32_t k_part_count = 100000;
    init_mock_disk(k_disk_sectors);
    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, k_part_first,
                                                             k_part_count),
              elysium::fs::k_fs_ok);

    std::uint8_t* vh = g_mock_disk.storage.data() + (k_part_first + 2) * elysium::fs::k_sector_size;
    vh[0] = 'H';
    vh[1] = '+';

    std::uint8_t* entry = g_mock_disk.storage.data() + 2 * elysium::fs::k_sector_size;
    entry[40] ^= 0x01; // corrupt only the primary entry array

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    ASSERT_EQ(elysium::fs::find_apple_hfs_partition(&g_mock_block_dev, &first, &count),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(first, k_part_first);
    EXPECT_EQ(count, k_part_count);
}

TEST(gpt_test, find_apple_hfs_partition_fails_when_primary_unreadable_and_no_backup_possible)
{
    // A device with no sector_count() function pointer cannot locate a backup
    // GPT, so a primary read I/O error must propagate as-is rather than
    // dereference a null function pointer.
    constexpr std::uint32_t k_disk_sectors = 600000;
    init_mock_disk(k_disk_sectors);
    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, 40, 100000),
              elysium::fs::k_fs_ok);

    elysium::fs::block_device no_sector_count_dev = g_mock_block_dev;
    no_sector_count_dev.sector_count = nullptr;

    g_mock_disk.read_error_at = 1;
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(elysium::fs::find_apple_hfs_partition(&no_sector_count_dev, &first, &count),
              elysium::fs::k_fs_err_io);
    g_mock_disk.read_error_at = -1;
}

TEST(gpt_test, find_apple_hfs_partition_scans_multiple_partitions_and_picks_largest_valid)
{
    // Exercises find_apple_hfs_partition's real-world scan logic: multiple
    // partition entries present, an Apple_HFS entry with a missing H+/HX
    // volume-header signature must be skipped even though it is the largest
    // by sector count, and among the remaining valid Apple_HFS entries the
    // largest one must win the tie-break.
    constexpr std::uint32_t k_disk_sectors = 700000;
    init_mock_disk(k_disk_sectors);

    // Entry 0 (slot 0): smallest valid Apple_HFS partition.
    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, 40, 100000),
              elysium::fs::k_fs_ok);
    {
        std::uint8_t* vh0 = g_mock_disk.storage.data() + (40 + 2) * elysium::fs::k_sector_size;
        vh0[0] = 'H';
        vh0[1] = '+';
    }

    std::uint8_t* entry_sector = g_mock_disk.storage.data() + 2 * elysium::fs::k_sector_size;

    // Entry 1 (slot 1): mid-sized valid Apple_HFS partition -- expected winner.
    constexpr std::uint64_t k_entry1_first = 200000;
    constexpr std::uint64_t k_entry1_count = 150000;
    fill_hfs_plus_entry(entry_sector + 128, k_entry1_first, k_entry1_first + k_entry1_count - 1);
    {
        std::uint8_t* vh1 =
            g_mock_disk.storage.data() + (k_entry1_first + 2) * elysium::fs::k_sector_size;
        vh1[0] = 'H';
        vh1[1] = 'X';
    }

    // Entry 2 (slot 2): largest partition of all, but its volume header
    // signature is missing/corrupt -- must be skipped despite its size.
    constexpr std::uint64_t k_entry2_first = 400000;
    constexpr std::uint64_t k_entry2_count = 250000;
    fill_hfs_plus_entry(entry_sector + 256, k_entry2_first, k_entry2_first + k_entry2_count - 1);
    // Deliberately leave the volume-header sector at k_entry2_first+2 zeroed
    // (no "H+"/"HX" magic) to simulate a missing/corrupt signature.

    refresh_gpt_crcs(/*entry_lba=*/2, /*entry_count=*/128, /*entry_size=*/128);

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    ASSERT_EQ(elysium::fs::find_apple_hfs_partition(&g_mock_block_dev, &first, &count),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(first, k_entry1_first);
    EXPECT_EQ(count, k_entry1_count);
}

TEST(gpt_test, rejects_partition_past_usable_region)
{
    init_mock_disk(1000);
    EXPECT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, 48, 9000),
              elysium::fs::k_fs_err_invalid);
    EXPECT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, 10, 100),
              elysium::fs::k_fs_err_invalid);
}

TEST(gpt_test, rejects_partition_first_lba_past_usable_region_without_underflow)
{
    // P2-9: partition_first_lba > last_usable must be rejected directly rather
    // than falling through to `last_usable - partition_first_lba + 1`, which
    // underflows in uint32_t arithmetic for partition_first_lba this far past
    // last_usable and would otherwise let a corrupt, wildly out-of-range
    // partition entry (start >> end) slip through as k_fs_ok.
    init_mock_disk(1000);
    EXPECT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, 0xFFFFFFF0u, 100),
              elysium::fs::k_fs_err_invalid);
}

TEST(gpt_test, find_apple_hfs_partition_rejects_zero_entry_count)
{
    // P3-13: entry_count==0 must be rejected directly (before the entries
    // array is ever read/validated by CRC), not treated as "an empty but
    // otherwise fine table". Both copies are corrupted identically so the
    // P2-8 backup fallback cannot mask the failure.
    constexpr std::uint32_t k_disk_sectors = 600000;
    init_mock_disk(k_disk_sectors);
    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, 40, 100000),
              elysium::fs::k_fs_ok);

    for (std::uint32_t header_lba : {1u, k_disk_sectors - 1})
    {
        std::uint8_t* hdr = g_mock_disk.storage.data() + header_lba * elysium::fs::k_sector_size;
        store_le32(hdr + 80, 0);
        store_le32(hdr + 16, 0);
        const std::uint32_t header_crc = crc32(hdr, 92);
        store_le32(hdr + 16, header_crc);
    }

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(elysium::fs::find_apple_hfs_partition(&g_mock_block_dev, &first, &count),
              elysium::fs::k_fs_err_corrupt);
}

TEST(gpt_test, find_apple_hfs_partition_rejects_entry_size_below_minimum)
{
    // P3-13: entry_size < 128 (the UEFI-mandated minimum) must be rejected.
    constexpr std::uint32_t k_disk_sectors = 600000;
    init_mock_disk(k_disk_sectors);
    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, 40, 100000),
              elysium::fs::k_fs_ok);

    for (std::uint32_t header_lba : {1u, k_disk_sectors - 1})
    {
        std::uint8_t* hdr = g_mock_disk.storage.data() + header_lba * elysium::fs::k_sector_size;
        store_le32(hdr + 84, 64);
        store_le32(hdr + 16, 0);
        const std::uint32_t header_crc = crc32(hdr, 92);
        store_le32(hdr + 16, header_crc);
    }

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(elysium::fs::find_apple_hfs_partition(&g_mock_block_dev, &first, &count),
              elysium::fs::k_fs_err_corrupt);
}

TEST(gpt_test, find_apple_hfs_partition_rejects_entry_lba_above_uint32_max)
{
    // P3-13: a declared entry_lba beyond what a 32-bit sector index can
    // address must be rejected rather than truncated/wrapped when later
    // cast to uint32_t for the actual sector reads.
    constexpr std::uint32_t k_disk_sectors = 600000;
    init_mock_disk(k_disk_sectors);
    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, 40, 100000),
              elysium::fs::k_fs_ok);

    for (std::uint32_t header_lba : {1u, k_disk_sectors - 1})
    {
        std::uint8_t* hdr = g_mock_disk.storage.data() + header_lba * elysium::fs::k_sector_size;
        store_le64(hdr + 72, 0x100000000ull);
        store_le32(hdr + 16, 0);
        const std::uint32_t header_crc = crc32(hdr, 92);
        store_le32(hdr + 16, header_crc);
    }

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(elysium::fs::find_apple_hfs_partition(&g_mock_block_dev, &first, &count),
              elysium::fs::k_fs_err_corrupt);
}

TEST(gpt_test, find_apple_hfs_partition_propagates_read_failure_during_entry_scan)
{
    // P3-13: a dev->read() failure while scanning the (otherwise validated)
    // entry array must propagate as k_fs_err_io, not be swallowed or
    // misreported. A null sector_count() means no backup fallback is
    // possible, so the primary's own failure is what must come back.
    constexpr std::uint32_t k_disk_sectors = 600000;
    init_mock_disk(k_disk_sectors);
    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, 40, 100000),
              elysium::fs::k_fs_ok);

    std::uint8_t* vh = g_mock_disk.storage.data() + (40 + 2) * elysium::fs::k_sector_size;
    vh[0] = 'H';
    vh[1] = '+';

    elysium::fs::block_device no_sector_count_dev = g_mock_block_dev;
    no_sector_count_dev.sector_count = nullptr;

    // Fail reads of the entry-array sector itself (LBA 2) -- past the header
    // read (LBA 1) and the header-CRC check, but during entries-CRC/scan.
    g_mock_disk.read_error_at = 2;

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(elysium::fs::find_apple_hfs_partition(&no_sector_count_dev, &first, &count),
              elysium::fs::k_fs_err_io);
    g_mock_disk.read_error_at = -1;
}

TEST(gpt_test, successive_boots_with_identical_config_get_distinct_guids)
{
    // P3-12: two boards formatted with identical (disk_sectors,
    // partition_first_lba, partition_sector_count) on their respective FIRST
    // boot must not derive the same disk/partition GUID. g_gptFormatSeq
    // alone resets to 0 on every real reboot, and the stack address
    // component is typically identical across boots on bare-metal with no
    // ASLR -- reset_gpt_format_seq_for_test() simulates that reset here, and a
    // differing RTC reading (real wall-clock time differs across boots)
    // must be enough to still produce distinct GUIDs.
    constexpr std::uint32_t k_disk_sectors = 600000;
    constexpr std::uint32_t k_part_first = 48;
    constexpr std::uint32_t k_part_count = 524288;

    elysium::hal::rtc_date date{};
    date.year = 24;
    date.month = 1;
    date.day = 1;
    elysium::hal::rtc_set_date(date);
    elysium::hal::rtc_time time_a{};
    time_a.hours = 10;
    time_a.minutes = 0;
    time_a.seconds = 0;
    elysium::hal::rtc_set_time(time_a);

    init_mock_disk(k_disk_sectors);
    elysium::fs::reset_gpt_format_seq_for_test();
    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, k_part_first,
                                                             k_part_count),
              elysium::fs::k_fs_ok);
    std::uint8_t disk_guid_boot1[16]{};
    std::uint8_t part_guid_boot1[16]{};
    std::memcpy(disk_guid_boot1, sector(1) + 56, 16);
    std::memcpy(part_guid_boot1, sector(2) + 16, 16);

    // Simulate a second board, same configuration, its own first boot: the
    // RTC reads a different wall-clock time, but the format-sequence counter
    // and disk/partition parameters are exactly the same as boot 1 above.
    elysium::hal::rtc_time time_b{};
    time_b.hours = 14;
    time_b.minutes = 22;
    time_b.seconds = 37;
    elysium::hal::rtc_set_time(time_b);

    init_mock_disk(k_disk_sectors);
    elysium::fs::reset_gpt_format_seq_for_test();
    ASSERT_EQ(elysium::fs::write_protective_gpt_for_hfs_plus(&g_mock_block_dev, k_part_first,
                                                             k_part_count),
              elysium::fs::k_fs_ok);
    std::uint8_t disk_guid_boot2[16]{};
    std::uint8_t part_guid_boot2[16]{};
    std::memcpy(disk_guid_boot2, sector(1) + 56, 16);
    std::memcpy(part_guid_boot2, sector(2) + 16, 16);

    EXPECT_NE(std::memcmp(disk_guid_boot1, disk_guid_boot2, 16), 0)
        << "identical config across two simulated first-boots must not collide";
    EXPECT_NE(std::memcmp(part_guid_boot1, part_guid_boot2, 16), 0);
}
