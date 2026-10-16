#include <gtest/gtest.h>

#include "fs/DiskioUsb.h"
#include "hal/UsbMsc.h"

#include "MockRegisters.h"

#include <array>

class DiskioUsbTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        test::resetMockState();
        test::enableMockUsbMscStick(4096);
        ASSERT_EQ(hal::usbMscInit(), 0);
    }

    void TearDown() override
    {
        hal::usbMscDeinit();
    }
};

TEST_F(DiskioUsbTest, ZeroLengthReadWriteAreNoOps)
{
    fs::BlockDevice *dev = fs::usbBlockDevice();
    EXPECT_EQ(dev->read(0, nullptr, 0), 0);
    EXPECT_EQ(dev->write(0, nullptr, 0), 0);
}

TEST_F(DiskioUsbTest, NullBuffersFailForNonZeroTransfers)
{
    fs::BlockDevice *dev = fs::usbBlockDevice();
    EXPECT_LT(dev->read(0, nullptr, 1), 0);
    EXPECT_LT(dev->write(0, nullptr, 1), 0);
}

TEST_F(DiskioUsbTest, OffsetDeviceMapsLogicalSectorsToPhysicalSectors)
{
    static constexpr std::uint32_t kOffset = 32;
    fs::BlockDevice *dev = fs::usbBlockDeviceWithOffset(kOffset);

    std::array<std::uint8_t, fs::kSectorSize> writeBuf{};
    writeBuf[0] = 0xa5;
    writeBuf[fs::kSectorSize - 1] = 0x5a;
    ASSERT_EQ(dev->write(0, writeBuf.data(), 1), 0);

    std::array<std::uint8_t, fs::kSectorSize> physical{};
    ASSERT_EQ(hal::usbMscRead(kOffset, physical.data(), 1), 0);
    EXPECT_EQ(physical[0], 0xa5);
    EXPECT_EQ(physical[fs::kSectorSize - 1], 0x5a);
}

TEST_F(DiskioUsbTest, OffsetDeviceReportsReducedSectorCount)
{
    static constexpr std::uint32_t kOffset = 32;
    fs::BlockDevice *dev = fs::usbBlockDeviceWithOffset(kOffset);
    EXPECT_EQ(dev->sectorCount(), 4096u - kOffset);
}

TEST_F(DiskioUsbTest, MultiBlockReadRejectsPhysicalEndSectorOverflow)
{
    fs::BlockDevice *dev = fs::usbBlockDevice();
    std::array<std::uint8_t, fs::kSectorSize> buf{};
    EXPECT_LT(dev->read(0xFFFFFFFEu, buf.data(), 3), 0);
}
