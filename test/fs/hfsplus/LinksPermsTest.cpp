#include "MockBlockDevice.h"
#include "fs/hfsplus/HfsPlusVolume.h"
#include "fs/hfsplus/OnDisk.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

namespace
{
    class LinksPermsTest : public ::testing::Test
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

        void createFileWithPayload(const char *path, const char *payload)
        {
            const std::int32_t h =
                m_vol.open(path, fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
            ASSERT_GE(h, 0);
            ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>(payload),
                                  static_cast<std::uint32_t>(std::strlen(payload))),
                      static_cast<std::int32_t>(std::strlen(payload)));
            ASSERT_EQ(m_vol.close(h), fs::kFsOk);
        }

        fs::hfsplus::HfsPlusVolume m_vol;
    };
}  // namespace

TEST_F(LinksPermsTest, CreateFileStampsDefaultBsdMode)
{
    createFileWithPayload("/a.txt", "x");
    fs::FileStat st{};
    ASSERT_EQ(m_vol.stat("/a.txt", st), fs::kFsOk);
    EXPECT_EQ(st.mode, static_cast<std::uint16_t>(fs::kSIfReg | 0644));
    EXPECT_EQ(st.uid, 0u);
    EXPECT_EQ(st.gid, 0u);

    ASSERT_EQ(m_vol.mkdir("/d"), fs::kFsOk);
    ASSERT_EQ(m_vol.stat("/d", st), fs::kFsOk);
    EXPECT_EQ(st.mode, static_cast<std::uint16_t>(fs::kSIfDir | 0755));
}

TEST_F(LinksPermsTest, ChmodChownRoundTrip)
{
    createFileWithPayload("/mode.txt", "m");
    ASSERT_EQ(m_vol.chmod("/mode.txt", 0600), fs::kFsOk);
    ASSERT_EQ(m_vol.chown("/mode.txt", 7, 9), fs::kFsOk);

    fs::FileStat st{};
    ASSERT_EQ(m_vol.stat("/mode.txt", st), fs::kFsOk);
    EXPECT_EQ(st.mode, static_cast<std::uint16_t>(fs::kSIfReg | 0600));
    EXPECT_EQ(st.uid, 7u);
    EXPECT_EQ(st.gid, 9u);
}

TEST_F(LinksPermsTest, SymlinkCreateReadlinkAndOpenFollow)
{
    createFileWithPayload("/target.txt", "hello-link");
    ASSERT_EQ(m_vol.symlink("/target.txt", "/alias"), fs::kFsOk);

    char buf[64]{};
    const std::int32_t n = m_vol.readlink("/alias", buf, sizeof(buf));
    ASSERT_EQ(n, static_cast<std::int32_t>(std::strlen("/target.txt")));
    EXPECT_STREQ(buf, "/target.txt");

    fs::FileStat st{};
    ASSERT_EQ(m_vol.stat("/alias", st), fs::kFsOk);
    EXPECT_EQ(st.mode & fs::kSIfmt, fs::kSIfLnk);

    const std::int32_t h = m_vol.open("/alias", fs::kFsRead);
    ASSERT_GE(h, 0);
    char data[32]{};
    ASSERT_EQ(m_vol.read(h, reinterpret_cast<std::uint8_t *>(data), sizeof(data)), 10);
    EXPECT_STREQ(data, "hello-link");
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);
}

TEST_F(LinksPermsTest, SymlinkRelativeTargetFollowedOnOpen)
{
    createFileWithPayload("/t.txt", "z");
    ASSERT_EQ(m_vol.symlink("t.txt", "/rel"), fs::kFsOk);
    const std::int32_t h = m_vol.open("/rel", fs::kFsRead);
    ASSERT_GE(h, 0);
    char data[8]{};
    ASSERT_EQ(m_vol.read(h, reinterpret_cast<std::uint8_t *>(data), sizeof(data)), 1);
    EXPECT_STREQ(data, "z");
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);
}

TEST_F(LinksPermsTest, SymlinkRelativeDotDotRejected)
{
    createFileWithPayload("/t.txt", "z");
    ASSERT_EQ(m_vol.symlink("../t.txt", "/rel"), fs::kFsOk);
    EXPECT_EQ(m_vol.open("/rel", fs::kFsRead), fs::kFsErrInvalid);
}

TEST_F(LinksPermsTest, HardLinkShareDataAndSurvivePartialRemove)
{
    createFileWithPayload("/orig.txt", "shared");
    ASSERT_EQ(m_vol.link("/orig.txt", "/other.txt"), fs::kFsOk);

    const std::int32_t h1 = m_vol.open("/other.txt", fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(h1, 0);
    ASSERT_EQ(m_vol.write(h1, reinterpret_cast<const std::uint8_t *>("SHARED"), 6), 6);
    ASSERT_EQ(m_vol.close(h1), fs::kFsOk);

    const std::int32_t h2 = m_vol.open("/orig.txt", fs::kFsRead);
    ASSERT_GE(h2, 0);
    char data[16]{};
    ASSERT_EQ(m_vol.read(h2, reinterpret_cast<std::uint8_t *>(data), sizeof(data)), 6);
    EXPECT_STREQ(data, "SHARED");
    ASSERT_EQ(m_vol.close(h2), fs::kFsOk);

    ASSERT_EQ(m_vol.remove("/orig.txt"), fs::kFsOk);
    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/orig.txt", st), fs::kFsErrNotFound);

    ASSERT_EQ(m_vol.stat("/other.txt", st), fs::kFsOk);
    EXPECT_EQ(st.size, 6u);

    const std::int32_t h3 = m_vol.open("/other.txt", fs::kFsRead);
    ASSERT_GE(h3, 0);
    std::memset(data, 0, sizeof(data));
    ASSERT_EQ(m_vol.read(h3, reinterpret_cast<std::uint8_t *>(data), sizeof(data)), 6);
    EXPECT_STREQ(data, "SHARED");
    ASSERT_EQ(m_vol.close(h3), fs::kFsOk);

    ASSERT_EQ(m_vol.remove("/other.txt"), fs::kFsOk);
    EXPECT_EQ(m_vol.stat("/other.txt", st), fs::kFsErrNotFound);
}

TEST_F(LinksPermsTest, HardLinkThirdNameIncrements)
{
    createFileWithPayload("/a.txt", "abc");
    ASSERT_EQ(m_vol.link("/a.txt", "/b.txt"), fs::kFsOk);
    ASSERT_EQ(m_vol.link("/a.txt", "/c.txt"), fs::kFsOk);

    ASSERT_EQ(m_vol.remove("/a.txt"), fs::kFsOk);
    ASSERT_EQ(m_vol.remove("/b.txt"), fs::kFsOk);

    const std::int32_t h = m_vol.open("/c.txt", fs::kFsRead);
    ASSERT_GE(h, 0);
    char buf[8]{};
    ASSERT_EQ(m_vol.read(h, reinterpret_cast<std::uint8_t *>(buf), sizeof(buf)), 3);
    EXPECT_STREQ(buf, "abc");
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);
    ASSERT_EQ(m_vol.remove("/c.txt"), fs::kFsOk);
}

TEST_F(LinksPermsTest, LinkOnOpenFileReturnsBusy)
{
    createFileWithPayload("/orig.txt", "abc");

    const std::int32_t h = m_vol.open("/orig.txt", fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(h, 0);

    // link() moves the source's catalog entry (or bumps an inode's link
    // count) while an OpenSlot still targets the old (parent, name) --
    // exactly the race remove() already guards against with isFileOpen().
    EXPECT_EQ(m_vol.link("/orig.txt", "/other.txt"), fs::kFsErrBusy);
    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/other.txt", st), fs::kFsErrNotFound);

    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    // Once closed, the same link() succeeds normally.
    EXPECT_EQ(m_vol.link("/orig.txt", "/other.txt"), fs::kFsOk);
    EXPECT_EQ(m_vol.stat("/other.txt", st), fs::kFsOk);
}
