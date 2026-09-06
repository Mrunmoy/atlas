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
            m_vol.bind(&test::g_mockBlockDev);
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
    ASSERT_EQ(fs::hfsplus::loadBe16(node.data() + 10), 2u);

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
