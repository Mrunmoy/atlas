#include "MockBlockDevice.h"
#include "fs/hfsplus/HfsPlusVolume.h"
#include "fs/hfsplus/OnDisk.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstring>

namespace
{
    class Tn1150ConformanceTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            test::initMockDisk(4096);
            ASSERT_EQ(m_vol.bind(&test::g_mockBlockDev), fs::kFsOk);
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

TEST_F(Tn1150ConformanceTest, JournaledFormatChecklist)
{
    ASSERT_EQ(m_vol.format(false, true), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_NE(m_vol.volumeHeader().attributes & fs::hfsplus::kAttrJournaled, 0u);

    ASSERT_EQ(m_vol.mkdir("/gate"), fs::kFsOk);

    // Resource fork
    {
        const std::int32_t h =
            m_vol.open("/gate/f.bin", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
        ASSERT_GE(h, 0);
        ASSERT_EQ(m_vol.close(h), fs::kFsOk);
        const std::int32_t rh =
            m_vol.open("/gate/f.bin", fs::kFsWrite | fs::kFsRead | fs::kFsRsrcFork);
        ASSERT_GE(rh, 0);
        const char rsrc[] = "R";
        ASSERT_EQ(m_vol.write(rh, reinterpret_cast<const std::uint8_t *>(rsrc), 1), 1);
        ASSERT_EQ(m_vol.close(rh), fs::kFsOk);
    }

    // xattr
    {
        const char v[] = "v";
        ASSERT_EQ(m_vol.setxattr("/gate/f.bin", "user.k",
                                 reinterpret_cast<const std::uint8_t *>(v), 1),
                  fs::kFsOk);
        EXPECT_EQ(m_vol.getxattr("/gate/f.bin", "user.k", nullptr, 0), 1);
    }

    // symlink + hard link + chmod
    {
        const std::int32_t h =
            m_vol.open("/gate/t.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
        ASSERT_GE(h, 0);
        const char payload[] = "t";
        ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>(payload), 1), 1);
        ASSERT_EQ(m_vol.close(h), fs::kFsOk);
        ASSERT_EQ(m_vol.symlink("/gate/t.txt", "/gate/s"), fs::kFsOk);
        ASSERT_EQ(m_vol.link("/gate/t.txt", "/gate/h"), fs::kFsOk);
        ASSERT_EQ(m_vol.chmod("/gate/t.txt", 0600), fs::kFsOk);
    }

    // Unicode NFD cafe (composed U+00E9 → decomposes for compare)
    {
        ASSERT_EQ(m_vol.mkdir("/gate/caf\xc3\xa9"), fs::kFsOk);
        fs::FileStat st{};
        // Look up with NFD form: c a f e + combining acute
        EXPECT_EQ(m_vol.stat("/gate/caf\x65\xcc\x81", st), fs::kFsOk);
        EXPECT_NE(st.attributes & fs::kAttrDirectory, 0);
    }

    // Hiragana GA: NFC U+304C vs NFD KA+voiced mark
    {
        ASSERT_EQ(m_vol.mkdir("/gate/\xe3\x81\x8c"), fs::kFsOk);
        fs::FileStat st{};
        EXPECT_EQ(m_vol.stat("/gate/\xe3\x81\x8b\xe3\x82\x99", st), fs::kFsOk);
        EXPECT_NE(st.attributes & fs::kAttrDirectory, 0);
    }

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), fs::kFsOk);
    EXPECT_EQ(errors, 0u);
}

TEST_F(Tn1150ConformanceTest, HfsxFormatCaseSensitive)
{
    ASSERT_EQ(m_vol.format(true, true), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_EQ(m_vol.volumeHeader().signature, fs::hfsplus::kSigHfsX);
    ASSERT_EQ(m_vol.mkdir("/A"), fs::kFsOk);
    ASSERT_EQ(m_vol.mkdir("/a"), fs::kFsOk);
}

TEST_F(Tn1150ConformanceTest, BtreeExtendSmoke)
{
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);

    // Enough creates to exercise catalog growth on a small formatted tree.
    char path[32]{};
    for (int i = 0; i < 64; ++i)
    {
        std::snprintf(path, sizeof(path), "/n%02d", i);
        ASSERT_EQ(m_vol.mkdir(path), fs::kFsOk) << path;
    }
    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), fs::kFsOk);
}
