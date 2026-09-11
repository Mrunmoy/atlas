#include "fs/Gpt.h"

#include "MockBlockDevice.h"
#include "hal/Rtc.h"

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

    void storeLe32(std::uint8_t *p, std::uint32_t v)
    {
        p[0] = static_cast<std::uint8_t>(v);
        p[1] = static_cast<std::uint8_t>(v >> 8);
        p[2] = static_cast<std::uint8_t>(v >> 16);
        p[3] = static_cast<std::uint8_t>(v >> 24);
    }

    void storeLe64(std::uint8_t *p, std::uint64_t v)
    {
        for (int i = 0; i < 8; ++i)
        {
            p[i] = static_cast<std::uint8_t>(v >> (8 * i));
        }
    }

    // Independent re-implementation of Gpt.cpp's private crc32() (standard
    // CRC-32/ISO-HDLC), so this test doesn't just call the code under test to
    // validate itself.
    std::uint32_t crc32(const std::uint8_t *data, std::size_t len)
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

    void fillHfsPlusEntry(std::uint8_t *entry, std::uint64_t firstLba, std::uint64_t lastLba)
    {
        std::memset(entry, 0, 128);
        std::memcpy(entry, fs::kGptTypeGuidAppleHfsPlus, 16);
        storeLe64(entry + 32, firstLba);
        storeLe64(entry + 40, lastLba);
    }

    // Recomputes and stores both the entry-array CRC32 (offset 88) and the
    // header's own CRC32 (offset 16, computed with that field zeroed) in the
    // primary GPT header sector, after a test has hand-edited entries.
    void refreshGptCrcs(std::uint32_t entryLba, std::uint32_t entryCount, std::uint32_t entrySize)
    {
        std::uint32_t entriesCrc = 0xFFFFFFFFu;
        {
            const std::uint32_t entriesBytes = entryCount * entrySize;
            const std::uint32_t entrySectors =
                (entriesBytes + fs::kSectorSize - 1) / fs::kSectorSize;
            std::uint32_t crc = 0xFFFFFFFFu;
            for (std::uint32_t s = 0; s < entrySectors; ++s)
            {
                const std::uint8_t *sec = sector(entryLba + s);
                for (std::uint32_t b = 0; b < fs::kSectorSize; ++b)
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
            entriesCrc = ~crc;
        }

        std::uint8_t *hdr = g_mockDisk.storage.data() + 1 * fs::kSectorSize;
        storeLe32(hdr + 88, entriesCrc);
        storeLe32(hdr + 16, 0);
        const std::uint32_t headerCrc = crc32(hdr, 92);
        storeLe32(hdr + 16, headerCrc);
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

TEST(GptTest, FindAppleHfsPartitionRejectsCorruptedEntryLbaInBothCopies)
{
    // A bit-flip confined to the partition entry's "last LBA" field (offset
    // 40) must be caught by the entry-array CRC32 -- the type GUID, first
    // LBA, and the volume-header magic at the (unaffected) first LBA would
    // otherwise all still look valid, letting a corrupted, inflated
    // sectorCount through with kFsOk. Both the primary AND backup copies are
    // corrupted here so the P2-8 backup fallback cannot mask the failure
    // (see FindAppleHfsPartitionFallsBackToBackupWhenPrimaryEntryCorrupted
    // for the fallback-recovers case).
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
    std::uint8_t *backupEntry =
        g_mockDisk.storage.data() + (kDiskSectors - 1 - 32) * fs::kSectorSize;
    backupEntry[40] ^= 0x01;

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(fs::findAppleHfsPartition(&g_mockBlockDev, &first, &count), fs::kFsErrCorrupt);
}

TEST(GptTest, FindAppleHfsPartitionRejectsCorruptedHeaderInBothCopies)
{
    // A bit-flip in the header itself (e.g. entryLba) must be caught by the
    // header's own CRC32 before any of its fields are trusted. Both copies
    // are corrupted so the backup fallback cannot rescue this case.
    constexpr std::uint32_t kDiskSectors = 600000;
    initMockDisk(kDiskSectors);
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, 40, 100000), fs::kFsOk);

    std::uint8_t *hdr = g_mockDisk.storage.data() + 1 * fs::kSectorSize;
    hdr[72] ^= 0x01;  // entryLba field
    std::uint8_t *backupHdr = g_mockDisk.storage.data() + (kDiskSectors - 1) * fs::kSectorSize;
    backupHdr[72] ^= 0x01;

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(fs::findAppleHfsPartition(&g_mockBlockDev, &first, &count), fs::kFsErrCorrupt);
}

TEST(GptTest, FindAppleHfsPartitionFallsBackToBackupWhenPrimaryHeaderCorrupted)
{
    // P2-8: a corrupted/unreadable primary GPT header must not make the
    // volume unmountable when the mirrored backup at the tail of the disk
    // (written by the same writeProtectiveGptForHfsPlus call) is intact.
    constexpr std::uint32_t kDiskSectors = 600000;
    constexpr std::uint32_t kPartFirst = 40;
    constexpr std::uint32_t kPartCount = 100000;
    initMockDisk(kDiskSectors);
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, kPartFirst, kPartCount), fs::kFsOk);

    std::uint8_t *vh = g_mockDisk.storage.data() + (kPartFirst + 2) * fs::kSectorSize;
    vh[0] = 'H';
    vh[1] = '+';

    std::uint8_t *hdr = g_mockDisk.storage.data() + 1 * fs::kSectorSize;
    hdr[72] ^= 0x01;  // corrupt only the primary header's entryLba field

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    ASSERT_EQ(fs::findAppleHfsPartition(&g_mockBlockDev, &first, &count), fs::kFsOk);
    EXPECT_EQ(first, kPartFirst);
    EXPECT_EQ(count, kPartCount);
}

TEST(GptTest, FindAppleHfsPartitionFallsBackToBackupWhenPrimaryEntryCorrupted)
{
    // Same as above, but the corruption is in the primary entry array's CRC
    // rather than the header itself.
    constexpr std::uint32_t kDiskSectors = 600000;
    constexpr std::uint32_t kPartFirst = 40;
    constexpr std::uint32_t kPartCount = 100000;
    initMockDisk(kDiskSectors);
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, kPartFirst, kPartCount), fs::kFsOk);

    std::uint8_t *vh = g_mockDisk.storage.data() + (kPartFirst + 2) * fs::kSectorSize;
    vh[0] = 'H';
    vh[1] = '+';

    std::uint8_t *entry = g_mockDisk.storage.data() + 2 * fs::kSectorSize;
    entry[40] ^= 0x01;  // corrupt only the primary entry array

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    ASSERT_EQ(fs::findAppleHfsPartition(&g_mockBlockDev, &first, &count), fs::kFsOk);
    EXPECT_EQ(first, kPartFirst);
    EXPECT_EQ(count, kPartCount);
}

TEST(GptTest, FindAppleHfsPartitionFailsWhenPrimaryUnreadableAndNoBackupPossible)
{
    // A device with no sectorCount() function pointer cannot locate a backup
    // GPT, so a primary read I/O error must propagate as-is rather than
    // dereference a null function pointer.
    constexpr std::uint32_t kDiskSectors = 600000;
    initMockDisk(kDiskSectors);
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, 40, 100000), fs::kFsOk);

    fs::BlockDevice noSectorCountDev = g_mockBlockDev;
    noSectorCountDev.sectorCount = nullptr;

    g_mockDisk.readErrorAt = 1;
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(fs::findAppleHfsPartition(&noSectorCountDev, &first, &count), fs::kFsErrIo);
    g_mockDisk.readErrorAt = -1;
}

TEST(GptTest, FindAppleHfsPartitionScansMultiplePartitionsAndPicksLargestValid)
{
    // Exercises findAppleHfsPartition's real-world scan logic: multiple
    // partition entries present, an Apple_HFS entry with a missing H+/HX
    // volume-header signature must be skipped even though it is the largest
    // by sector count, and among the remaining valid Apple_HFS entries the
    // largest one must win the tie-break.
    constexpr std::uint32_t kDiskSectors = 700000;
    initMockDisk(kDiskSectors);

    // Entry 0 (slot 0): smallest valid Apple_HFS partition.
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, 40, 100000), fs::kFsOk);
    {
        std::uint8_t *vh0 = g_mockDisk.storage.data() + (40 + 2) * fs::kSectorSize;
        vh0[0] = 'H';
        vh0[1] = '+';
    }

    std::uint8_t *entrySector = g_mockDisk.storage.data() + 2 * fs::kSectorSize;

    // Entry 1 (slot 1): mid-sized valid Apple_HFS partition -- expected winner.
    constexpr std::uint64_t kEntry1First = 200000;
    constexpr std::uint64_t kEntry1Count = 150000;
    fillHfsPlusEntry(entrySector + 128, kEntry1First, kEntry1First + kEntry1Count - 1);
    {
        std::uint8_t *vh1 = g_mockDisk.storage.data() + (kEntry1First + 2) * fs::kSectorSize;
        vh1[0] = 'H';
        vh1[1] = 'X';
    }

    // Entry 2 (slot 2): largest partition of all, but its volume header
    // signature is missing/corrupt -- must be skipped despite its size.
    constexpr std::uint64_t kEntry2First = 400000;
    constexpr std::uint64_t kEntry2Count = 250000;
    fillHfsPlusEntry(entrySector + 256, kEntry2First, kEntry2First + kEntry2Count - 1);
    // Deliberately leave the volume-header sector at kEntry2First+2 zeroed
    // (no "H+"/"HX" magic) to simulate a missing/corrupt signature.

    refreshGptCrcs(/*entryLba=*/2, /*entryCount=*/128, /*entrySize=*/128);

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    ASSERT_EQ(fs::findAppleHfsPartition(&g_mockBlockDev, &first, &count), fs::kFsOk);
    EXPECT_EQ(first, kEntry1First);
    EXPECT_EQ(count, kEntry1Count);
}

TEST(GptTest, RejectsPartitionPastUsableRegion)
{
    initMockDisk(1000);
    EXPECT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, 48, 9000), fs::kFsErrInvalid);
    EXPECT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, 10, 100), fs::kFsErrInvalid);
}

TEST(GptTest, RejectsPartitionFirstLbaPastUsableRegionWithoutUnderflow)
{
    // P2-9: partitionFirstLba > lastUsable must be rejected directly rather
    // than falling through to `lastUsable - partitionFirstLba + 1`, which
    // underflows in uint32_t arithmetic for partitionFirstLba this far past
    // lastUsable and would otherwise let a corrupt, wildly out-of-range
    // partition entry (start >> end) slip through as kFsOk.
    initMockDisk(1000);
    EXPECT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, 0xFFFFFFF0u, 100),
              fs::kFsErrInvalid);
}

TEST(GptTest, FindAppleHfsPartitionRejectsZeroEntryCount)
{
    // P3-13: entryCount==0 must be rejected directly (before the entries
    // array is ever read/validated by CRC), not treated as "an empty but
    // otherwise fine table". Both copies are corrupted identically so the
    // P2-8 backup fallback cannot mask the failure.
    constexpr std::uint32_t kDiskSectors = 600000;
    initMockDisk(kDiskSectors);
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, 40, 100000), fs::kFsOk);

    for (std::uint32_t headerLba : {1u, kDiskSectors - 1})
    {
        std::uint8_t *hdr = g_mockDisk.storage.data() + headerLba * fs::kSectorSize;
        storeLe32(hdr + 80, 0);
        storeLe32(hdr + 16, 0);
        const std::uint32_t headerCrc = crc32(hdr, 92);
        storeLe32(hdr + 16, headerCrc);
    }

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(fs::findAppleHfsPartition(&g_mockBlockDev, &first, &count), fs::kFsErrCorrupt);
}

TEST(GptTest, FindAppleHfsPartitionRejectsEntrySizeBelowMinimum)
{
    // P3-13: entrySize < 128 (the UEFI-mandated minimum) must be rejected.
    constexpr std::uint32_t kDiskSectors = 600000;
    initMockDisk(kDiskSectors);
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, 40, 100000), fs::kFsOk);

    for (std::uint32_t headerLba : {1u, kDiskSectors - 1})
    {
        std::uint8_t *hdr = g_mockDisk.storage.data() + headerLba * fs::kSectorSize;
        storeLe32(hdr + 84, 64);
        storeLe32(hdr + 16, 0);
        const std::uint32_t headerCrc = crc32(hdr, 92);
        storeLe32(hdr + 16, headerCrc);
    }

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(fs::findAppleHfsPartition(&g_mockBlockDev, &first, &count), fs::kFsErrCorrupt);
}

TEST(GptTest, FindAppleHfsPartitionRejectsEntryLbaAboveUint32Max)
{
    // P3-13: a declared entryLba beyond what a 32-bit sector index can
    // address must be rejected rather than truncated/wrapped when later
    // cast to uint32_t for the actual sector reads.
    constexpr std::uint32_t kDiskSectors = 600000;
    initMockDisk(kDiskSectors);
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, 40, 100000), fs::kFsOk);

    for (std::uint32_t headerLba : {1u, kDiskSectors - 1})
    {
        std::uint8_t *hdr = g_mockDisk.storage.data() + headerLba * fs::kSectorSize;
        storeLe64(hdr + 72, 0x100000000ull);
        storeLe32(hdr + 16, 0);
        const std::uint32_t headerCrc = crc32(hdr, 92);
        storeLe32(hdr + 16, headerCrc);
    }

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(fs::findAppleHfsPartition(&g_mockBlockDev, &first, &count), fs::kFsErrCorrupt);
}

TEST(GptTest, FindAppleHfsPartitionPropagatesReadFailureDuringEntryScan)
{
    // P3-13: a dev->read() failure while scanning the (otherwise validated)
    // entry array must propagate as kFsErrIo, not be swallowed or
    // misreported. A null sectorCount() means no backup fallback is
    // possible, so the primary's own failure is what must come back.
    constexpr std::uint32_t kDiskSectors = 600000;
    initMockDisk(kDiskSectors);
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, 40, 100000), fs::kFsOk);

    std::uint8_t *vh = g_mockDisk.storage.data() + (40 + 2) * fs::kSectorSize;
    vh[0] = 'H';
    vh[1] = '+';

    fs::BlockDevice noSectorCountDev = g_mockBlockDev;
    noSectorCountDev.sectorCount = nullptr;

    // Fail reads of the entry-array sector itself (LBA 2) -- past the header
    // read (LBA 1) and the header-CRC check, but during entries-CRC/scan.
    g_mockDisk.readErrorAt = 2;

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(fs::findAppleHfsPartition(&noSectorCountDev, &first, &count), fs::kFsErrIo);
    g_mockDisk.readErrorAt = -1;
}

TEST(GptTest, SuccessiveBootsWithIdenticalConfigGetDistinctGuids)
{
    // P3-12: two boards formatted with identical (diskSectors,
    // partitionFirstLba, partitionSectorCount) on their respective FIRST
    // boot must not derive the same disk/partition GUID. g_gptFormatSeq
    // alone resets to 0 on every real reboot, and the stack address
    // component is typically identical across boots on bare-metal with no
    // ASLR -- resetGptFormatSeqForTest() simulates that reset here, and a
    // differing RTC reading (real wall-clock time differs across boots)
    // must be enough to still produce distinct GUIDs.
    constexpr std::uint32_t kDiskSectors = 600000;
    constexpr std::uint32_t kPartFirst = 48;
    constexpr std::uint32_t kPartCount = 524288;

    hal::RtcDate date{};
    date.year = 24;
    date.month = 1;
    date.day = 1;
    hal::rtcSetDate(date);
    hal::RtcTime timeA{};
    timeA.hours = 10;
    timeA.minutes = 0;
    timeA.seconds = 0;
    hal::rtcSetTime(timeA);

    initMockDisk(kDiskSectors);
    fs::resetGptFormatSeqForTest();
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, kPartFirst, kPartCount), fs::kFsOk);
    std::uint8_t diskGuidBoot1[16]{};
    std::uint8_t partGuidBoot1[16]{};
    std::memcpy(diskGuidBoot1, sector(1) + 56, 16);
    std::memcpy(partGuidBoot1, sector(2) + 16, 16);

    // Simulate a second board, same configuration, its own first boot: the
    // RTC reads a different wall-clock time, but the format-sequence counter
    // and disk/partition parameters are exactly the same as boot 1 above.
    hal::RtcTime timeB{};
    timeB.hours = 14;
    timeB.minutes = 22;
    timeB.seconds = 37;
    hal::rtcSetTime(timeB);

    initMockDisk(kDiskSectors);
    fs::resetGptFormatSeqForTest();
    ASSERT_EQ(fs::writeProtectiveGptForHfsPlus(&g_mockBlockDev, kPartFirst, kPartCount), fs::kFsOk);
    std::uint8_t diskGuidBoot2[16]{};
    std::uint8_t partGuidBoot2[16]{};
    std::memcpy(diskGuidBoot2, sector(1) + 56, 16);
    std::memcpy(partGuidBoot2, sector(2) + 16, 16);

    EXPECT_NE(std::memcmp(diskGuidBoot1, diskGuidBoot2, 16), 0)
        << "identical config across two simulated first-boots must not collide";
    EXPECT_NE(std::memcmp(partGuidBoot1, partGuidBoot2, 16), 0);
}
