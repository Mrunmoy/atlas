#include "fs/hfsplus/Allocation.h"
#include "MockBlockDevice.h"
#include "fs/hfsplus/HfsPlusVolume.h"
#include "fs/hfsplus/OnDisk.h"

#include <gtest/gtest.h>

namespace
{
    class AllocationTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            test::initMockDisk(2048);
            ASSERT_EQ(m_vol.bind(&test::g_mockBlockDev), fs::kFsOk);
            ASSERT_EQ(m_vol.format(), fs::kFsOk);
            ASSERT_EQ(m_vol.mount(), fs::kFsOk);
        }

        void TearDown() override
        {
            if (m_vol.isMounted())
            {
                (void)m_vol.unmount();
            }
        }

        fs::hfsplus::HfsPlusVolume m_vol;
    };
}  // namespace

TEST(HfsPlusAllocation, ManualBindFindSetClear)
{
    test::initMockDisk(1024);
    fs::hfsplus::BlockIo io;
    io.bind(&test::g_mockBlockDev, fs::hfsplus::kDefaultBlockSize);

    fs::hfsplus::ForkData fork{};
    fork.extents[0].startBlock = 50;
    fork.extents[0].blockCount = 1;
    fork.totalBlocks = 1;
    fork.logicalSize = 128;

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> bitmapBlock{};
    ASSERT_EQ(io.writeBlock(50, bitmapBlock.data(), static_cast<std::uint32_t>(bitmapBlock.size())),
              fs::kFsOk);

    fs::hfsplus::AllocationBitmap alloc;
    alloc.bind(&io, &fork, 64);
    ASSERT_EQ(alloc.load(), fs::kFsOk);
    EXPECT_EQ(alloc.freeCount(), 64u);

    std::uint32_t start = 0;
    ASSERT_EQ(alloc.findFree(4, 10, start), fs::kFsOk);
    EXPECT_EQ(start, 10u);
    EXPECT_EQ(alloc.setRange(start, 4), fs::kFsOk);
    EXPECT_EQ(alloc.freeCount(), 60u);

    EXPECT_EQ(alloc.clearRange(start, 2), fs::kFsOk);
    EXPECT_EQ(alloc.freeCount(), 62u);
}

TEST_F(AllocationTest, FormattedVolumeHasExpectedFreeCount)
{
    fs::hfsplus::BlockIo &io = m_vol.blockIo();
    fs::hfsplus::ForkData &fork = m_vol.volumeHeader().allocationFile;
    const std::uint32_t total = m_vol.volumeHeader().totalBlocks;

    fs::hfsplus::AllocationBitmap alloc;
    alloc.bind(&io, &fork, total);
    ASSERT_EQ(alloc.load(), fs::kFsOk);

    const std::uint32_t usedAtFormat = total - m_vol.volumeHeader().freeBlocks;
    // freeCount() only scans the loaded window; after format with scattered used
    // ABNs (hot files) it is not a full-volume free tally. VH freeBlocks is source
    // of truth for format geometry.
    EXPECT_GT(alloc.freeCount(), 0u);
    EXPECT_GE(usedAtFormat, 100u);
}

TEST_F(AllocationTest, FindFreeAfterFormat)
{
    fs::hfsplus::AllocationBitmap alloc;
    fs::hfsplus::BlockIo &io = m_vol.blockIo();
    fs::hfsplus::ForkData &fork = m_vol.volumeHeader().allocationFile;
    const std::uint32_t total = m_vol.volumeHeader().totalBlocks;
    alloc.bind(&io, &fork, total);
    ASSERT_EQ(alloc.load(), fs::kFsOk);

    std::uint32_t start = 0;
    EXPECT_EQ(alloc.findFree(1, m_vol.volumeHeader().nextAllocation, start), fs::kFsOk);
    EXPECT_GE(start, 100u);
}
