#include "fs/hfsplus/Extents.h"
#include "MockBlockDevice.h"
#include "fs/hfsplus/BlockIo.h"
#include "fs/hfsplus/OnDisk.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

namespace
{
    class ExtentsTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            test::initMockDisk(2048);
            m_io.bind(&test::g_mockBlockDev, fs::hfsplus::kDefaultBlockSize);
        }

        fs::hfsplus::BlockIo m_io;
    };

    fs::hfsplus::ForkData makeTwoExtentFork()
    {
        fs::hfsplus::ForkData fork{};
        fork.extents[0].startBlock = 10;
        fork.extents[0].blockCount = 2;
        fork.extents[1].startBlock = 20;
        fork.extents[1].blockCount = 3;
        fork.totalBlocks = 5;
        fork.logicalSize = static_cast<std::uint64_t>(5) * fs::hfsplus::kDefaultBlockSize;
        fork.clumpSize = fs::hfsplus::kDefaultBlockSize;
        return fork;
    }
}  // namespace

TEST(HfsPlusExtents, ResolveFirstAndSecondExtent)
{
    const fs::hfsplus::ForkData fork = makeTwoExtentFork();

    std::uint32_t abn = 0;
    EXPECT_EQ(fs::hfsplus::ExtentMap::resolve(fork, 0, abn), fs::kFsOk);
    EXPECT_EQ(abn, 10u);
    EXPECT_EQ(fs::hfsplus::ExtentMap::resolve(fork, 1, abn), fs::kFsOk);
    EXPECT_EQ(abn, 11u);
    EXPECT_EQ(fs::hfsplus::ExtentMap::resolve(fork, 2, abn), fs::kFsOk);
    EXPECT_EQ(abn, 20u);
    EXPECT_EQ(fs::hfsplus::ExtentMap::resolve(fork, 4, abn), fs::kFsOk);
    EXPECT_EQ(abn, 22u);
    EXPECT_EQ(fs::hfsplus::ExtentMap::resolve(fork, 5, abn), fs::kFsErrInvalid);
}

TEST_F(ExtentsTest, ReadWriteForkAcrossExtentBoundary)
{
    fs::hfsplus::ForkData fork = makeTwoExtentFork();

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize * 2> blockA{};
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize * 3> blockB{};
    blockA.fill(0xAA);
    blockB.fill(0xBB);

    ASSERT_EQ(m_io.writeBlock(fork.extents[0].startBlock, blockA.data(),
                              static_cast<std::uint32_t>(blockA.size())),
              fs::kFsOk);
    ASSERT_EQ(m_io.writeBlock(fork.extents[1].startBlock, blockB.data(),
                              static_cast<std::uint32_t>(blockB.size())),
              fs::kFsOk);

    const std::uint64_t crossOffset =
        static_cast<std::uint64_t>(fork.extents[0].blockCount) * fs::hfsplus::kDefaultBlockSize -
        16;
    std::array<std::uint8_t, 32> out{};
    ASSERT_EQ(fs::hfsplus::ExtentMap::readFork(m_io, fork, crossOffset, out.data(),
                                               static_cast<std::uint32_t>(out.size())),
              fs::kFsOk);
    for (std::uint32_t i = 0; i < 16; ++i)
    {
        EXPECT_EQ(out[i], 0xAA);
    }
    for (std::uint32_t i = 16; i < 32; ++i)
    {
        EXPECT_EQ(out[i], 0xBB);
    }

    const std::array<std::uint8_t, 8> patch = {1, 2, 3, 4, 5, 6, 7, 8};
    ASSERT_EQ(fs::hfsplus::ExtentMap::writeFork(m_io, fork, crossOffset + 12, patch.data(),
                                                static_cast<std::uint32_t>(patch.size())),
              fs::kFsOk);

    std::array<std::uint8_t, 8> verify{};
    ASSERT_EQ(fs::hfsplus::ExtentMap::readFork(m_io, fork, crossOffset + 12, verify.data(),
                                               static_cast<std::uint32_t>(verify.size())),
              fs::kFsOk);
    EXPECT_EQ(std::memcmp(verify.data(), patch.data(), patch.size()), 0);
}

TEST(HfsPlusExtents, AppendExtentAddsSlot)
{
    // A non-contiguous append takes the next free extent slot.
    fs::hfsplus::ForkData fork{};
    fork.extents[0].startBlock = 5;
    fork.extents[0].blockCount = 1;
    fork.totalBlocks = 1;

    EXPECT_EQ(fs::hfsplus::ExtentMap::appendExtent(fork, 9, 2), fs::kFsOk);
    EXPECT_EQ(fork.extents[0].blockCount, 1u);
    EXPECT_EQ(fork.extents[1].startBlock, 9u);
    EXPECT_EQ(fork.extents[1].blockCount, 2u);
    EXPECT_EQ(fork.totalBlocks, 3u);
}

TEST(HfsPlusExtents, AppendExtentCoalescesContiguousGrowth)
{
    // Sequential growth must extend the last extent instead of burning a slot;
    // a fork only has 8 inline extents.
    fs::hfsplus::ForkData fork{};
    fork.extents[0].startBlock = 5;
    fork.extents[0].blockCount = 1;
    fork.totalBlocks = 1;

    EXPECT_EQ(fs::hfsplus::ExtentMap::appendExtent(fork, 6, 2), fs::kFsOk);
    EXPECT_EQ(fork.extents[0].startBlock, 5u);
    EXPECT_EQ(fork.extents[0].blockCount, 3u);
    EXPECT_EQ(fork.extents[1].blockCount, 0u);
    EXPECT_EQ(fork.totalBlocks, 3u);
}

TEST(HfsPlusExtents, AppendExtentRejectsWhenAllSlotsUsed)
{
    fs::hfsplus::ForkData fork{};
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        fork.extents[i].startBlock = 10 + i * 4;
        fork.extents[i].blockCount = 1;
    }
    fork.totalBlocks = 8;

    EXPECT_EQ(fs::hfsplus::ExtentMap::appendExtent(fork, 200, 1), fs::kFsErrNoSpace);
}
