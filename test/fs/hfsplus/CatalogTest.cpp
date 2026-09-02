#include "MockBlockDevice.h"
#include "fs/hfsplus/HfsPlusVolume.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

namespace
{
    class CatalogTest : public ::testing::Test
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

TEST_F(CatalogTest, MkdirCreateFileStat)
{
    EXPECT_EQ(m_vol.mkdir("/docs"), fs::kFsOk);

    fs::FileStat dirSt{};
    EXPECT_EQ(m_vol.stat("/docs", dirSt), fs::kFsOk);
    EXPECT_TRUE((dirSt.attributes & fs::kAttrDirectory) != 0);

    const std::int32_t h = m_vol.open("/docs/readme.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const char payload[] = "catalog-crud";
    EXPECT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>(payload),
                          static_cast<std::uint32_t>(sizeof(payload) - 1)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(m_vol.close(h), fs::kFsOk);

    fs::FileStat fileSt{};
    EXPECT_EQ(m_vol.stat("/docs/readme.txt", fileSt), fs::kFsOk);
    EXPECT_EQ(fileSt.size, sizeof(payload) - 1);
    EXPECT_FALSE((fileSt.attributes & fs::kAttrDirectory) != 0);
}

TEST_F(CatalogTest, RenameFile)
{
    const std::int32_t h = m_vol.open("/old.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const char data[] = "renamed";
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>(data),
                          static_cast<std::uint32_t>(sizeof(data) - 1)),
              static_cast<std::int32_t>(sizeof(data) - 1));
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    EXPECT_EQ(m_vol.rename("/old.txt", "/new.txt"), fs::kFsOk);
    fs::FileStat missing{};
    EXPECT_NE(m_vol.stat("/old.txt", missing), fs::kFsOk);

    fs::FileStat renamed{};
    EXPECT_EQ(m_vol.stat("/new.txt", renamed), fs::kFsOk);
    EXPECT_EQ(renamed.size, sizeof(data) - 1);
}

TEST_F(CatalogTest, RemoveFile)
{
    const std::int32_t h = m_vol.open("/temp.bin", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const std::uint8_t byte = 0x5A;
    ASSERT_EQ(m_vol.write(h, &byte, 1), 1);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    EXPECT_EQ(m_vol.remove("/temp.bin"), fs::kFsOk);
    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/temp.bin", st), fs::kFsErrNotFound);
}

TEST_F(CatalogTest, OpenCreateRequiresAbsolutePath)
{
    EXPECT_EQ(m_vol.open("relative.txt", fs::kFsCreate | fs::kFsWrite), fs::kFsErrInvalid);
    EXPECT_EQ(m_vol.mkdir("relative"), fs::kFsErrInvalid);
}
