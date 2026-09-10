#include "fs/Gpt.h"

#include "MockBlockDevice.h"

#include <gtest/gtest.h>

#include <cstring>

using test::g_mockBlockDev;
using test::g_mockDisk;
using test::initMockDisk;

namespace
{
    std::uint32_t loadLe32(const std::uint8_t *p)
    {
        return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
               (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
    }

    std::uint64_t loadLe64(const std::uint8_t *p)
    {
        std::uint64_t v = 0;
        for (int i = 0; i < 8; ++i)
        {
            v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
        }
        return v;
    }

    const std::uint8_t *sector(std::uint32_t lba)
    {
        return g_mockDisk.storage.data() + lba * fs::kSectorSize;
    }
}  // namespace

TEST(GptTest, FormattedSectorCountUsesFullDevice)
{
    // 32 GiB card -> full capacity in 4 KiB blocks (no 256 MiB clamp).
    EXPECT_EQ(fs::hfsPlusFormattedSectorCount(62333952u), 62333952u);
    EXPECT_EQ(fs::hfsPlusFormattedSectorCount(1000u), 0u);  // below min volume
}

TEST(GptTest, WriteProtectiveGptOneAppleHfsPartition)
{
    constexpr std::uint32_t kDiskSectors = 600000;
    constexpr std::uint32_t kPartFirst = 48;
    constexpr std::uint32_t kPartCount = 524288;
    initMockDisk(kDiskSectors);

    // Pretend leftover FAT MBR so we prove GPT overwrites it.
    g_mockDisk.storage[510] = 0x55;
    g_mockDisk.storage[511] = 0xAA;
    g_mockDisk.storage[450] = 0x0C;

    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, kPartFirst, kPartCount), fs::kFsOk);

    const std::uint8_t *mbr = sector(0);
    EXPECT_EQ(mbr[450], 0xEE);
    EXPECT_EQ(mbr[510], 0x55);
    EXPECT_EQ(mbr[511], 0xAA);
    EXPECT_EQ(loadLe32(mbr + 454), 1u);

    const std::uint8_t *hdr = sector(1);
    EXPECT_EQ(std::memcmp(hdr, "EFI PART", 8), 0);
    EXPECT_EQ(loadLe32(hdr + 12), 92u);
    EXPECT_EQ(loadLe64(hdr + 24), 1u);
    EXPECT_EQ(loadLe64(hdr + 32), kDiskSectors - 1u);
    EXPECT_EQ(loadLe64(hdr + 40), 34u);
    EXPECT_EQ(loadLe64(hdr + 72), 2u);
    EXPECT_EQ(loadLe32(hdr + 80), 128u);
    EXPECT_EQ(loadLe32(hdr + 84), 128u);
    EXPECT_NE(loadLe32(hdr + 16), 0u);  // header CRC populated

    const std::uint8_t *entry = sector(2);
    EXPECT_EQ(std::memcmp(entry, fs::kGptTypeGuidAppleHfsPlus, 16), 0);
    EXPECT_EQ(loadLe64(entry + 32), kPartFirst);
    EXPECT_EQ(loadLe64(entry + 40), kPartFirst + kPartCount - 1u);

    const std::uint8_t *backupHdr = sector(kDiskSectors - 1);
    EXPECT_EQ(std::memcmp(backupHdr, "EFI PART", 8), 0);
    EXPECT_EQ(loadLe64(backupHdr + 24), kDiskSectors - 1u);
    EXPECT_EQ(loadLe64(backupHdr + 32), 1u);
}

TEST(GptTest, SuccessiveFormatsGetDistinctGuids)
{
    constexpr std::uint32_t kDiskSectors = 600000;
    constexpr std::uint32_t kPartFirst = 48;
    constexpr std::uint32_t kPartCount = 524288;
    initMockDisk(kDiskSectors);
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, kPartFirst, kPartCount), fs::kFsOk);
    std::uint8_t diskA[16]{};
    std::uint8_t partA[16]{};
    std::memcpy(diskA, sector(1) + 56, 16);
    std::memcpy(partA, sector(2) + 16, 16);
    // Primary and backup copies must match within one format.
    EXPECT_EQ(std::memcmp(diskA, sector(kDiskSectors - 1) + 56, 16), 0);
    EXPECT_EQ(std::memcmp(partA, sector(kDiskSectors - 1 - 32) + 16, 16), 0);

    initMockDisk(kDiskSectors);
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, kPartFirst, kPartCount), fs::kFsOk);
    EXPECT_NE(std::memcmp(diskA, sector(1) + 56, 16), 0);
    EXPECT_NE(std::memcmp(partA, sector(2) + 16, 16), 0);
}

TEST(GptTest, FindAppleHfsPartition)
{
    constexpr std::uint32_t kDiskSectors = 600000;
    constexpr std::uint32_t kPartFirst = 40;
    constexpr std::uint32_t kPartCount = 100000;
    initMockDisk(kDiskSectors);
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, kPartFirst, kPartCount), fs::kFsOk);

    // Volume header signature at partition LBA + 2 (byte offset 1024).
    std::uint8_t *vh = g_mockDisk.storage.data() + (kPartFirst + 2) * fs::kSectorSize;
    vh[0] = 'H';
    vh[1] = '+';

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    ASSERT_EQ(fs::findAppleHfsPartition(&g_mockBlockDev, &first, &count), fs::kFsOk);
    EXPECT_EQ(first, kPartFirst);
    EXPECT_EQ(count, kPartCount);
}

TEST(GptTest, FindAppleHfsPartitionRejectsCorruptedEntryLba)
{
    // A single bit-flip confined to the partition entry's "last LBA" field
    // (offset 40) must be caught by the entry-array CRC32 -- the type GUID,
    // first LBA, and the volume-header magic at the (unaffected) first LBA
    // would otherwise all still look valid, letting a corrupted, inflated
    // sectorCount through with kFsOk.
    constexpr std::uint32_t kDiskSectors = 600000;
    constexpr std::uint32_t kPartFirst = 40;
    constexpr std::uint32_t kPartCount = 100000;
    initMockDisk(kDiskSectors);
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, kPartFirst, kPartCount), fs::kFsOk);

    std::uint8_t *vh = g_mockDisk.storage.data() + (kPartFirst + 2) * fs::kSectorSize;
    vh[0] = 'H';
    vh[1] = '+';

    std::uint8_t *entry = g_mockDisk.storage.data() + 2 * fs::kSectorSize;
    entry[40] ^= 0x01;

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(fs::findAppleHfsPartition(&g_mockBlockDev, &first, &count), fs::kFsErrCorrupt);
}

TEST(GptTest, FindAppleHfsPartitionRejectsCorruptedHeader)
{
    // A bit-flip in the header itself (e.g. entryLba) must be caught by the
    // header's own CRC32 before any of its fields are trusted.
    constexpr std::uint32_t kDiskSectors = 600000;
    initMockDisk(kDiskSectors);
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, 40, 100000), fs::kFsOk);

    std::uint8_t *hdr = g_mockDisk.storage.data() + 1 * fs::kSectorSize;
    hdr[72] ^= 0x01;  // entryLba field

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(fs::findAppleHfsPartition(&g_mockBlockDev, &first, &count), fs::kFsErrCorrupt);
}

TEST(GptTest, RejectsPartitionPastUsableRegion)
{
    initMockDisk(1000);
    EXPECT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, 48, 9000), fs::kFsErrInvalid);
    EXPECT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, 10, 100), fs::kFsErrInvalid);
}
