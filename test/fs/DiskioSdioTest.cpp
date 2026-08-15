#include <gtest/gtest.h>

#include "fs/DiskioSdio.h"
#include "hal/Sdio.h"

#include <array>

class DiskioSdioTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ASSERT_EQ(hal::sdioInit(), hal::SdioError::Ok);
    }
};

TEST_F(DiskioSdioTest, ZeroLengthReadWriteAreNoOps)
{
    fs::BlockDevice *dev = fs::sdioBlockDevice();

    EXPECT_EQ(dev->read(0, nullptr, 0), 0);
    EXPECT_EQ(dev->write(0, nullptr, 0), 0);
}

TEST_F(DiskioSdioTest, NullBuffersFailForNonZeroTransfers)
{
    fs::BlockDevice *dev = fs::sdioBlockDevice();

    EXPECT_LT(dev->read(0, nullptr, 1), 0);
    EXPECT_LT(dev->write(0, nullptr, 1), 0);
}

TEST_F(DiskioSdioTest, OffsetDeviceMapsLogicalSectorsToPhysicalSectors)
{
    static constexpr std::uint32_t kOffset = 32;
    fs::BlockDevice *dev = fs::sdioBlockDeviceWithOffset(kOffset);

    std::array<std::uint8_t, fs::kSectorSize> writeBuf{};
    writeBuf[0] = 0xa5;
    writeBuf[fs::kSectorSize - 1] = 0x5a;
    ASSERT_EQ(dev->write(0, writeBuf.data(), 1), 0);

    std::array<std::uint8_t, fs::kSectorSize> physical{};
    ASSERT_EQ(hal::sdioReadBlock(kOffset, physical.data()), hal::SdioError::Ok);
    EXPECT_EQ(physical[0], 0xa5);
    EXPECT_EQ(physical[fs::kSectorSize - 1], 0x5a);

    physical.fill(0xff);
    ASSERT_EQ(hal::sdioReadBlock(0, physical.data()), hal::SdioError::Ok);
    EXPECT_EQ(physical[0], 0u);
    EXPECT_EQ(physical[fs::kSectorSize - 1], 0u);
}

TEST_F(DiskioSdioTest, OffsetDeviceReportsReducedSectorCount)
{
    static constexpr std::uint32_t kOffset = 32;
    fs::BlockDevice *dev = fs::sdioBlockDeviceWithOffset(kOffset);

    EXPECT_EQ(dev->sectorCount(), 4096u - kOffset);
}

TEST_F(DiskioSdioTest, MultiBlockReadRejectsPhysicalEndSectorOverflow)
{
    fs::BlockDevice *dev = fs::sdioBlockDevice();

    std::array<std::uint8_t, fs::kSectorSize> buf{};
    EXPECT_LT(dev->read(0xFFFFFFFEu, buf.data(), 3), 0);
}

TEST_F(DiskioSdioTest, MultiBlockWriteRejectsPhysicalEndSectorOverflow)
{
    fs::BlockDevice *dev = fs::sdioBlockDevice();

    std::array<std::uint8_t, fs::kSectorSize> buf{};
    EXPECT_LT(dev->write(0xFFFFFFFEu, buf.data(), 3), 0);
}

TEST_F(DiskioSdioTest, OffsetMultiBlockTransferRejectsPhysicalEndSectorOverflow)
{
    static constexpr std::uint32_t kOffset = 32;
    fs::BlockDevice *dev = fs::sdioBlockDeviceWithOffset(kOffset);

    std::array<std::uint8_t, fs::kSectorSize> buf{};
    EXPECT_LT(dev->read(0xFFFFFFDFu, buf.data(), 2), 0);
    EXPECT_LT(dev->write(0xFFFFFFDFu, buf.data(), 2), 0);
}
