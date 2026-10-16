#include "fs/hfsplus/BlockIo.h"
#include "MockBlockDevice.h"
#include "fs/hfsplus/OnDisk.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

namespace
{
    class BlockIoTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            test::initMockDisk(1024);
            m_io.bind(&test::g_mockBlockDev, fs::hfsplus::kDefaultBlockSize);
        }

        fs::hfsplus::BlockIo m_io;
    };
}  // namespace

TEST_F(BlockIoTest, BindRequiresDevice)
{
    fs::hfsplus::BlockIo io;
    io.bind(&test::g_mockBlockDev, fs::hfsplus::kDefaultBlockSize);
    EXPECT_EQ(io.blockSize(), fs::hfsplus::kDefaultBlockSize);
    EXPECT_EQ(io.sectorsPerBlock(), fs::hfsplus::kDefaultBlockSize / fs::kSectorSize);
}

TEST_F(BlockIoTest, ReadWriteBytesAcrossSectorBoundary)
{
    std::array<std::uint8_t, 64> payload{};
    for (std::uint32_t i = 0; i < payload.size(); ++i)
    {
        payload[i] = static_cast<std::uint8_t>(i + 1);
    }

    const std::uint64_t offset = 500;
    ASSERT_EQ(m_io.writeBytes(offset, payload.data(), static_cast<std::uint32_t>(payload.size())),
              fs::kFsOk);

    std::array<std::uint8_t, 64> out{};
    ASSERT_EQ(m_io.readBytes(offset, out.data(), static_cast<std::uint32_t>(out.size())),
              fs::kFsOk);
    EXPECT_EQ(std::memcmp(out.data(), payload.data(), payload.size()), 0);
}

TEST_F(BlockIoTest, ReadBlockWriteBlockRoundTrip)
{
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> block{};
    for (std::uint32_t i = 0; i < block.size(); ++i)
    {
        block[i] = static_cast<std::uint8_t>(i & 0xFF);
    }

    ASSERT_EQ(m_io.writeBlock(7, block.data(), static_cast<std::uint32_t>(block.size())),
              fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> readBack{};
    ASSERT_EQ(m_io.readBlock(7, readBack.data(), static_cast<std::uint32_t>(readBack.size())),
              fs::kFsOk);
    EXPECT_EQ(std::memcmp(readBack.data(), block.data(), block.size()), 0);
}

TEST_F(BlockIoTest, PartialSectorWritePreservesAdjacentBytes)
{
    const std::uint64_t sector0Off = 0;
    const std::uint64_t sector1Off = fs::kSectorSize;

    std::array<std::uint8_t, fs::kSectorSize> sector0{};
    std::array<std::uint8_t, fs::kSectorSize> sector1{};
    sector0.fill(0x11);
    sector1.fill(0x22);
    ASSERT_EQ(m_io.writeBytes(sector0Off, sector0.data(), fs::kSectorSize), fs::kFsOk);
    ASSERT_EQ(m_io.writeBytes(sector1Off, sector1.data(), fs::kSectorSize), fs::kFsOk);

    const std::array<std::uint8_t, 8> patch = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00, 0x11};
    ASSERT_EQ(m_io.writeBytes(508, patch.data(), static_cast<std::uint32_t>(patch.size())),
              fs::kFsOk);

    std::array<std::uint8_t, 16> span{};
    ASSERT_EQ(m_io.readBytes(504, span.data(), static_cast<std::uint32_t>(span.size())), fs::kFsOk);
    EXPECT_EQ(span[0], 0x11);
    EXPECT_EQ(span[1], 0x11);
    EXPECT_EQ(span[2], 0x11);
    EXPECT_EQ(span[3], 0x11);
    EXPECT_EQ(span[4], patch[0]);
    EXPECT_EQ(span[12], 0x22);
}

TEST_F(BlockIoTest, NullBufferReturnsInvalid)
{
    EXPECT_EQ(m_io.readBytes(0, nullptr, 16), fs::kFsErrInvalid);
    EXPECT_EQ(m_io.writeBytes(0, nullptr, 16), fs::kFsErrInvalid);
}

TEST_F(BlockIoTest, UnboundedByDefaultAllowsAnyInRangeAccess)
{
    // setTotalBlocks() is never called here (matches the pre-mount bootstrap
    // window, before the volume header's own totalBlocks is known) -- I/O
    // within the physical device stays unrestricted.
    std::array<std::uint8_t, 16> buf{};
    EXPECT_EQ(m_io.readBlock(127, buf.data(), static_cast<std::uint32_t>(buf.size())), fs::kFsOk);
}

TEST_F(BlockIoTest, RejectsBlockAtOrPastTotalBlocks)
{
    // 128 blocks of kDefaultBlockSize fit in the 1024-sector mock disk.
    m_io.setTotalBlocks(10);

    std::array<std::uint8_t, 16> buf{};
    EXPECT_EQ(m_io.readBlock(9, buf.data(), static_cast<std::uint32_t>(buf.size())), fs::kFsOk);
    EXPECT_EQ(m_io.writeBlock(9, buf.data(), static_cast<std::uint32_t>(buf.size())), fs::kFsOk);

    // Block 10 is the first block past the volume's declared 10-block extent
    // -- exactly what a corrupted extent/journal entry could point at.
    EXPECT_EQ(m_io.readBlock(10, buf.data(), static_cast<std::uint32_t>(buf.size())),
              fs::kFsErrCorrupt);
    EXPECT_EQ(m_io.writeBlock(10, buf.data(), static_cast<std::uint32_t>(buf.size())),
              fs::kFsErrCorrupt);

    // A wildly out-of-range ABN (the shape a corrupted 32-bit on-disk field
    // actually takes) must not overflow into an in-range check either.
    EXPECT_EQ(m_io.readBlock(0xFFFFFFF0u, buf.data(), static_cast<std::uint32_t>(buf.size())),
              fs::kFsErrCorrupt);
    EXPECT_EQ(m_io.writeBlock(0xFFFFFFF0u, buf.data(), static_cast<std::uint32_t>(buf.size())),
              fs::kFsErrCorrupt);
}

TEST_F(BlockIoTest, RejectsByteRangeStraddlingTotalBlocksBoundary)
{
    m_io.setTotalBlocks(10);
    const std::uint64_t volumeBytes =
        static_cast<std::uint64_t>(10) * fs::hfsplus::kDefaultBlockSize;

    std::array<std::uint8_t, 32> buf{};
    // Starts just inside the volume but the requested length runs past its end
    // -- the shape Journal's block_list_header replay produces for a
    // corrupted/oversized entry.
    EXPECT_EQ(m_io.readBytes(volumeBytes - 16, buf.data(), static_cast<std::uint32_t>(buf.size())),
              fs::kFsErrCorrupt);
    EXPECT_EQ(m_io.writeBytes(volumeBytes - 16, buf.data(), static_cast<std::uint32_t>(buf.size())),
              fs::kFsErrCorrupt);

    // Fully in range must still succeed.
    EXPECT_EQ(m_io.readBytes(volumeBytes - 32, buf.data(), static_cast<std::uint32_t>(buf.size())),
              fs::kFsOk);
}

TEST_F(BlockIoTest, RebindResetsTotalBlocksBound)
{
    m_io.setTotalBlocks(1);
    std::array<std::uint8_t, 16> buf{};
    ASSERT_EQ(m_io.readBlock(5, buf.data(), static_cast<std::uint32_t>(buf.size())),
              fs::kFsErrCorrupt);

    // A fresh bind() (the pre-mount bootstrap pattern) must not leave a stale
    // bound from a previous mount/format in place.
    m_io.bind(&test::g_mockBlockDev, fs::hfsplus::kDefaultBlockSize);
    EXPECT_EQ(m_io.readBlock(5, buf.data(), static_cast<std::uint32_t>(buf.size())), fs::kFsOk);
}
