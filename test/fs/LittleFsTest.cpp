#include "MockBlockDevice.h"
#include "fs/FileSystem.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>

namespace
{
    const fs::VolumeOps *ops()
    {
        return fs::backend(fs::FileSystemType::LittleFs);
    }

    class LittleFsTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            test::initMockDisk(16384);
            ASSERT_NE(ops(), nullptr);
            ASSERT_EQ(ops()->bind(&test::g_mockBlockDev), fs::kFsOk);
        }

        void TearDown() override
        {
            if (ops() != nullptr)
            {
                (void)ops()->unmount();
            }
        }

        void formatAndMount()
        {
            ASSERT_EQ(ops()->format(), fs::kFsOk);
            ASSERT_EQ(ops()->mount(), fs::kFsOk);
        }
    };
}  // namespace

TEST_F(LittleFsTest, MountWithoutFormatFails)
{
    EXPECT_NE(ops()->mount(), fs::kFsOk);
}

TEST_F(LittleFsTest, FormatAndMount)
{
    EXPECT_EQ(ops()->format(), fs::kFsOk);
    EXPECT_EQ(ops()->mount(), fs::kFsOk);
}

TEST_F(LittleFsTest, UnmountWithoutMount)
{
    EXPECT_EQ(ops()->unmount(), fs::kFsErrNotMounted);
}

TEST_F(LittleFsTest, MountThenUnmount)
{
    formatAndMount();
    EXPECT_EQ(ops()->unmount(), fs::kFsOk);
}

TEST_F(LittleFsTest, UnmountReportsCloseError)
{
    formatAndMount();

    const std::int32_t h = ops()->open("/dirty.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const char payload[] = "pending-sync";
    ASSERT_EQ(ops()->write(h, reinterpret_cast<const std::uint8_t *>(payload),
                           static_cast<std::uint32_t>(sizeof(payload) - 1)),
              static_cast<std::int32_t>(sizeof(payload) - 1));

    test::g_mockDisk.failAllWrites = true;
    EXPECT_EQ(ops()->unmount(), fs::kFsErrIo);
    test::g_mockDisk.failAllWrites = false;
}

TEST_F(LittleFsTest, CreateWriteRead)
{
    formatAndMount();

    const std::int32_t h = ops()->open("/note.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(h, 0);

    const char payload[] = "hello-littlefs";
    EXPECT_EQ(ops()->write(h, reinterpret_cast<const std::uint8_t *>(payload),
                           static_cast<std::uint32_t>(sizeof(payload) - 1)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(ops()->seek(h, 0, fs::kSeekSet), 0);

    char buf[32] = {};
    EXPECT_EQ(ops()->read(h, reinterpret_cast<std::uint8_t *>(buf), sizeof(buf)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_STREQ(buf, payload);
    EXPECT_EQ(ops()->close(h), fs::kFsOk);
}

TEST_F(LittleFsTest, DataPersistsAcrossRemount)
{
    formatAndMount();

    std::int32_t h = ops()->open("/persist.bin", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const std::uint8_t bytes[] = {0x11, 0x22, 0x33, 0x44};
    ASSERT_EQ(ops()->write(h, bytes, sizeof(bytes)), static_cast<std::int32_t>(sizeof(bytes)));
    ASSERT_EQ(ops()->close(h), fs::kFsOk);
    ASSERT_EQ(ops()->unmount(), fs::kFsOk);

    ASSERT_EQ(ops()->mount(), fs::kFsOk);
    h = ops()->open("/persist.bin", fs::kFsRead);
    ASSERT_GE(h, 0);
    std::uint8_t out[4] = {};
    EXPECT_EQ(ops()->read(h, out, sizeof(out)), 4);
    EXPECT_EQ(std::memcmp(out, bytes, sizeof(bytes)), 0);
    EXPECT_EQ(ops()->close(h), fs::kFsOk);
}

TEST_F(LittleFsTest, OpenMissingWithoutCreateFails)
{
    formatAndMount();
    EXPECT_EQ(ops()->open("/missing.txt", fs::kFsRead), fs::kFsErrNotFound);
}

TEST_F(LittleFsTest, CloseInvalidHandle)
{
    formatAndMount();
    EXPECT_EQ(ops()->close(0), fs::kFsErrNoHandle);
}

TEST_F(LittleFsTest, SeekSetCurEnd)
{
    formatAndMount();
    const std::int32_t h = ops()->open("/seek.bin", fs::kFsCreate | fs::kFsRead | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const std::uint8_t data[] = {0, 1, 2, 3, 4, 5, 6, 7};
    ASSERT_EQ(ops()->write(h, data, sizeof(data)), static_cast<std::int32_t>(sizeof(data)));

    EXPECT_EQ(ops()->seek(h, 2, fs::kSeekSet), 2);
    EXPECT_EQ(ops()->seek(h, 2, fs::kSeekCur), 4);
    EXPECT_EQ(ops()->seek(h, 0, fs::kSeekEnd), 8);
    EXPECT_LT(ops()->seek(h, -1, fs::kSeekSet), 0);
    EXPECT_EQ(ops()->close(h), fs::kFsOk);
}

TEST_F(LittleFsTest, StatFileAndDir)
{
    formatAndMount();
    ASSERT_EQ(ops()->mkdir("/logs"), fs::kFsOk);

    const std::int32_t h = ops()->open("/logs/a.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const std::uint8_t payload[] = {'x', 'y'};
    ASSERT_EQ(ops()->write(h, payload, sizeof(payload)), 2);
    ASSERT_EQ(ops()->close(h), fs::kFsOk);

    fs::FileStat st{};
    ASSERT_EQ(ops()->stat("/logs/a.txt", &st), fs::kFsOk);
    EXPECT_EQ(st.size, 2u);
    EXPECT_EQ(st.attributes & fs::kAttrDirectory, 0);

    ASSERT_EQ(ops()->stat("/logs", &st), fs::kFsOk);
    EXPECT_EQ(st.attributes & fs::kAttrDirectory, fs::kAttrDirectory);
    EXPECT_EQ(st.size, 0u);
}

TEST_F(LittleFsTest, MkdirAlreadyExists)
{
    formatAndMount();
    ASSERT_EQ(ops()->mkdir("/dup"), fs::kFsOk);
    EXPECT_EQ(ops()->mkdir("/dup"), fs::kFsErrExists);
}

TEST_F(LittleFsTest, NestedDirectories)
{
    formatAndMount();
    ASSERT_EQ(ops()->mkdir("/a"), fs::kFsOk);
    ASSERT_EQ(ops()->mkdir("/a/b"), fs::kFsOk);
    const std::int32_t h = ops()->open("/a/b/c.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    EXPECT_EQ(ops()->close(h), fs::kFsOk);
}

TEST_F(LittleFsTest, RemoveFileAndEmptyDir)
{
    formatAndMount();
    ASSERT_EQ(ops()->mkdir("/tmp"), fs::kFsOk);
    const std::int32_t h = ops()->open("/tmp/x", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    ASSERT_EQ(ops()->close(h), fs::kFsOk);

    EXPECT_EQ(ops()->remove("/tmp"), fs::kFsErrNotEmpty);
    EXPECT_EQ(ops()->remove("/tmp/x"), fs::kFsOk);
    EXPECT_EQ(ops()->remove("/tmp"), fs::kFsOk);
    EXPECT_EQ(ops()->remove("/nope"), fs::kFsErrNotFound);
}

TEST_F(LittleFsTest, TruncateOnOpen)
{
    formatAndMount();
    std::int32_t h = ops()->open("/t.bin", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const std::uint8_t first[] = {1, 2, 3, 4};
    ASSERT_EQ(ops()->write(h, first, sizeof(first)), 4);
    ASSERT_EQ(ops()->close(h), fs::kFsOk);

    h = ops()->open("/t.bin", fs::kFsWrite | fs::kFsTrunc);
    ASSERT_GE(h, 0);
    const std::uint8_t second[] = {9};
    ASSERT_EQ(ops()->write(h, second, sizeof(second)), 1);
    ASSERT_EQ(ops()->close(h), fs::kFsOk);

    fs::FileStat st{};
    ASSERT_EQ(ops()->stat("/t.bin", &st), fs::kFsOk);
    EXPECT_EQ(st.size, 1u);
}

TEST_F(LittleFsTest, AppendToFile)
{
    formatAndMount();
    std::int32_t h = ops()->open("/a.bin", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const std::uint8_t a[] = {1, 2};
    ASSERT_EQ(ops()->write(h, a, sizeof(a)), 2);
    ASSERT_EQ(ops()->close(h), fs::kFsOk);

    h = ops()->open("/a.bin", fs::kFsWrite | fs::kFsAppend);
    ASSERT_GE(h, 0);
    const std::uint8_t b[] = {3, 4};
    ASSERT_EQ(ops()->write(h, b, sizeof(b)), 2);
    ASSERT_EQ(ops()->close(h), fs::kFsOk);

    fs::FileStat st{};
    ASSERT_EQ(ops()->stat("/a.bin", &st), fs::kFsOk);
    EXPECT_EQ(st.size, 4u);
}

TEST_F(LittleFsTest, MaxOpenFilesExceeded)
{
    formatAndMount();
    std::int32_t handles[fs::kMaxOpenFiles];
    for (std::uint32_t i = 0; i < fs::kMaxOpenFiles; ++i)
    {
        char name[16];
        std::snprintf(name, sizeof(name), "/f%lu", static_cast<unsigned long>(i));
        handles[i] = ops()->open(name, fs::kFsCreate | fs::kFsWrite);
        ASSERT_GE(handles[i], 0);
    }

    EXPECT_EQ(ops()->open("/overflow", fs::kFsCreate | fs::kFsWrite), fs::kFsErrNoHandle);

    for (std::uint32_t i = 0; i < fs::kMaxOpenFiles; ++i)
    {
        EXPECT_EQ(ops()->close(handles[i]), fs::kFsOk);
    }
}

TEST_F(LittleFsTest, OperationsWhenNotMounted)
{
    EXPECT_EQ(ops()->open("/x", fs::kFsRead), fs::kFsErrNotMounted);
    EXPECT_EQ(ops()->mkdir("/x"), fs::kFsErrNotMounted);
}

TEST_F(LittleFsTest, OpenDirectoryAsFileFails)
{
    formatAndMount();
    ASSERT_EQ(ops()->mkdir("/dir"), fs::kFsOk);
    EXPECT_EQ(ops()->open("/dir", fs::kFsRead), fs::kFsErrIsDir);
}

TEST_F(LittleFsTest, FreeSpaceDecreasesAfterWrite)
{
    formatAndMount();
    std::uint32_t before = 0;
    ASSERT_EQ(ops()->freeSpace(&before), fs::kFsOk);

    const std::int32_t h = ops()->open("/big.bin", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    std::uint8_t chunk[512];
    std::memset(chunk, 0xA5, sizeof(chunk));
    for (int i = 0; i < 8; ++i)
    {
        ASSERT_EQ(ops()->write(h, chunk, sizeof(chunk)), 512);
    }
    ASSERT_EQ(ops()->close(h), fs::kFsOk);

    std::uint32_t after = 0;
    ASSERT_EQ(ops()->freeSpace(&after), fs::kFsOk);
    EXPECT_LT(after, before);
}

TEST_F(LittleFsTest, BindRejectsNullDevice)
{
    EXPECT_EQ(ops()->bind(nullptr), fs::kFsErrInvalid);
}

TEST_F(LittleFsTest, InvalidPath)
{
    formatAndMount();
    EXPECT_EQ(ops()->open("", fs::kFsCreate | fs::kFsWrite), fs::kFsErrInvalid);
    EXPECT_EQ(ops()->mkdir(""), fs::kFsErrInvalid);
}

TEST_F(LittleFsTest, RelativePathRejected)
{
    formatAndMount();
    fs::FileStat st{};
    EXPECT_EQ(ops()->open("rel.txt", fs::kFsCreate | fs::kFsWrite), fs::kFsErrInvalid);
    EXPECT_EQ(ops()->mkdir("reldir"), fs::kFsErrInvalid);
    EXPECT_EQ(ops()->stat("rel.txt", &st), fs::kFsErrInvalid);
    EXPECT_EQ(ops()->remove("rel.txt"), fs::kFsErrInvalid);
}

TEST_F(LittleFsTest, OpenWithoutReadOrWriteFlagsFails)
{
    formatAndMount();
    EXPECT_EQ(ops()->open("/bad.txt", 0), fs::kFsErrInvalid);
    EXPECT_EQ(ops()->open("/bad.txt", fs::kFsCreate), fs::kFsErrInvalid);
}

TEST_F(LittleFsTest, TruncateOnReadOnlyOpenDoesNotDestroyData)
{
    formatAndMount();
    std::int32_t h = ops()->open("/keep.bin", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const std::uint8_t first[] = {1, 2, 3, 4};
    ASSERT_EQ(ops()->write(h, first, sizeof(first)), 4);
    ASSERT_EQ(ops()->close(h), fs::kFsOk);

    h = ops()->open("/keep.bin", fs::kFsRead | fs::kFsTrunc);
    ASSERT_GE(h, 0);
    EXPECT_EQ(ops()->close(h), fs::kFsOk);

    fs::FileStat st{};
    ASSERT_EQ(ops()->stat("/keep.bin", &st), fs::kFsOk);
    EXPECT_EQ(st.size, 4u);
}

TEST_F(LittleFsTest, WriteWithReadOnlyFlagsFails)
{
    formatAndMount();
    const std::int32_t h = ops()->open("/ro.txt", fs::kFsRead | fs::kFsCreate);
    ASSERT_GE(h, 0);
    const char msg[] = "no write";
    EXPECT_EQ(ops()->write(h, reinterpret_cast<const std::uint8_t *>(msg), 8), fs::kFsErrInvalid);
    EXPECT_EQ(ops()->close(h), fs::kFsOk);
}

TEST_F(LittleFsTest, ReadWithWriteOnlyFlagsFails)
{
    formatAndMount();
    const std::int32_t h = ops()->open("/wo.txt", fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);
    std::uint8_t buf[16] = {};
    EXPECT_EQ(ops()->read(h, buf, sizeof(buf)), fs::kFsErrInvalid);
    EXPECT_EQ(ops()->close(h), fs::kFsOk);
}
