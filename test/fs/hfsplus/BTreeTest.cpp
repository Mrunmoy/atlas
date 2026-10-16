#include "fs/hfsplus/BTree.h"
#include "MockBlockDevice.h"
#include "fs/hfsplus/Catalog.h"
#include "fs/hfsplus/Endian.h"
#include "fs/hfsplus/Extents.h"
#include "fs/hfsplus/HfsPlusVolume.h"
#include "fs/hfsplus/OnDisk.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstring>

namespace
{
    using NodeBuf = std::array<std::uint8_t, fs::hfsplus::kCatalogNodeSize>;

    class BTreeTest : public ::testing::Test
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

        // Reads a catalog node straight off the mock disk so assertions see the
        // real on-disk bytes rather than anything the BTree accessors derive.
        void readRawNode(std::uint32_t nodeNum, NodeBuf &out)
        {
            const std::uint64_t offset =
                static_cast<std::uint64_t>(nodeNum) * fs::hfsplus::kCatalogNodeSize;
            ASSERT_EQ(fs::hfsplus::ExtentMap::readFork(m_vol.blockIo(),
                                                       m_vol.volumeHeader().catalogFile, offset,
                                                       out.data(), fs::hfsplus::kCatalogNodeSize),
                      fs::kFsOk);
        }

        static std::uint16_t rawRecordOffset(const NodeBuf &node, std::uint16_t index)
        {
            return fs::hfsplus::loadBe16(node.data() + fs::hfsplus::kCatalogNodeSize -
                                         2 * (index + 1));
        }

        // Writes a catalog node's raw bytes straight to the mock disk, bypassing
        // BTree entirely, so tests can inject a hostile/corrupted node exactly as
        // a bad SD card or crafted foreign volume would present one.
        void writeRawNode(std::uint32_t nodeNum, const NodeBuf &in)
        {
            const std::uint64_t offset =
                static_cast<std::uint64_t>(nodeNum) * fs::hfsplus::kCatalogNodeSize;
            ASSERT_EQ(fs::hfsplus::ExtentMap::writeFork(m_vol.blockIo(),
                                                        m_vol.volumeHeader().catalogFile, offset,
                                                        in.data(), fs::hfsplus::kCatalogNodeSize),
                      fs::kFsOk);
        }

        fs::hfsplus::HfsPlusVolume m_vol;
    };
}  // namespace

TEST_F(BTreeTest, SearchFindsRootFolderRecord)
{
    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/", st), fs::kFsOk);
    EXPECT_TRUE((st.attributes & fs::kAttrDirectory) != 0);
}

TEST_F(BTreeTest, InsertManyKeysViaCatalogForcesSearch)
{
    for (std::uint32_t i = 0; i < 40; ++i)
    {
        char path[32];
        std::snprintf(path, sizeof(path), "/file%03u.txt", i);
        const std::int32_t h = m_vol.open(path, fs::kFsCreate | fs::kFsWrite);
        ASSERT_GE(h, 0) << path;
        const std::uint8_t byte = static_cast<std::uint8_t>(i);
        ASSERT_EQ(m_vol.write(h, &byte, 1), 1);
        ASSERT_EQ(m_vol.close(h), fs::kFsOk);
    }

    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);

    for (std::uint32_t i = 0; i < 40; ++i)
    {
        char path[32];
        std::snprintf(path, sizeof(path), "/file%03u.txt", i);
        fs::FileStat st{};
        EXPECT_EQ(m_vol.stat(path, st), fs::kFsOk);
        EXPECT_EQ(st.size, 1u);
    }

    char lastPath[32];
    std::snprintf(lastPath, sizeof(lastPath), "/file039.txt");
    const std::int32_t h = m_vol.open(lastPath, fs::kFsRead);
    ASSERT_GE(h, 0);
    std::uint8_t byte = 0;
    EXPECT_EQ(m_vol.read(h, &byte, 1), 1);
    EXPECT_EQ(byte, 39u);
    EXPECT_EQ(m_vol.close(h), fs::kFsOk);
}

TEST_F(BTreeTest, DirectBTreeInsertAndSearch)
{
    fs::hfsplus::BlockIo &io = m_vol.blockIo();
    fs::hfsplus::ForkData &fork = m_vol.volumeHeader().catalogFile;
    std::array<std::uint8_t, fs::hfsplus::kCatalogNodeSize> nodeBuf{};

    fs::hfsplus::BTree tree;
    tree.bind(&io, &fork, nodeBuf.data());

    fs::hfsplus::BtHeader hdr{};
    ASSERT_EQ(tree.readHeader(hdr), fs::kFsOk);
    EXPECT_EQ(hdr.root, 1u);
    EXPECT_GE(hdr.depth, 1u);

    std::array<std::uint16_t, 4> nameBe = {0x0061, 0x0062, 0x0063, 0x0064};
    std::array<std::uint8_t, 520> key{};
    std::uint16_t keyLen = 0;
    ASSERT_EQ(fs::hfsplus::Catalog::encodeCatalogKey(
                  fs::hfsplus::kCnRootFolder, nameBe.data(), 4, key.data(),
                  static_cast<std::uint16_t>(key.size()), keyLen),
              fs::kFsOk);

    fs::hfsplus::CatalogFileRecord rec{};
    rec.fileId = 99;
    std::array<std::uint8_t, 512> recBuf{};
    std::uint16_t recLen = 0;
    ASSERT_EQ(fs::hfsplus::Catalog::encodeFileRecord(
                  rec, recBuf.data(), static_cast<std::uint16_t>(recBuf.size()), recLen),
              fs::kFsOk);

    fs::hfsplus::CatalogCompareCtx ctx{};
    ctx.caseSensitive = false;
    ASSERT_EQ(tree.insert(key.data(), keyLen, recBuf.data(), recLen,
                          fs::hfsplus::Catalog::catalogKeyCompare, &ctx),
              fs::kFsOk);

    std::uint32_t nodeNum = 0;
    std::uint16_t recIndex = 0;
    bool found = false;
    ASSERT_EQ(tree.search(key.data(), keyLen, fs::hfsplus::Catalog::catalogKeyCompare, &ctx,
                          nodeNum, recIndex, found),
              fs::kFsOk);
    EXPECT_TRUE(found);
}

TEST_F(BTreeTest, HeaderNodeUsesTn1150ThreeRecordLayout)
{
    NodeBuf node{};
    readRawNode(0, node);

    // BTNodeDescriptor: no siblings, kind = header, height 0, 3 records.
    EXPECT_EQ(fs::hfsplus::loadBe32(node.data() + 0), 0u);
    EXPECT_EQ(fs::hfsplus::loadBe32(node.data() + 4), 0u);
    EXPECT_EQ(node[8], fs::hfsplus::kNodeHeader);
    EXPECT_EQ(node[9], 0);
    EXPECT_EQ(fs::hfsplus::loadBe16(node.data() + 10), fs::hfsplus::kBtHeaderNodeRecords);

    // Header record at 14, user data record at 120, map record at 248, and the
    // free-space offset closes the node just above the offset table.
    EXPECT_EQ(rawRecordOffset(node, 0), fs::hfsplus::kBtNodeDescSize);
    EXPECT_EQ(rawRecordOffset(node, 1), fs::hfsplus::kBtHeaderDataOffset);
    EXPECT_EQ(rawRecordOffset(node, 2), fs::hfsplus::kBtMapRecOffset);
    EXPECT_EQ(rawRecordOffset(node, 3), fs::hfsplus::kCatalogNodeSize - 8);
}

TEST_F(BTreeTest, HeaderRecordFieldsAreAtTn1150Offsets)
{
    NodeBuf node{};
    readRawNode(0, node);
    const std::uint8_t *h = node.data() + fs::hfsplus::kBtNodeDescSize;

    EXPECT_EQ(fs::hfsplus::loadBe16(h + 18), fs::hfsplus::kCatalogNodeSize);
    EXPECT_EQ(fs::hfsplus::loadBe16(h + 20), fs::hfsplus::kCatalogKeyMaxLength);
    EXPECT_EQ(fs::hfsplus::loadBe32(h + 22), fs::hfsplus::kFormatCatalogNodes);
    EXPECT_EQ(fs::hfsplus::loadBe32(h + 26), fs::hfsplus::kFormatCatalogNodes - 2);
    // btreeType at 36, keyCompareType at 37, attributes at 38 -- not 33/34.
    EXPECT_EQ(h[36], fs::hfsplus::kBtreeTypeHfs);
    EXPECT_EQ(h[37], 0xCF);
    EXPECT_EQ(fs::hfsplus::loadBe32(h + 38),
              fs::hfsplus::kBtBigKeysMask | fs::hfsplus::kBtVariableIndexKeysMask);
}

TEST_F(BTreeTest, HeaderNodeMapRecordMarksUsedNodes)
{
    NodeBuf node{};
    readRawNode(0, node);
    const std::uint8_t *map = node.data() + fs::hfsplus::kBtMapRecOffset;

    // Node 0 (header) and node 1 (root leaf) are allocated, node 2 onward is free.
    EXPECT_EQ(map[0], 0xC0);
    EXPECT_EQ(map[1], 0x00);
}

TEST_F(BTreeTest, LeafRecordsHaveNoDataLengthField)
{
    // TN1150 record framing is [keyLen u16][key][pad to even][data]; the data
    // length comes from the next record's offset. The root folder record is the
    // first leaf record, so its 88-byte payload must start right after the key.
    NodeBuf node{};
    readRawNode(1, node);

    ASSERT_EQ(node[8], fs::hfsplus::kNodeLeaf);
    ASSERT_EQ(fs::hfsplus::loadBe16(node.data() + 10), 4u);

    const std::uint16_t rec0 = rawRecordOffset(node, 0);
    EXPECT_EQ(rec0, fs::hfsplus::kBtNodeDescSize);

    const std::uint16_t keyLen = fs::hfsplus::loadBe16(node.data() + rec0);
    EXPECT_EQ(fs::hfsplus::loadBe32(node.data() + rec0 + 2), fs::hfsplus::kCnRootParent);

    const std::uint16_t dataOff = static_cast<std::uint16_t>(rec0 + 2 + keyLen);
    ASSERT_EQ(dataOff % 2, 0);
    // Under the old framing this held the u16 data length instead.
    EXPECT_EQ(static_cast<std::int16_t>(fs::hfsplus::loadBe16(node.data() + dataOff)),
              fs::hfsplus::kCatalogFolderRecord);

    const std::uint16_t rec1 = rawRecordOffset(node, 1);
    EXPECT_EQ(rec1 - dataOff, fs::hfsplus::kCatalogFolderRecordSize);

    // Record 1 is the root thread: key (root folder id, empty name).
    const std::uint16_t threadKeyLen = fs::hfsplus::loadBe16(node.data() + rec1);
    EXPECT_EQ(threadKeyLen, 6u);
    EXPECT_EQ(fs::hfsplus::loadBe32(node.data() + rec1 + 2), fs::hfsplus::kCnRootFolder);
    const std::uint16_t threadDataOff = static_cast<std::uint16_t>(rec1 + 2 + threadKeyLen);
    EXPECT_EQ(static_cast<std::int16_t>(fs::hfsplus::loadBe16(node.data() + threadDataOff)),
              fs::hfsplus::kCatalogFolderThreadRecord);
}

TEST_F(BTreeTest, IndexRecordDataIsFourByteChildNode)
{
    // Force at least one leaf split so the root becomes an index node, then check
    // that each index record carries exactly a 4-byte child node number.
    char path[32];
    for (int i = 0; i < 60; ++i)
    {
        std::snprintf(path, sizeof(path), "/idx%03d", i);
        ASSERT_EQ(m_vol.mkdir(path), fs::kFsOk) << path;
    }

    fs::hfsplus::BlockIo &io = m_vol.blockIo();
    fs::hfsplus::ForkData &fork = m_vol.volumeHeader().catalogFile;
    NodeBuf nodeBuf{};
    fs::hfsplus::BTree tree;
    tree.bind(&io, &fork, nodeBuf.data());

    fs::hfsplus::BtHeader hdr{};
    ASSERT_EQ(tree.readHeader(hdr), fs::kFsOk);
    ASSERT_GE(hdr.depth, 2u) << "expected a split to promote an index root";

    NodeBuf root{};
    readRawNode(hdr.root, root);
    ASSERT_EQ(root[8], fs::hfsplus::kNodeIndex);

    const std::uint16_t numRecords = fs::hfsplus::loadBe16(root.data() + 10);
    ASSERT_GE(numRecords, 2u);
    for (std::uint16_t i = 0; i < numRecords; ++i)
    {
        const std::uint16_t off = rawRecordOffset(root, i);
        const std::uint16_t keyLen = fs::hfsplus::loadBe16(root.data() + off);
        const std::uint16_t dataOff = static_cast<std::uint16_t>((off + 2 + keyLen + 1) & ~1);
        const std::uint16_t next = rawRecordOffset(root, static_cast<std::uint16_t>(i + 1));
        EXPECT_EQ(next - dataOff, 4) << "index record " << i;

        const std::uint32_t child = fs::hfsplus::loadBe32(root.data() + dataOff);
        EXPECT_GT(child, 0u);
        EXPECT_LT(child, hdr.totalNodes);
    }
}

TEST_F(BTreeTest, AllocatedNodesTrackFreeNodeCount)
{
    fs::hfsplus::BlockIo &io = m_vol.blockIo();
    fs::hfsplus::ForkData &fork = m_vol.volumeHeader().catalogFile;
    NodeBuf nodeBuf{};
    fs::hfsplus::BTree tree;
    tree.bind(&io, &fork, nodeBuf.data());

    fs::hfsplus::BtHeader before{};
    ASSERT_EQ(tree.readHeader(before), fs::kFsOk);
    EXPECT_EQ(before.totalNodes, fs::hfsplus::kFormatCatalogNodes);
    EXPECT_EQ(before.freeNodes, fs::hfsplus::kFormatCatalogNodes - 2);

    char path[32];
    for (int i = 0; i < 60; ++i)
    {
        std::snprintf(path, sizeof(path), "/free%03d", i);
        ASSERT_EQ(m_vol.mkdir(path), fs::kFsOk) << path;
    }

    fs::hfsplus::BtHeader after{};
    ASSERT_EQ(tree.readHeader(after), fs::kFsOk);
    // totalNodes is the fork size and never changes; splits consume free nodes.
    EXPECT_EQ(after.totalNodes, fs::hfsplus::kFormatCatalogNodes);
    EXPECT_LT(after.freeNodes, before.freeNodes);

    NodeBuf hdr{};
    readRawNode(0, hdr);
    const std::uint8_t *map = hdr.data() + fs::hfsplus::kBtMapRecOffset;
    std::uint32_t setBits = 0;
    for (std::uint32_t n = 0; n < after.totalNodes; ++n)
    {
        if ((map[n >> 3] & static_cast<std::uint8_t>(0x80u >> (n & 7u))) != 0)
        {
            ++setBits;
        }
    }
    EXPECT_EQ(setBits, after.totalNodes - after.freeNodes);
}

TEST_F(BTreeTest, InsertOverHundredRecordsCausesIndexSplitAndGrowsDepth)
{
    // Paths are capped at kMaxPathLen (64). Use near-max names so leaves/index
    // fill quickly and the root index splits within the catalog node budget.
    char path[fs::kMaxPathLen];
    for (int i = 0; i < 350; ++i)
    {
        // 3 + 3 digits + 1 + 50 pad = 57 chars under the 63-usable limit.
        std::snprintf(path, sizeof(path), "/L%03d_XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX",
                      i);
        ASSERT_LT(std::strlen(path), fs::kMaxPathLen);
        ASSERT_EQ(m_vol.mkdir(path), fs::kFsOk) << path << " i=" << i;
    }

    fs::hfsplus::BlockIo &io = m_vol.blockIo();
    fs::hfsplus::ForkData &fork = m_vol.volumeHeader().catalogFile;
    NodeBuf nodeBuf{};
    fs::hfsplus::BTree tree;
    tree.bind(&io, &fork, nodeBuf.data());

    fs::hfsplus::BtHeader hdr{};
    ASSERT_EQ(tree.readHeader(hdr), fs::kFsOk);
    EXPECT_GE(hdr.depth, 3u) << "index split should grow depth beyond 2; freeNodes="
                              << hdr.freeNodes << " leafRecords=" << hdr.leafRecords
                              << " depth=" << hdr.depth;

    for (int i : {0, 175, 349})
    {
        std::snprintf(path, sizeof(path), "/L%03d_XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX",
                      i);
        fs::FileStat st{};
        EXPECT_EQ(m_vol.stat(path, st), fs::kFsOk) << path;
        EXPECT_TRUE((st.attributes & fs::kAttrDirectory) != 0);
    }
}

TEST_F(BTreeTest, DeleteAllRecordsInLeafCollapsesAndReclaimsNode)
{
    char path[32];
    for (int i = 0; i < 80; ++i)
    {
        std::snprintf(path, sizeof(path), "/recl%03d", i);
        ASSERT_EQ(m_vol.mkdir(path), fs::kFsOk) << path;
    }

    fs::hfsplus::BlockIo &io = m_vol.blockIo();
    fs::hfsplus::ForkData &fork = m_vol.volumeHeader().catalogFile;
    NodeBuf nodeBuf{};
    fs::hfsplus::BTree tree;
    tree.bind(&io, &fork, nodeBuf.data());

    fs::hfsplus::BtHeader before{};
    ASSERT_EQ(tree.readHeader(before), fs::kFsOk);
    ASSERT_GE(before.depth, 2u);
    const std::uint32_t freeBefore = before.freeNodes;

    // Remove everything we created; empty leaves should return to the free map.
    for (int i = 0; i < 80; ++i)
    {
        std::snprintf(path, sizeof(path), "/recl%03d", i);
        ASSERT_EQ(m_vol.remove(path), fs::kFsOk) << path;
    }

    fs::hfsplus::BtHeader after{};
    ASSERT_EQ(tree.readHeader(after), fs::kFsOk);
    EXPECT_GT(after.freeNodes, freeBefore);

    NodeBuf hdr{};
    readRawNode(0, hdr);
    const std::uint8_t *map = hdr.data() + fs::hfsplus::kBtMapRecOffset;
    std::uint32_t setBits = 0;
    for (std::uint32_t n = 0; n < after.totalNodes; ++n)
    {
        if ((map[n >> 3] & static_cast<std::uint8_t>(0x80u >> (n & 7u))) != 0)
        {
            ++setBits;
        }
    }
    EXPECT_EQ(setBits, after.totalNodes - after.freeNodes);
}

TEST_F(BTreeTest, SustainedChurnAtDeepIndexReusesReclaimedNodes)
{
    // P2-11: prior tests exercise split (insert-only, reaching depth>=3) and
    // full-teardown reclaim (delete everything in one pass) in isolation,
    // but never interleave partial deletes with a deep tree, then more
    // inserts, to confirm reclaimed-node reuse and search correctness
    // survive that combination -- precisely the access pattern where
    // free-node-map/bitmap drift or stale-key bugs tend to hide.
    auto pathFor = [](char *buf, std::size_t bufSize, int i)
    {
        std::snprintf(buf, bufSize, "/L%03d_XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX", i);
    };

    char path[fs::kMaxPathLen];
    constexpr int kTotal = 350;
    for (int i = 0; i < kTotal; ++i)
    {
        pathFor(path, sizeof(path), i);
        ASSERT_LT(std::strlen(path), fs::kMaxPathLen);
        ASSERT_EQ(m_vol.mkdir(path), fs::kFsOk) << path << " i=" << i;
    }

    fs::hfsplus::BlockIo &io = m_vol.blockIo();
    fs::hfsplus::ForkData &fork = m_vol.volumeHeader().catalogFile;
    NodeBuf nodeBuf{};
    fs::hfsplus::BTree tree;
    tree.bind(&io, &fork, nodeBuf.data());

    fs::hfsplus::BtHeader afterInsert{};
    ASSERT_EQ(tree.readHeader(afterInsert), fs::kFsOk);
    ASSERT_GE(afterInsert.depth, 3u) << "test setup expects a deep index, matching "
                                        "InsertOverHundredRecordsCausesIndexSplitAndGrowsDepth";

    // Partial teardown: remove a contiguous middle range (not a full-pass).
    // Names sort lexicographically ("L100_..." < "L101_..." < ...), so a
    // contiguous range empties whichever leaves held exactly that range --
    // forcing real partial merges/node reclaim in the middle of the tree,
    // while leaves holding the untouched ranges on either side stay standing.
    std::array<bool, kTotal> stillPresent{};
    stillPresent.fill(true);
    constexpr int kDeleteBegin = 100;
    constexpr int kDeleteEnd = 250;  // exclusive
    for (int i = kDeleteBegin; i < kDeleteEnd; ++i)
    {
        pathFor(path, sizeof(path), i);
        ASSERT_EQ(m_vol.remove(path), fs::kFsOk) << path << " i=" << i;
        stillPresent[static_cast<std::size_t>(i)] = false;
    }

    fs::hfsplus::BtHeader afterDelete{};
    ASSERT_EQ(tree.readHeader(afterDelete), fs::kFsOk);
    EXPECT_GT(afterDelete.freeNodes, afterInsert.freeNodes)
        << "partial teardown should reclaim at least some nodes";

    // Create more entries so previously-reclaimed nodes are handed back out.
    constexpr int kMoreStart = kTotal;
    constexpr int kMoreCount = 150;
    for (int i = kMoreStart; i < kMoreStart + kMoreCount; ++i)
    {
        pathFor(path, sizeof(path), i);
        ASSERT_EQ(m_vol.mkdir(path), fs::kFsOk) << path << " i=" << i;
    }

    // Every surviving original entry, and every newly-created one, must
    // still resolve correctly; every deleted one must be genuinely gone.
    for (int i = 0; i < kTotal; ++i)
    {
        pathFor(path, sizeof(path), i);
        fs::FileStat st{};
        if (stillPresent[static_cast<std::size_t>(i)])
        {
            EXPECT_EQ(m_vol.stat(path, st), fs::kFsOk) << path << " i=" << i;
            EXPECT_TRUE((st.attributes & fs::kAttrDirectory) != 0);
        }
        else
        {
            EXPECT_EQ(m_vol.stat(path, st), fs::kFsErrNotFound) << path << " i=" << i;
        }
    }
    for (int i = kMoreStart; i < kMoreStart + kMoreCount; ++i)
    {
        pathFor(path, sizeof(path), i);
        fs::FileStat st{};
        EXPECT_EQ(m_vol.stat(path, st), fs::kFsOk) << path << " i=" << i;
    }

    // Free-node bitmap must exactly match the header's own accounting
    // (same consistency check as DeleteAllRecordsInLeafCollapsesAndReclaimsNode).
    fs::hfsplus::BtHeader final_{};
    ASSERT_EQ(tree.readHeader(final_), fs::kFsOk);
    NodeBuf hdrNode{};
    readRawNode(0, hdrNode);
    const std::uint8_t *map = hdrNode.data() + fs::hfsplus::kBtMapRecOffset;
    std::uint32_t setBits = 0;
    for (std::uint32_t n = 0; n < final_.totalNodes; ++n)
    {
        if ((map[n >> 3] & static_cast<std::uint8_t>(0x80u >> (n & 7u))) != 0)
        {
            ++setBits;
        }
    }
    EXPECT_EQ(setBits, final_.totalNodes - final_.freeNodes);
}

namespace
{
    struct ExtendTestCtx
    {
        fs::hfsplus::ForkData *fork = nullptr;
        std::uint16_t nodeSize = 0;
        std::uint32_t calls = 0;
        std::uint32_t lastAddNodes = 0;
    };

    std::int32_t extendTestHandler(void *ctx, std::uint32_t addNodes)
    {
        auto *c = static_cast<ExtendTestCtx *>(ctx);
        ++c->calls;
        c->lastAddNodes = addNodes;
        const std::uint32_t currentNodes =
            static_cast<std::uint32_t>(c->fork->logicalSize / c->nodeSize);
        const std::uint64_t need =
            static_cast<std::uint64_t>(currentNodes + addNodes) * c->nodeSize;
        const std::uint64_t capacityBytes =
            static_cast<std::uint64_t>(c->fork->totalBlocks) * fs::hfsplus::kDefaultBlockSize;
        if (need > capacityBytes)
        {
            return fs::kFsErrNoSpace;
        }
        c->fork->logicalSize = need;
        return fs::kFsOk;
    }
}  // namespace

TEST(BTree, AllocateNodeExtendsWithinMapCapacity)
{
    // Physical fork holds 16 nodes; header claims only 3 used with no free nodes.
    test::initMockDisk(256);
    fs::hfsplus::BlockIo io;
    io.bind(&test::g_mockBlockDev, fs::hfsplus::kDefaultBlockSize);

    constexpr std::uint16_t kNodeSize = fs::hfsplus::kCatalogNodeSize;
    constexpr std::uint32_t kPhysNodes = 16;
    fs::hfsplus::ForkData fork{};
    fork.extents[0].startBlock = 8;
    fork.extents[0].blockCount = kPhysNodes;
    fork.totalBlocks = kPhysNodes;
    fork.logicalSize = static_cast<std::uint64_t>(3) * kNodeSize;
    fork.clumpSize = kNodeSize;

    NodeBuf nodeBuf{};
    fs::hfsplus::BTree tree;
    tree.bind(&io, &fork, nodeBuf.data());

    fs::hfsplus::BtHeader hdr{};
    hdr.depth = 1;
    hdr.root = 1;
    hdr.leafRecords = 0;
    hdr.firstLeaf = 1;
    hdr.lastLeaf = 1;
    hdr.nodeSize = kNodeSize;
    hdr.maxKeyLength = fs::hfsplus::kCatalogKeyMaxLength;
    hdr.totalNodes = 3;
    hdr.freeNodes = 0;
    hdr.clumpSize = kNodeSize;
    hdr.btreeType = fs::hfsplus::kBtreeTypeHfs;
    hdr.keyCompareType = 0xCF;
    hdr.attributes = fs::hfsplus::kBtBigKeysMask | fs::hfsplus::kBtVariableIndexKeysMask;
    ASSERT_EQ(tree.writeHeader(hdr), fs::kFsOk);

    // writeHeader with freeNodes=0 marks nodes 0..2 used in the map.
    ASSERT_EQ(tree.readHeader(hdr), fs::kFsOk);
    EXPECT_EQ(hdr.totalNodes, 3u);
    EXPECT_EQ(hdr.freeNodes, 0u);
    EXPECT_EQ(tree.allocateNode(), 0u) << "no extend handler yet";

    ExtendTestCtx ctx{};
    ctx.fork = &fork;
    ctx.nodeSize = kNodeSize;
    tree.setExtendHandler(extendTestHandler, &ctx);

    const std::uint32_t beforeTotal = hdr.totalNodes;
    const std::uint32_t n = tree.allocateNode();
    ASSERT_NE(n, 0u);
    EXPECT_EQ(n, 3u) << "first newly extended free node";
    EXPECT_EQ(ctx.calls, 1u);
    EXPECT_GE(ctx.lastAddNodes, 8u);

    ASSERT_EQ(tree.readHeader(hdr), fs::kFsOk);
    EXPECT_EQ(hdr.totalNodes, beforeTotal + ctx.lastAddNodes);
    EXPECT_EQ(hdr.freeNodes, ctx.lastAddNodes - 1);
    EXPECT_EQ(fork.logicalSize, static_cast<std::uint64_t>(hdr.totalNodes) * kNodeSize);

    // New map bits beyond the old total must be free (clear) except the allocated node.
    NodeBuf raw{};
    ASSERT_EQ(fs::hfsplus::ExtentMap::readFork(io, fork, 0, raw.data(), kNodeSize), fs::kFsOk);
    const std::uint8_t *map = raw.data() + fs::hfsplus::kBtMapRecOffset;
    for (std::uint32_t i = 0; i < hdr.totalNodes; ++i)
    {
        const bool used = (map[i >> 3] & static_cast<std::uint8_t>(0x80u >> (i & 7u))) != 0;
        if (i < 3 || i == n)
        {
            EXPECT_TRUE(used) << "node " << i;
        }
        else
        {
            EXPECT_FALSE(used) << "node " << i;
        }
    }
}

TEST(BTree, AllocateNodeCreatesMapNodePastHeaderCapacity)
{
    // nodeSize=512 => header map capacity 2048; force growth into kNodeMap chain.
    constexpr std::uint16_t kNodeSize = 512;
    const std::uint32_t headerCap = fs::hfsplus::BTree::mapRecordCapacity(kNodeSize);
    const std::uint32_t mapNodeBits = fs::hfsplus::BTree::mapNodeBitCapacity(kNodeSize);
    ASSERT_EQ(headerCap, 2048u);
    ASSERT_GT(mapNodeBits, 0u);

    // Allocation blocks are 4096 bytes; each holds 8 nodes of 512.
    const std::uint32_t kPhysNodes = headerCap + 64;
    const std::uint32_t physBlocks =
        (kPhysNodes * kNodeSize + fs::hfsplus::kDefaultBlockSize - 1) /
        fs::hfsplus::kDefaultBlockSize;
    test::initMockDisk(4096);
    fs::hfsplus::BlockIo io;
    io.bind(&test::g_mockBlockDev, fs::hfsplus::kDefaultBlockSize);

    fs::hfsplus::ForkData fork{};
    fork.extents[0].startBlock = 8;
    fork.extents[0].blockCount = physBlocks;
    fork.totalBlocks = physBlocks;
    fork.logicalSize = static_cast<std::uint64_t>(headerCap) * kNodeSize;
    fork.clumpSize = kNodeSize;

    std::array<std::uint8_t, fs::hfsplus::kMaxNodeSize> nodeBuf{};
    fs::hfsplus::BTree tree;
    tree.bind(&io, &fork, nodeBuf.data());

    fs::hfsplus::BtHeader hdr{};
    hdr.depth = 1;
    hdr.root = 1;
    hdr.firstLeaf = 1;
    hdr.lastLeaf = 1;
    hdr.nodeSize = kNodeSize;
    hdr.maxKeyLength = fs::hfsplus::kCatalogKeyMaxLength;
    hdr.totalNodes = headerCap;
    hdr.freeNodes = 0;
    hdr.clumpSize = kNodeSize;
    hdr.btreeType = fs::hfsplus::kBtreeTypeHfs;
    hdr.keyCompareType = 0xCF;
    hdr.attributes = fs::hfsplus::kBtBigKeysMask | fs::hfsplus::kBtVariableIndexKeysMask;
    ASSERT_EQ(tree.writeHeader(hdr), fs::kFsOk);

    // Exhausted with no extender.
    EXPECT_EQ(tree.allocateNode(), 0u);

    ExtendTestCtx ctx{};
    ctx.fork = &fork;
    ctx.nodeSize = kNodeSize;
    tree.setExtendHandler(extendTestHandler, &ctx);

    const std::uint32_t n = tree.allocateNode();
    ASSERT_NE(n, 0u);
    EXPECT_EQ(n, headerCap + 1u) << "first free data node after new map node at headerCap";
    EXPECT_EQ(ctx.calls, 1u);
    EXPECT_GE(ctx.lastAddNodes, 9u);  // >= 8 data + 1 map

    ASSERT_EQ(tree.readHeader(hdr), fs::kFsOk);
    EXPECT_GT(hdr.totalNodes, headerCap);
    EXPECT_EQ(hdr.freeNodes, ctx.lastAddNodes - 2u);  // map + allocated data used

    // Header fLink points at the map node.
    std::array<std::uint8_t, kNodeSize> headerRaw{};
    ASSERT_EQ(fs::hfsplus::ExtentMap::readFork(io, fork, 0, headerRaw.data(), kNodeSize),
              fs::kFsOk);
    EXPECT_EQ(headerRaw[8], fs::hfsplus::kNodeHeader);
    const std::uint32_t mapNodeNum = fs::hfsplus::loadBe32(headerRaw.data());
    EXPECT_EQ(mapNodeNum, headerCap);

    std::array<std::uint8_t, kNodeSize> mapRaw{};
    ASSERT_EQ(fs::hfsplus::ExtentMap::readFork(
                  io, fork, static_cast<std::uint64_t>(mapNodeNum) * kNodeSize, mapRaw.data(),
                  kNodeSize),
              fs::kFsOk);
    EXPECT_EQ(mapRaw[8], fs::hfsplus::kNodeMap);
    EXPECT_EQ(fs::hfsplus::loadBe32(mapRaw.data()), 0u) << "last map node fLink is zero";

    const std::uint32_t n2 = tree.allocateNode();
    ASSERT_NE(n2, 0u);
    EXPECT_EQ(n2, headerCap + 2u);
}

TEST_F(BTreeTest, HostileNumRecordsRejectedOnRead)
{
    ASSERT_EQ(m_vol.mkdir("/a"), fs::kFsOk);

    fs::hfsplus::BlockIo &io = m_vol.blockIo();
    fs::hfsplus::ForkData &fork = m_vol.volumeHeader().catalogFile;
    NodeBuf scratch{};
    fs::hfsplus::BTree tree;
    tree.bind(&io, &fork, scratch.data());
    fs::hfsplus::BtHeader hdr{};
    ASSERT_EQ(tree.readHeader(hdr), fs::kFsOk);

    NodeBuf node{};
    readRawNode(hdr.root, node);
    ASSERT_EQ(node[8], fs::hfsplus::kNodeLeaf)
        << "test expects the catalog root to still be a leaf";

    // Corrupt numRecords (big-endian u16 at descriptor offset 10) to an
    // absurd value that, pre-fix, drove recordOffset()'s offset-table
    // arithmetic out of the node buffer's bounds.
    node[10] = 0xFF;
    node[11] = 0xFF;
    writeRawNode(hdr.root, node);

    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/a", st), fs::kFsErrCorrupt);
}

TEST_F(BTreeTest, HostileKeyLengthRejectedOnRead)
{
    ASSERT_EQ(m_vol.mkdir("/a"), fs::kFsOk);

    fs::hfsplus::BlockIo &io = m_vol.blockIo();
    fs::hfsplus::ForkData &fork = m_vol.volumeHeader().catalogFile;
    NodeBuf scratch{};
    fs::hfsplus::BTree tree;
    tree.bind(&io, &fork, scratch.data());
    fs::hfsplus::BtHeader hdr{};
    ASSERT_EQ(tree.readHeader(hdr), fs::kFsOk);

    NodeBuf node{};
    readRawNode(hdr.root, node);
    ASSERT_EQ(node[8], fs::hfsplus::kNodeLeaf)
        << "test expects the catalog root to still be a leaf";
    const std::uint16_t recOff = rawRecordOffset(node, 0);
    ASSERT_LT(static_cast<std::uint32_t>(recOff) + 1u, node.size());

    // Corrupt record 0's self-reported key length (big-endian u16 stored at
    // its own offset) to a value that, pre-fix, made recordKey() hand callers
    // a key far longer than the space actually remaining in the node.
    node[recOff] = 0xFF;
    node[recOff + 1] = 0xFE;
    writeRawNode(hdr.root, node);

    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/a", st), fs::kFsErrCorrupt);
}

TEST_F(BTreeTest, HostileZeroLengthRecordDataRejectedOnRead)
{
    // P2-3: Catalog::lookupUtf16 read the 2-byte record type via loadBe16(data)
    // before verifying the matched record's dataLen was at least 2 bytes. A
    // corrupted node whose last record's data length collapses to 0 or 1 (by
    // corrupting the offset-table's free-space-boundary entry) must be
    // rejected rather than reading past the record's own declared extent.
    ASSERT_EQ(m_vol.mkdir("/a"), fs::kFsOk);

    // "a"'s own CNID is higher than every other CNID present (root's fixed
    // reserved CNIDs), and its thread record's key (aCnid, "") is the only
    // member of the highest-parentID group in the leaf -- catalog keys sort
    // by parentID first, so this is unambiguously the last record in the
    // node regardless of exactly which other entries format() created.
    fs::hfsplus::CatalogLookupResult aLr{};
    ASSERT_EQ(m_vol.catalog().lookup(fs::hfsplus::kCnRootFolder, "a", aLr), fs::kFsOk);
    const std::uint32_t aCnid = aLr.cnid;

    fs::hfsplus::BlockIo &io = m_vol.blockIo();
    fs::hfsplus::ForkData &fork = m_vol.volumeHeader().catalogFile;
    NodeBuf scratch{};
    fs::hfsplus::BTree tree;
    tree.bind(&io, &fork, scratch.data());
    fs::hfsplus::BtHeader hdr{};
    ASSERT_EQ(tree.readHeader(hdr), fs::kFsOk);

    NodeBuf node{};
    readRawNode(hdr.root, node);
    ASSERT_EQ(node[8], fs::hfsplus::kNodeLeaf)
        << "test expects the catalog root to still be a leaf";

    const std::uint16_t numRecords = fs::hfsplus::loadBe16(node.data() + 10);
    ASSERT_GT(numRecords, 0);
    const std::uint16_t lastIdx = static_cast<std::uint16_t>(numRecords - 1);
    const std::uint16_t lastRecOff = rawRecordOffset(node, lastIdx);
    const std::uint16_t lastKeyLen = fs::hfsplus::loadBe16(node.data() + lastRecOff);
    ASSERT_EQ(fs::hfsplus::loadBe32(node.data() + lastRecOff + 2), aCnid)
        << "test expects folder \"a\"'s thread record to be the last record in the leaf";
    const std::uint16_t lastDataOff =
        static_cast<std::uint16_t>((lastRecOff + 2u + lastKeyLen + 1u) & ~1u);

    // Shrink only the last record's data length to 1 byte by moving the
    // free-space-boundary offset-table entry (index numRecords) -- this
    // touches no other record's key or data.
    fs::hfsplus::storeBe16(node.data() + fs::hfsplus::kCatalogNodeSize -
                               2 * (static_cast<std::uint32_t>(numRecords) + 1),
                           static_cast<std::uint16_t>(lastDataOff + 1));
    writeRawNode(hdr.root, node);

    fs::hfsplus::CatalogThreadRecord thread{};
    EXPECT_EQ(m_vol.catalog().lookupThread(aCnid, thread), fs::kFsErrCorrupt);
}

namespace
{
    int compareU32BeKeys(const std::uint8_t *a, std::uint16_t, const std::uint8_t *b, std::uint16_t,
                         void *)
    {
        const std::uint32_t av = fs::hfsplus::loadBe32(a);
        const std::uint32_t bv = fs::hfsplus::loadBe32(b);
        if (av < bv)
        {
            return -1;
        }
        if (av > bv)
        {
            return 1;
        }
        return 0;
    }
}  // namespace

TEST(BTree, DeleteEmptyingIntermediateIndexNodeStaysSearchable)
{
    // A synthetic tree with plain 4-byte keys and a small node size, built
    // directly on BTree (bypassing Catalog) so record packing is dense and a
    // moderate insert count reliably forces a real multi-level index
    // (depth >= 3, i.e. at least one non-root index level between root and
    // leaves) without any permanent catalog bookkeeping records to interfere.
    constexpr std::uint16_t kNodeSize = 512;
    constexpr std::uint32_t kPhysNodes = 4096;
    test::initMockDisk(65536);
    fs::hfsplus::BlockIo io;
    io.bind(&test::g_mockBlockDev, fs::hfsplus::kDefaultBlockSize);

    const std::uint32_t physBlocks = (kPhysNodes * kNodeSize + fs::hfsplus::kDefaultBlockSize - 1) /
                                     fs::hfsplus::kDefaultBlockSize;
    fs::hfsplus::ForkData fork{};
    fork.extents[0].startBlock = 8;
    fork.extents[0].blockCount = physBlocks;
    fork.totalBlocks = physBlocks;
    fork.clumpSize = 32u * kNodeSize;  // extend in batches, not 1 node at a time
    // Bootstrap with the header's full inline map capacity already
    // pre-provisioned as free (matching mapRecordCapacity(kNodeSize)) so
    // ordinary inserts can split freely without ever needing node-map growth
    // -- that mechanism is orthogonal to what this test exercises.
    const std::uint32_t kInitialNodes = fs::hfsplus::BTree::mapRecordCapacity(kNodeSize);
    fork.logicalSize = static_cast<std::uint64_t>(kInitialNodes) * kNodeSize;

    std::array<std::uint8_t, fs::hfsplus::kMaxNodeSize> nodeBuf{};
    fs::hfsplus::BTree tree;
    tree.bind(&io, &fork, nodeBuf.data());

    fs::hfsplus::BtHeader hdr{};
    hdr.depth = 1;
    hdr.root = 1;
    hdr.firstLeaf = 1;
    hdr.lastLeaf = 1;
    hdr.nodeSize = kNodeSize;
    hdr.maxKeyLength = 16;
    hdr.totalNodes = kInitialNodes;
    hdr.freeNodes = kInitialNodes - 2u;  // node 0 = header, node 1 = first leaf
    hdr.clumpSize = 32u * kNodeSize;
    hdr.btreeType = fs::hfsplus::kBtreeTypeHfs;
    hdr.keyCompareType = 0xCF;
    hdr.attributes = fs::hfsplus::kBtBigKeysMask | fs::hfsplus::kBtVariableIndexKeysMask;
    ASSERT_EQ(tree.writeHeader(hdr), fs::kFsOk);

    // writeHeader only initializes node 0 (the header); seed node 1 as the
    // tree's first, empty leaf.
    std::array<std::uint8_t, kNodeSize> emptyLeaf{};
    fs::hfsplus::storeBe32(emptyLeaf.data() + 0, 0);  // fLink
    fs::hfsplus::storeBe32(emptyLeaf.data() + 4, 0);  // bLink
    emptyLeaf[8] = fs::hfsplus::kNodeLeaf;
    emptyLeaf[9] = 0;
    fs::hfsplus::storeBe16(emptyLeaf.data() + 10, 0);  // numRecords
    fs::hfsplus::storeBe16(emptyLeaf.data() + kNodeSize - 2, fs::hfsplus::kBtNodeDescSize);
    ASSERT_EQ(fs::hfsplus::ExtentMap::writeFork(io, fork, kNodeSize, emptyLeaf.data(), kNodeSize),
              fs::kFsOk);

    ExtendTestCtx extendCtx{};
    extendCtx.fork = &fork;
    extendCtx.nodeSize = kNodeSize;
    tree.setExtendHandler(extendTestHandler, &extendCtx);

    constexpr std::uint32_t kTotal = 2000;
    for (std::uint32_t i = 0; i < kTotal; ++i)
    {
        std::array<std::uint8_t, 4> key{};
        fs::hfsplus::storeBe32(key.data(), i);
        ASSERT_EQ(tree.insert(key.data(), 4, key.data(), 4, compareU32BeKeys, nullptr), fs::kFsOk)
            << "i=" << i;
    }

    fs::hfsplus::BtHeader afterInsert{};
    ASSERT_EQ(tree.readHeader(afterInsert), fs::kFsOk);
    ASSERT_GE(afterInsert.depth, 3u)
        << "test needs a multi-level index to exercise a non-root collapse";

    // Delete a large contiguous prefix of the keyspace -- enough to fully
    // drain whole intermediate index nodes, not just leaves -- leaving a
    // tail of surviving keys.
    constexpr std::uint32_t kDeleteUpTo = 1800;
    for (std::uint32_t i = 0; i < kDeleteUpTo; ++i)
    {
        std::array<std::uint8_t, 4> key{};
        fs::hfsplus::storeBe32(key.data(), i);
        ASSERT_EQ(tree.remove(key.data(), 4, compareU32BeKeys, nullptr), fs::kFsOk) << "i=" << i;
    }

    // The surviving tail must still resolve.
    for (std::uint32_t i = kDeleteUpTo; i < kTotal; ++i)
    {
        std::array<std::uint8_t, 4> key{};
        fs::hfsplus::storeBe32(key.data(), i);
        std::uint32_t nodeNum = 0;
        std::uint16_t recIdx = 0;
        bool found = false;
        ASSERT_EQ(tree.search(key.data(), 4, compareU32BeKeys, nullptr, nodeNum, recIdx, found),
                  fs::kFsOk)
            << "i=" << i;
        EXPECT_TRUE(found) << "i=" << i;
    }

    // The actual regression: a lookup for a now-deleted key whose position
    // used to route through a since-emptied intermediate index node must
    // land on a clean "not found" (kFsOk, found=false) -- pre-fix, that
    // stale grandparent pointer routes the search straight into the
    // orphaned, empty index node, which returns kFsErrCorrupt instead.
    for (std::uint32_t i : {0u, 50u, 100u, 150u, 200u, 250u, 300u, kDeleteUpTo - 1u})
    {
        std::array<std::uint8_t, 4> key{};
        fs::hfsplus::storeBe32(key.data(), i);
        std::uint32_t nodeNum = 0;
        std::uint16_t recIdx = 0;
        bool found = false;
        EXPECT_EQ(tree.search(key.data(), 4, compareU32BeKeys, nullptr, nodeNum, recIdx, found),
                  fs::kFsOk)
            << "i=" << i;
        EXPECT_FALSE(found) << "i=" << i;
    }

    // The tree must still accept new inserts after the collapse.
    std::array<std::uint8_t, 4> freshKey{};
    fs::hfsplus::storeBe32(freshKey.data(), kTotal + 1u);
    ASSERT_EQ(tree.insert(freshKey.data(), 4, freshKey.data(), 4, compareU32BeKeys, nullptr),
              fs::kFsOk);
    std::uint32_t nodeNum = 0;
    std::uint16_t recIdx = 0;
    bool found = false;
    ASSERT_EQ(tree.search(freshKey.data(), 4, compareU32BeKeys, nullptr, nodeNum, recIdx, found),
              fs::kFsOk);
    EXPECT_TRUE(found);
}
