#include "fs/hfsplus/Extents.h"
#include "MockBlockDevice.h"
#include "fs/hfsplus/BlockIo.h"
#include "fs/hfsplus/HfsPlusVolume.h"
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

TEST_F(ExtentsTest, OverflowAppendResolveReadWriteAndRemove)
{
    // Use a real formatted volume so the extents B-tree exists.
    fs::hfsplus::HfsPlusVolume vol;
    ASSERT_EQ(vol.bind(&test::g_mockBlockDev), fs::kFsOk);
    ASSERT_EQ(vol.format(), fs::kFsOk);
    ASSERT_EQ(vol.mount(), fs::kFsOk);

    fs::hfsplus::ForkData fork{};
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        fork.extents[i].startBlock = 100 + i * 3;
        fork.extents[i].blockCount = 1;
    }
    fork.totalBlocks = 8;
    fork.clumpSize = fs::hfsplus::kDefaultBlockSize;

    constexpr std::uint32_t kFileId = 42;
    auto &emap = vol.extentMap();

    // Ninth non-contiguous extent goes to the overflow tree.
    ASSERT_EQ(emap.appendExtentForFile(fork, kFileId, fs::hfsplus::kForkTypeData, 80, 2),
              fs::kFsOk);
    EXPECT_EQ(fork.totalBlocks, 10u);
    // Inline slots unchanged.
    EXPECT_EQ(fork.extents[7].startBlock, 100u + 7u * 3u);

    std::uint32_t abn = 0;
    ASSERT_EQ(emap.resolveFork(fork, kFileId, fs::hfsplus::kForkTypeData, 8, abn), fs::kFsOk);
    EXPECT_EQ(abn, 80u);
    ASSERT_EQ(emap.resolveFork(fork, kFileId, fs::hfsplus::kForkTypeData, 9, abn), fs::kFsOk);
    EXPECT_EQ(abn, 81u);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> pat{};
    pat.fill(0x5A);
    ASSERT_EQ(m_io.writeBlock(80, pat.data(), static_cast<std::uint32_t>(pat.size())), fs::kFsOk);
    pat.fill(0xA5);
    ASSERT_EQ(m_io.writeBlock(81, pat.data(), static_cast<std::uint32_t>(pat.size())), fs::kFsOk);

    const std::uint64_t off = static_cast<std::uint64_t>(8) * fs::hfsplus::kDefaultBlockSize;
    std::array<std::uint8_t, 16> out{};
    ASSERT_EQ(emap.readForkData(m_io, fork, kFileId, fs::hfsplus::kForkTypeData, off, out.data(),
                                static_cast<std::uint32_t>(out.size())),
              fs::kFsOk);
    for (std::uint8_t b : out)
    {
        EXPECT_EQ(b, 0x5A);
    }

    ASSERT_EQ(emap.removeOverflowForFile(kFileId, fs::hfsplus::kForkTypeData), fs::kFsOk);
    EXPECT_EQ(emap.resolveFork(fork, kFileId, fs::hfsplus::kForkTypeData, 8, abn),
              fs::kFsErrInvalid);

    ASSERT_EQ(vol.unmount(), fs::kFsOk);
}

TEST_F(ExtentsTest, OverflowSpillsIntoSecondRecordForSameFile)
{
    // P3-3: the only overflow-extent test appends exactly one 9th extent,
    // filling one slot of one overflow record. No test ever fills an
    // overflow record's 8 extent slots and spills into a SECOND overflow
    // record for the SAME file -- exactly the pattern a heavily fragmented,
    // long-lived file (a real macOS-authored volume's interop scenario)
    // produces. Exercises appendOverflow's "new record" path
    // (Extents.cpp:612-624), multi-record resolveFork/lookupOverflowRecord,
    // and forEachOverflowExtent/removeOverflowForFile spanning both records.
    fs::hfsplus::HfsPlusVolume vol;
    ASSERT_EQ(vol.bind(&test::g_mockBlockDev), fs::kFsOk);
    ASSERT_EQ(vol.format(), fs::kFsOk);
    ASSERT_EQ(vol.mount(), fs::kFsOk);

    fs::hfsplus::ForkData fork{};
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        fork.extents[i].startBlock = 100 + i * 3;
        fork.extents[i].blockCount = 1;
    }
    fork.totalBlocks = 8;
    fork.clumpSize = fs::hfsplus::kDefaultBlockSize;

    constexpr std::uint32_t kFileId = 77;
    auto &emap = vol.extentMap();

    // Fill all 8 slots of the first overflow record (logical blocks 8..15),
    // each a distinct non-contiguous single-block extent so none coalesce.
    for (std::uint32_t j = 0; j < 8; ++j)
    {
        ASSERT_EQ(
            emap.appendExtentForFile(fork, kFileId, fs::hfsplus::kForkTypeData, 200 + j * 3, 1),
            fs::kFsOk)
            << "j=" << j;
    }
    EXPECT_EQ(fork.totalBlocks, 16u);

    // The 9th overflow extent (logical block 16) must spill into a genuinely
    // new second overflow record for this same file.
    ASSERT_EQ(emap.appendExtentForFile(fork, kFileId, fs::hfsplus::kForkTypeData, 300, 2),
              fs::kFsOk);
    EXPECT_EQ(fork.totalBlocks, 18u);

    // Every logical block across both overflow records must resolve
    // correctly.
    std::uint32_t abn = 0;
    for (std::uint32_t j = 0; j < 8; ++j)
    {
        ASSERT_EQ(emap.resolveFork(fork, kFileId, fs::hfsplus::kForkTypeData, 8 + j, abn),
                  fs::kFsOk)
            << "j=" << j;
        EXPECT_EQ(abn, 200u + j * 3u);
    }
    ASSERT_EQ(emap.resolveFork(fork, kFileId, fs::hfsplus::kForkTypeData, 16, abn), fs::kFsOk);
    EXPECT_EQ(abn, 300u);
    ASSERT_EQ(emap.resolveFork(fork, kFileId, fs::hfsplus::kForkTypeData, 17, abn), fs::kFsOk);
    EXPECT_EQ(abn, 301u);

    // forEachOverflowExtent must visit all 9 overflow extents across both
    // records.
    struct VisitCtx
    {
        std::uint32_t count = 0;
        std::uint32_t totalBlocks = 0;
    } visitCtx;
    ASSERT_EQ(emap.forEachOverflowExtent(
                  kFileId, fs::hfsplus::kForkTypeData,
                  [](std::uint32_t, std::uint32_t blockCount, void *ctx)
                  {
                      auto *v = static_cast<VisitCtx *>(ctx);
                      ++v->count;
                      v->totalBlocks += blockCount;
                      return true;
                  },
                  &visitCtx),
              fs::kFsOk);
    EXPECT_EQ(visitCtx.count, 9u);
    EXPECT_EQ(visitCtx.totalBlocks, 10u);  // 8 x 1-block + 1 x 2-block

    // Removal must clean up both records.
    ASSERT_EQ(emap.removeOverflowForFile(kFileId, fs::hfsplus::kForkTypeData), fs::kFsOk);
    EXPECT_EQ(emap.resolveFork(fork, kFileId, fs::hfsplus::kForkTypeData, 8, abn),
              fs::kFsErrInvalid);
    EXPECT_EQ(emap.resolveFork(fork, kFileId, fs::hfsplus::kForkTypeData, 16, abn),
              fs::kFsErrInvalid);

    ASSERT_EQ(vol.unmount(), fs::kFsOk);
}

TEST_F(ExtentsTest, OverflowTreeGrowsBeyondSingleLeafNode)
{
    // The extents-overflow B-tree's split path (BTree::splitLeaf/splitIndex)
    // was previously only exercised indirectly by the catalog tree's tests;
    // drive the extents overflow tree itself past a single 4096-byte leaf's
    // record capacity and confirm it grows (depth increases / multiple leaf
    // nodes) instead of silently failing or corrupting existing records.
    fs::hfsplus::HfsPlusVolume vol;
    ASSERT_EQ(vol.bind(&test::g_mockBlockDev), fs::kFsOk);
    ASSERT_EQ(vol.format(), fs::kFsOk);
    ASSERT_EQ(vol.mount(), fs::kFsOk);

    auto &emap = vol.extentMap();

    fs::hfsplus::BtHeader before{};
    ASSERT_EQ(vol.extentsTree().readHeader(before), fs::kFsOk);
    ASSERT_EQ(before.leafRecords, 0u);

    // 200 distinct files, each pushed one non-contiguous extent past its 8
    // inline slots -- comfortably more than the ~50 records a single
    // 4096-byte leaf node can hold, forcing at least one split.
    constexpr std::uint32_t kFileCount = 200;
    for (std::uint32_t fileId = 1000; fileId < 1000 + kFileCount; ++fileId)
    {
        fs::hfsplus::ForkData fork{};
        for (std::uint32_t i = 0; i < 8; ++i)
        {
            fork.extents[i].startBlock = fileId * 100 + i * 3;
            fork.extents[i].blockCount = 1;
        }
        fork.totalBlocks = 8;
        fork.clumpSize = fs::hfsplus::kDefaultBlockSize;

        ASSERT_EQ(emap.appendExtentForFile(fork, fileId, fs::hfsplus::kForkTypeData,
                                           fileId * 100 + 80, 2),
                  fs::kFsOk)
            << "fileId=" << fileId;
        EXPECT_EQ(fork.totalBlocks, 10u);
    }

    fs::hfsplus::BtHeader after{};
    ASSERT_EQ(vol.extentsTree().readHeader(after), fs::kFsOk);
    EXPECT_EQ(after.leafRecords, kFileCount);
    EXPECT_GT(after.depth, before.depth);
    EXPECT_GT(after.totalNodes, 1u);

    // Every file's overflow extent must still resolve correctly after the
    // tree has split multiple times.
    for (std::uint32_t fileId = 1000; fileId < 1000 + kFileCount; ++fileId)
    {
        fs::hfsplus::ForkData fork{};
        for (std::uint32_t i = 0; i < 8; ++i)
        {
            fork.extents[i].startBlock = fileId * 100 + i * 3;
            fork.extents[i].blockCount = 1;
        }
        fork.totalBlocks = 10;

        std::uint32_t abn = 0;
        ASSERT_EQ(emap.resolveFork(fork, fileId, fs::hfsplus::kForkTypeData, 8, abn), fs::kFsOk)
            << "fileId=" << fileId;
        EXPECT_EQ(abn, fileId * 100 + 80);
        ASSERT_EQ(emap.resolveFork(fork, fileId, fs::hfsplus::kForkTypeData, 9, abn), fs::kFsOk);
        EXPECT_EQ(abn, fileId * 100 + 81);
    }

    ASSERT_EQ(vol.unmount(), fs::kFsOk);
}

TEST(HfsPlusExtents, ResolveRejectsWrappingStartBlock)
{
    // Hostile extent: startBlock near UINT32_MAX so start+remaining wraps to a
    // low ABN (e.g. the volume header). Must return corrupt, not a wrapped ABN.
    fs::hfsplus::ForkData fork{};
    fork.extents[0].startBlock = 0xFFFFFFF0u;
    fork.extents[0].blockCount = 32u;
    fork.totalBlocks = 32u;

    std::uint32_t abn = 0;
    EXPECT_EQ(fs::hfsplus::ExtentMap::resolve(fork, 0, abn), fs::kFsOk);
    EXPECT_EQ(abn, 0xFFFFFFF0u);
    EXPECT_EQ(fs::hfsplus::ExtentMap::resolve(fork, 16, abn), fs::kFsErrCorrupt);
}
