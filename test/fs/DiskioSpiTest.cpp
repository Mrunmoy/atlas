#include <gtest/gtest.h>

#include "fs/DiskioSpi.h"
#include "hal/SdSpi.h"

#include "MockRegisters.h"

#include <array>

class DiskioSpiTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        test::resetMockState();
        ASSERT_EQ(hal::sdSpiInit(), hal::SdioError::Ok);
    }
};

TEST_F(DiskioSpiTest, ZeroLengthReadWriteAreNoOps)
{
    fs::BlockDevice *dev = fs::spiBlockDevice();

    EXPECT_EQ(dev->read(0, nullptr, 0), 0);
    EXPECT_EQ(dev->write(0, nullptr, 0), 0);
}

TEST_F(DiskioSpiTest, NullBuffersFailForNonZeroTransfers)
{
    fs::BlockDevice *dev = fs::spiBlockDevice();

    EXPECT_LT(dev->read(0, nullptr, 1), 0);
    EXPECT_LT(dev->write(0, nullptr, 1), 0);
}

TEST_F(DiskioSpiTest, OffsetDeviceMapsLogicalSectorsToPhysicalSectors)
{
    static constexpr std::uint32_t kOffset = 32;
    fs::BlockDevice *dev = fs::spiBlockDeviceWithOffset(kOffset);

    std::array<std::uint8_t, 512> writeBuf{};
    writeBuf[0] = 0xa5;
    ASSERT_EQ(dev->write(0, writeBuf.data(), 1), 0);

    ASSERT_EQ(test::g_sdSpiWriteBlockCalls.size(), 1u);
    EXPECT_EQ(test::g_sdSpiWriteBlockCalls[0].block, kOffset);
}

TEST_F(DiskioSpiTest, OffsetDeviceReportsReducedSectorCount)
{
    test::g_sdSpiBlockCount = 100;
    fs::BlockDevice *dev = fs::spiBlockDeviceWithOffset(32);
    EXPECT_EQ(dev->sectorCount(), 68u);
}
