#include "MockBlockDevice.h"
#include "fs/FileSystem.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

namespace
{
    const fs::VolumeOps *hfsOps()
    {
        return fs::backend(fs::FileSystemType::HfsPlus);
    }

    class VolumeOpsAdapterTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            test::initMockDisk(2048);
            ASSERT_NE(hfsOps(), nullptr);
            ASSERT_EQ(hfsOps()->bind(&test::g_mockBlockDev), fs::kFsOk);
        }

        void TearDown() override
        {
            if (hfsOps() != nullptr)
            {
                (void)hfsOps()->unmount();
            }
        }

        void formatAndMount()
        {
            ASSERT_EQ(hfsOps()->format(), fs::kFsOk);
            ASSERT_EQ(hfsOps()->mount(), fs::kFsOk);
        }
    };
}  // namespace

TEST(VolumeOpsAdapter, BackendRegistered)
{
    ASSERT_NE(fs::backend(fs::FileSystemType::HfsPlus), nullptr);
}

TEST(VolumeOpsAdapter, ParseHfsPlusType)
{
    fs::FileSystemType type = fs::FileSystemType::Fat;
    EXPECT_EQ(fs::parseFileSystemType("hfsplus", &type), fs::kFsOk);
    EXPECT_EQ(type, fs::FileSystemType::HfsPlus);
}

TEST_F(VolumeOpsAdapterTest, FormatMountCreateWriteRead)
{
    formatAndMount();

    const std::int32_t h = hfsOps()->open("/note.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(h, 0);

    const char payload[] = "volume-ops-hfs";
    EXPECT_EQ(hfsOps()->write(h, reinterpret_cast<const std::uint8_t *>(payload),
                              static_cast<std::uint32_t>(sizeof(payload) - 1)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(hfsOps()->seek(h, 0, fs::kSeekSet), 0);

    char buf[32] = {};
    EXPECT_EQ(hfsOps()->read(h, reinterpret_cast<std::uint8_t *>(buf), sizeof(buf)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_STREQ(buf, payload);
    EXPECT_EQ(hfsOps()->close(h), fs::kFsOk);
}

TEST_F(VolumeOpsAdapterTest, MkdirStatRemove)
{
    formatAndMount();
    EXPECT_EQ(hfsOps()->mkdir("/logs"), fs::kFsOk);

    fs::FileStat st{};
    EXPECT_EQ(hfsOps()->stat("/logs", &st), fs::kFsOk);
    EXPECT_TRUE((st.attributes & fs::kAttrDirectory) != 0);

    const std::int32_t h = hfsOps()->open("/logs/event.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const char c = '!';
    ASSERT_EQ(hfsOps()->write(h, reinterpret_cast<const std::uint8_t *>(&c), 1), 1);
    ASSERT_EQ(hfsOps()->close(h), fs::kFsOk);

    EXPECT_EQ(hfsOps()->remove("/logs/event.txt"), fs::kFsOk);
    EXPECT_EQ(hfsOps()->stat("/logs/event.txt", &st), fs::kFsErrNotFound);
}

TEST_F(VolumeOpsAdapterTest, FreeSpaceReportsBytes)
{
    formatAndMount();
    std::uint32_t freeBytes = 0;
    EXPECT_EQ(hfsOps()->freeSpace(&freeBytes), fs::kFsOk);
    EXPECT_GT(freeBytes, 0u);
}

TEST_F(VolumeOpsAdapterTest, DataPersistsAcrossRemount)
{
    formatAndMount();

    std::int32_t h = hfsOps()->open("/persist.dat", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const std::uint8_t bytes[] = {0x01, 0x02, 0x03};
    ASSERT_EQ(hfsOps()->write(h, bytes, sizeof(bytes)), static_cast<std::int32_t>(sizeof(bytes)));
    ASSERT_EQ(hfsOps()->close(h), fs::kFsOk);
    ASSERT_EQ(hfsOps()->unmount(), fs::kFsOk);

    ASSERT_EQ(hfsOps()->mount(), fs::kFsOk);
    h = hfsOps()->open("/persist.dat", fs::kFsRead);
    ASSERT_GE(h, 0);
    std::uint8_t out[3] = {};
    EXPECT_EQ(hfsOps()->read(h, out, sizeof(out)), 3);
    EXPECT_EQ(std::memcmp(out, bytes, sizeof(bytes)), 0);
    EXPECT_EQ(hfsOps()->close(h), fs::kFsOk);
}

TEST_F(VolumeOpsAdapterTest, OpendirReaddirClosedirListsEntries)
{
    // P3-16: opendir/readdir/closedir were never exercised through the
    // VolumeOps dispatch table -- kAll HFS+ test files construct their own
    // standalone HfsPlusVolume and bypass this table entirely, so a
    // positional wiring mistake in kHfsPlusOps (several adjacent fields
    // share the same function-pointer signature) would go undetected.
    formatAndMount();
    ASSERT_EQ(hfsOps()->mkdir("/listme"), fs::kFsOk);
    const std::int32_t h = hfsOps()->open("/listme/a.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    ASSERT_EQ(hfsOps()->close(h), fs::kFsOk);

    const std::int32_t dh = hfsOps()->opendir("/listme");
    ASSERT_GE(dh, 0);

    bool sawFile = false;
    for (int i = 0; i < 10; ++i)
    {
        fs::DirEnt ent{};
        const std::int32_t rr = hfsOps()->readdir(dh, &ent);
        if (rr == fs::kFsErrNotFound)
        {
            break;
        }
        ASSERT_EQ(rr, fs::kFsOk);
        if (std::strcmp(ent.name, "a.txt") == 0)
        {
            sawFile = true;
        }
    }
    EXPECT_TRUE(sawFile);
    EXPECT_EQ(hfsOps()->closedir(dh), fs::kFsOk);
}

TEST_F(VolumeOpsAdapterTest, XattrSetGetListRemoveRoundTrip)
{
    formatAndMount();
    const std::int32_t h = hfsOps()->open("/xattr.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    ASSERT_EQ(hfsOps()->close(h), fs::kFsOk);

    const char *name = "user.comment";
    const char payload[] = "via-volumeops";
    ASSERT_EQ(hfsOps()->setxattr("/xattr.txt", name,
                                 reinterpret_cast<const std::uint8_t *>(payload),
                                 static_cast<std::uint32_t>(sizeof(payload) - 1)),
              fs::kFsOk);

    std::array<std::uint8_t, 32> buf{};
    EXPECT_EQ(
        hfsOps()->getxattr("/xattr.txt", name, buf.data(), static_cast<std::uint32_t>(buf.size())),
        static_cast<std::int32_t>(sizeof(payload) - 1));

    std::array<char, 64> listBuf{};
    const std::int32_t listLen = hfsOps()->listxattr("/xattr.txt", listBuf.data(),
                                                     static_cast<std::uint32_t>(listBuf.size()));
    ASSERT_GT(listLen, 0);
    EXPECT_STREQ(listBuf.data(), name);

    EXPECT_EQ(hfsOps()->removexattr("/xattr.txt", name), fs::kFsOk);
    EXPECT_EQ(hfsOps()->getxattr("/xattr.txt", name, nullptr, 0), fs::kFsErrNotFound);
}

TEST_F(VolumeOpsAdapterTest, SymlinkReadlinkAndLinkWorkThroughDispatchTable)
{
    formatAndMount();
    const std::int32_t h = hfsOps()->open("/target.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    ASSERT_EQ(hfsOps()->close(h), fs::kFsOk);

    ASSERT_EQ(hfsOps()->symlink("target.txt", "/sym"), fs::kFsOk);
    std::array<char, 32> linkBuf{};
    EXPECT_GT(
        hfsOps()->readlink("/sym", linkBuf.data(), static_cast<std::uint32_t>(linkBuf.size())), 0);
    EXPECT_STREQ(linkBuf.data(), "target.txt");

    ASSERT_EQ(hfsOps()->link("/target.txt", "/hardlink.txt"), fs::kFsOk);
    fs::FileStat st{};
    EXPECT_EQ(hfsOps()->stat("/hardlink.txt", &st), fs::kFsOk);
}

TEST_F(VolumeOpsAdapterTest, ChmodChownRoundTripThroughDispatchTable)
{
    formatAndMount();
    const std::int32_t h = hfsOps()->open("/perms.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    ASSERT_EQ(hfsOps()->close(h), fs::kFsOk);

    EXPECT_EQ(hfsOps()->chmod("/perms.txt", 0640), fs::kFsOk);
    EXPECT_EQ(hfsOps()->chown("/perms.txt", 501, 20), fs::kFsOk);

    fs::FileStat st{};
    ASSERT_EQ(hfsOps()->stat("/perms.txt", &st), fs::kFsOk);
    EXPECT_EQ(st.mode & 0777u, 0640u);
    EXPECT_EQ(st.uid, 501u);
    EXPECT_EQ(st.gid, 20u);
}
