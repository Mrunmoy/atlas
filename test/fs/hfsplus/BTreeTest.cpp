#include "MockBlockDevice.h"
#include "fs/hfsplus/BTree.h"
#include "fs/hfsplus/Catalog.h"
#include "fs/hfsplus/HfsPlusVolume.h"
#include "fs/hfsplus/OnDisk.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstring>

namespace
{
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
    ASSERT_EQ(fs::hfsplus::Catalog::encodeFileRecord(rec, recBuf.data(),
                                                     static_cast<std::uint16_t>(recBuf.size()),
                                                     recLen),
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
