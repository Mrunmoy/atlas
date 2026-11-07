#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <vector>

#include "MockBlockDevice.h"
#include "fs/Mbr.h"

namespace
{
    void writeLe16(std::uint8_t *p, std::uint16_t v)
    {
        p[0] = static_cast<std::uint8_t>(v & 0xFF);
        p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    }

    void writeLe32(std::uint8_t *p, std::uint32_t v)
    {
        p[0] = static_cast<std::uint8_t>(v & 0xFF);
        p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
        p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
        p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
    }

    void putSignature(std::uint8_t *sector)
    {
        sector[510] = 0x55;
        sector[511] = 0xAA;
    }

    // Minimal FAT32-ish BPB that passes findFirstFatPartition heuristics.
    void fillFatBootSector(std::uint8_t *sector, std::uint32_t totalSectors)
    {
        std::memset(sector, 0, 512);
        sector[0] = 0xEB;
        sector[1] = 0x58;
        sector[2] = 0x90;
        writeLe16(sector + 11, 512);   // bytes per sector
        sector[13] = 8;                // sectors per cluster
        writeLe16(sector + 14, 32);    // reserved
        sector[16] = 2;                // num FATs
        writeLe16(sector + 17, 0);     // root entries (FAT32)
        writeLe16(sector + 22, 0);     // fatSz16
        writeLe32(sector + 32, totalSectors);
        writeLe32(sector + 36, 1000);  // fatSz32
        putSignature(sector);
    }

    void writeMbrPartition(std::uint8_t *mbr, int index, std::uint8_t type,
                           std::uint32_t startLba, std::uint32_t numSectors)
    {
        std::uint8_t *e = mbr + 446 + index * 16;
        std::memset(e, 0, 16);
        e[0] = 0x80;  // bootable
        e[4] = type;
        writeLe32(e + 8, startLba);
        writeLe32(e + 12, numSectors);
    }
}  // namespace

class MbrTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        test::initMockDisk(8192);  // 4 MiB
    }
};

TEST_F(MbrTest, RejectsNullArgs)
{
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(fs::findFirstFatPartition(nullptr, &first, &count), fs::kFsErrInvalid);
    EXPECT_EQ(fs::findFirstFatPartition(&test::g_mockBlockDev, nullptr, &count),
              fs::kFsErrInvalid);
    EXPECT_EQ(fs::findFirstFatPartition(&test::g_mockBlockDev, &first, nullptr),
              fs::kFsErrInvalid);
}

TEST_F(MbrTest, SuperfloppyAtLba0)
{
    fillFatBootSector(test::g_mockDisk.storage.data(), 8192);

    std::uint32_t first = 99;
    std::uint32_t count = 0;
    ASSERT_EQ(fs::findFirstFatPartition(&test::g_mockBlockDev, &first, &count), fs::kFsOk);
    EXPECT_EQ(first, 0u);
    EXPECT_EQ(count, 8192u);
}

TEST_F(MbrTest, MbrFat32LbaPartition)
{
    std::uint8_t *mbr = test::g_mockDisk.storage.data();
    std::memset(mbr, 0, 512);
    putSignature(mbr);
    writeMbrPartition(mbr, 0, 0x0C, 2048, 4096);

    // Put a BPB at the partition start so a later mount would succeed; finder
    // only needs the MBR entry.
    fillFatBootSector(test::g_mockDisk.storage.data() + 2048 * 512, 4096);

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    ASSERT_EQ(fs::findFirstFatPartition(&test::g_mockBlockDev, &first, &count), fs::kFsOk);
    EXPECT_EQ(first, 2048u);
    EXPECT_EQ(count, 4096u);
}

TEST_F(MbrTest, SkipsNonFatPartitionTypes)
{
    std::uint8_t *mbr = test::g_mockDisk.storage.data();
    std::memset(mbr, 0, 512);
    putSignature(mbr);
    writeMbrPartition(mbr, 0, 0x83, 2048, 1024);  // Linux
    writeMbrPartition(mbr, 1, 0x0B, 4096, 2048);  // FAT32 CHS

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    ASSERT_EQ(fs::findFirstFatPartition(&test::g_mockBlockDev, &first, &count), fs::kFsOk);
    EXPECT_EQ(first, 4096u);
    EXPECT_EQ(count, 2048u);
}

TEST_F(MbrTest, EmptyDiskNotFound)
{
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(fs::findFirstFatPartition(&test::g_mockBlockDev, &first, &count),
              fs::kFsErrNotFound);
}

TEST_F(MbrTest, SignatureWithoutFatOrMbrPayloadNotFound)
{
    std::uint8_t *s0 = test::g_mockDisk.storage.data();
    std::memset(s0, 0, 512);
    putSignature(s0);
    // No BPB fields, no partition entries.

    std::uint32_t first = 0;
    std::uint32_t count = 0;
    EXPECT_EQ(fs::findFirstFatPartition(&test::g_mockBlockDev, &first, &count),
              fs::kFsErrNotFound);
}
