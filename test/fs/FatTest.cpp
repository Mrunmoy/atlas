#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

#include "MockBlockDevice.h"
#include "fs/Fat.h"

class FatTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        test::initMockDisk(16384);  // 8MB disk, enough for FAT16
        fs::init(&test::g_mockBlockDev);
    }

    void TearDown() override
    {
        fs::unmount();
    }

    // Format and mount for tests that need a working filesystem
    void formatAndMount()
    {
        ASSERT_EQ(fs::format(), fs::kFsOk);
        ASSERT_EQ(fs::mount(), fs::kFsOk);
    }

    static std::uint16_t readLe16(std::uint32_t offset)
    {
        return static_cast<std::uint16_t>(test::g_mockDisk.storage[offset]) |
               static_cast<std::uint16_t>(test::g_mockDisk.storage[offset + 1]) << 8;
    }

    static std::uint32_t rootDirStartSector()
    {
        const std::uint16_t reservedSectors = readLe16(14);
        const std::uint8_t fatCount = test::g_mockDisk.storage[16];
        const std::uint16_t fatSectors = readLe16(22);
        return reservedSectors + static_cast<std::uint32_t>(fatCount) * fatSectors;
    }
};

// ---- Init / Mount tests ----

TEST_F(FatTest, MountWithoutFormatFails)
{
    // Raw disk has no valid boot sector
    EXPECT_NE(fs::mount(), fs::kFsOk);
}

TEST_F(FatTest, FormatSmallDisk)
{
    EXPECT_EQ(fs::format(), fs::kFsOk);
}

TEST_F(FatTest, FormatAndMount)
{
    EXPECT_EQ(fs::format(), fs::kFsOk);
    EXPECT_EQ(fs::mount(), fs::kFsOk);
}

TEST_F(FatTest, UnmountWithoutMount)
{
    EXPECT_EQ(fs::unmount(), fs::kFsErrNotMounted);
}

TEST_F(FatTest, MountThenUnmount)
{
    formatAndMount();
    EXPECT_EQ(fs::unmount(), fs::kFsOk);
}

TEST_F(FatTest, DoubleUnmount)
{
    formatAndMount();
    EXPECT_EQ(fs::unmount(), fs::kFsOk);
    EXPECT_EQ(fs::unmount(), fs::kFsErrNotMounted);
}

TEST_F(FatTest, UnmountReportsCloseError)
{
    formatAndMount();

    const std::int32_t h = fs::open("/dirty.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);

    // First write allocates the cluster and updates the dirent successfully.
    const char seed[] = "seed";
    ASSERT_EQ(fs::write(h, reinterpret_cast<const std::uint8_t *>(seed),
                        static_cast<std::uint32_t>(sizeof(seed) - 1)),
              static_cast<std::int32_t>(sizeof(seed) - 1));

    // Second write: data sector succeeds, size flush to the directory fails,
    // leaving the handle dirty so unmount's close reports I/O error.
    test::g_mockDisk.writeErrorAt = static_cast<std::int32_t>(rootDirStartSector());
    const char payload[] = "pending-flush";
    ASSERT_GT(fs::write(h, reinterpret_cast<const std::uint8_t *>(payload),
                        static_cast<std::uint32_t>(sizeof(payload) - 1)),
              0);
    EXPECT_EQ(fs::unmount(), fs::kFsErrIo);
    test::g_mockDisk.writeErrorAt = -1;
}

// ---- Boot sector validation ----

TEST_F(FatTest, MountCorruptSignature)
{
    ASSERT_EQ(fs::format(), fs::kFsOk);

    // Corrupt the boot sector signature
    test::g_mockDisk.storage[510] = 0x00;
    test::g_mockDisk.storage[511] = 0x00;

    EXPECT_EQ(fs::mount(), fs::kFsErrCorrupt);
}

TEST_F(FatTest, MountRejectsNonPowerOfTwoSectorsPerCluster)
{
    ASSERT_EQ(fs::format(), fs::kFsOk);

    test::g_mockDisk.storage[13] = 3;

    EXPECT_EQ(fs::mount(), fs::kFsErrCorrupt);
}

TEST_F(FatTest, MountRejectsBpbLargerThanBlockDevice)
{
    ASSERT_EQ(fs::format(), fs::kFsOk);

    test::g_mockDisk.sectorCount = 1024;

    EXPECT_EQ(fs::mount(), fs::kFsErrCorrupt);
}

TEST_F(FatTest, FormatLargeDiskFat32)
{
    test::initMockDisk(70000);  // ~35MB -> smallest FAT32 (dataClusters >= 65525)
    fs::init(&test::g_mockBlockDev);

    EXPECT_EQ(fs::format(), fs::kFsOk);
    EXPECT_EQ(fs::mount(), fs::kFsOk);
}

// ---- File creation and open ----

TEST_F(FatTest, OpenNonExistentFileWithoutCreate)
{
    formatAndMount();

    std::int32_t h = fs::open("/test.txt", fs::kFsRead);
    EXPECT_EQ(h, fs::kFsErrNotFound);
}

TEST_F(FatTest, OpenWithoutReadOrWriteFlagsFails)
{
    formatAndMount();

    EXPECT_EQ(fs::open("/bad.txt", fs::kFsCreate), fs::kFsErrInvalid);
}

TEST_F(FatTest, CreateAndOpenFile)
{
    formatAndMount();

    std::int32_t h = fs::open("/test.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    EXPECT_GE(h, 0);

    EXPECT_EQ(fs::close(h), fs::kFsOk);
}

TEST_F(FatTest, OpenExistingFile)
{
    formatAndMount();

    std::int32_t h = fs::open("/test.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);
    EXPECT_EQ(fs::close(h), fs::kFsOk);

    // Reopen without create flag
    h = fs::open("/test.txt", fs::kFsRead);
    EXPECT_GE(h, 0);
    EXPECT_EQ(fs::close(h), fs::kFsOk);
}

TEST_F(FatTest, CloseInvalidHandle)
{
    formatAndMount();

    EXPECT_EQ(fs::close(-1), fs::kFsErrInvalid);
    EXPECT_EQ(fs::close(99), fs::kFsErrInvalid);
}

TEST_F(FatTest, DoubleClose)
{
    formatAndMount();

    std::int32_t h = fs::open("/test.txt", fs::kFsRead | fs::kFsCreate);
    ASSERT_GE(h, 0);
    EXPECT_EQ(fs::close(h), fs::kFsOk);
    EXPECT_EQ(fs::close(h), fs::kFsErrInvalid);
}

TEST_F(FatTest, CloseKeepsHandleOpenWhenDirtyFlushFails)
{
    formatAndMount();

    std::int32_t h = fs::open("/flush.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    const char first = 'x';
    ASSERT_EQ(fs::write(h, reinterpret_cast<const std::uint8_t *>(&first), 1), 1);
    ASSERT_EQ(fs::close(h), fs::kFsOk);

    h = fs::open("/flush.txt", fs::kFsRead | fs::kFsWrite);
    ASSERT_GE(h, 0);
    ASSERT_EQ(fs::seek(h, 0, fs::kSeekEnd), 1);

    const char second = 'y';
    const std::uint32_t rootSector = rootDirStartSector();
    test::g_mockDisk.writeErrorAt = static_cast<std::int32_t>(rootSector);

    EXPECT_EQ(fs::write(h, reinterpret_cast<const std::uint8_t *>(&second), 1), 1);
    EXPECT_EQ(fs::close(h), fs::kFsErrIo);

    test::g_mockDisk.writeErrorAt = -1;
    EXPECT_EQ(fs::close(h), fs::kFsOk);
}

// ---- Write and Read ----

TEST_F(FatTest, WriteAndReadSmall)
{
    formatAndMount();

    std::int32_t h = fs::open("/hello.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    const char *msg = "Hello, FAT!";
    std::int32_t written = fs::write(h, reinterpret_cast<const std::uint8_t *>(msg),
                                     static_cast<std::uint32_t>(std::strlen(msg)));
    EXPECT_EQ(written, static_cast<std::int32_t>(std::strlen(msg)));

    // Seek back to start
    EXPECT_EQ(fs::seek(h, 0, fs::kSeekSet), 0);

    // Read back
    std::array<std::uint8_t, 64> buf{};
    std::int32_t bytesRead = fs::read(h, buf.data(), 64);
    EXPECT_EQ(bytesRead, static_cast<std::int32_t>(std::strlen(msg)));
    EXPECT_EQ(std::memcmp(buf.data(), msg, std::strlen(msg)), 0);

    EXPECT_EQ(fs::close(h), fs::kFsOk);
}

TEST_F(FatTest, ReadAtEof)
{
    formatAndMount();

    std::int32_t h = fs::open("/empty.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 16> buf{};
    EXPECT_EQ(fs::read(h, buf.data(), 16), 0);

    EXPECT_EQ(fs::close(h), fs::kFsOk);
}

TEST_F(FatTest, WriteSectorBoundary)
{
    formatAndMount();

    std::int32_t h = fs::open("/big.bin", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    // Write exactly 512 bytes (one sector)
    std::array<std::uint8_t, 512> data;
    for (std::uint32_t i = 0; i < 512; ++i)
    {
        data[i] = static_cast<std::uint8_t>(i & 0xFF);
    }

    EXPECT_EQ(fs::write(h, data.data(), 512), 512);

    // Seek back and read
    EXPECT_EQ(fs::seek(h, 0, fs::kSeekSet), 0);

    std::array<std::uint8_t, 512> readBuf{};
    EXPECT_EQ(fs::read(h, readBuf.data(), 512), 512);
    EXPECT_EQ(std::memcmp(data.data(), readBuf.data(), 512), 0);

    EXPECT_EQ(fs::close(h), fs::kFsOk);
}

TEST_F(FatTest, SeekToExactClusterBoundaryThenWriteExtendsChain)
{
    formatAndMount();

    const std::uint32_t clusterSize =
        static_cast<std::uint32_t>(test::g_mockDisk.storage[13]) * fs::kSectorSize;

    std::int32_t h = fs::open("/eof.bin", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    std::vector<std::uint8_t> data(clusterSize, 0x5a);
    ASSERT_EQ(fs::write(h, data.data(), clusterSize), static_cast<std::int32_t>(clusterSize));

    ASSERT_EQ(fs::seek(h, 0, fs::kSeekEnd), static_cast<std::int32_t>(clusterSize));
    const std::uint8_t tail = 0xa5;
    EXPECT_EQ(fs::write(h, &tail, 1), 1);

    ASSERT_EQ(fs::seek(h, static_cast<std::int32_t>(clusterSize), fs::kSeekSet),
              static_cast<std::int32_t>(clusterSize));
    std::uint8_t readBack = 0;
    EXPECT_EQ(fs::read(h, &readBack, 1), 1);
    EXPECT_EQ(readBack, tail);

    EXPECT_EQ(fs::close(h), fs::kFsOk);
}

TEST_F(FatTest, WriteMultipleSectors)
{
    formatAndMount();

    std::int32_t h = fs::open("/multi.bin", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    // Write 2048 bytes (4 sectors worth)
    std::array<std::uint8_t, 2048> data;
    for (std::uint32_t i = 0; i < 2048; ++i)
    {
        data[i] = static_cast<std::uint8_t>((i * 7 + 3) & 0xFF);
    }

    EXPECT_EQ(fs::write(h, data.data(), 2048), 2048);

    // Seek back and read
    EXPECT_EQ(fs::seek(h, 0, fs::kSeekSet), 0);

    std::array<std::uint8_t, 2048> readBuf{};
    EXPECT_EQ(fs::read(h, readBuf.data(), 2048), 2048);
    EXPECT_EQ(std::memcmp(data.data(), readBuf.data(), 2048), 0);

    EXPECT_EQ(fs::close(h), fs::kFsOk);
}

TEST_F(FatTest, WriteCloseReopenRead)
{
    formatAndMount();

    const char *msg = "Persistent data!";
    std::uint32_t len = static_cast<std::uint32_t>(std::strlen(msg));

    // Write and close
    {
        std::int32_t h = fs::open("/persist.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
        ASSERT_GE(h, 0);
        EXPECT_EQ(fs::write(h, reinterpret_cast<const std::uint8_t *>(msg), len),
                  static_cast<std::int32_t>(len));
        EXPECT_EQ(fs::close(h), fs::kFsOk);
    }

    // Reopen and read
    {
        std::int32_t h = fs::open("/persist.txt", fs::kFsRead);
        ASSERT_GE(h, 0);

        std::array<std::uint8_t, 64> buf{};
        EXPECT_EQ(fs::read(h, buf.data(), 64), static_cast<std::int32_t>(len));
        EXPECT_EQ(std::memcmp(buf.data(), msg, len), 0);
        EXPECT_EQ(fs::close(h), fs::kFsOk);
    }
}

// ---- Seek tests ----

TEST_F(FatTest, SeekSet)
{
    formatAndMount();

    std::int32_t h = fs::open("/seek.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    const char *msg = "0123456789";
    fs::write(h, reinterpret_cast<const std::uint8_t *>(msg), 10);

    EXPECT_EQ(fs::seek(h, 5, fs::kSeekSet), 5);

    std::array<std::uint8_t, 5> buf{};
    EXPECT_EQ(fs::read(h, buf.data(), 5), 5);
    EXPECT_EQ(std::memcmp(buf.data(), "56789", 5), 0);

    EXPECT_EQ(fs::close(h), fs::kFsOk);
}

TEST_F(FatTest, SeekCur)
{
    formatAndMount();

    std::int32_t h = fs::open("/seek.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    const char *msg = "ABCDEFGHIJ";
    fs::write(h, reinterpret_cast<const std::uint8_t *>(msg), 10);
    fs::seek(h, 0, fs::kSeekSet);

    // Read 3 bytes
    std::array<std::uint8_t, 3> buf{};
    fs::read(h, buf.data(), 3);

    // Seek forward 2 from current (skip DE, now at F)
    EXPECT_EQ(fs::seek(h, 2, fs::kSeekCur), 5);

    std::array<std::uint8_t, 5> buf2{};
    EXPECT_EQ(fs::read(h, buf2.data(), 5), 5);
    EXPECT_EQ(std::memcmp(buf2.data(), "FGHIJ", 5), 0);

    EXPECT_EQ(fs::close(h), fs::kFsOk);
}

TEST_F(FatTest, SeekEnd)
{
    formatAndMount();

    std::int32_t h = fs::open("/seek.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    const char *msg = "ABCDE";
    fs::write(h, reinterpret_cast<const std::uint8_t *>(msg), 5);

    // Seek to 2 bytes before end
    EXPECT_EQ(fs::seek(h, -2, fs::kSeekEnd), 3);

    std::array<std::uint8_t, 2> buf{};
    EXPECT_EQ(fs::read(h, buf.data(), 2), 2);
    EXPECT_EQ(std::memcmp(buf.data(), "DE", 2), 0);

    EXPECT_EQ(fs::close(h), fs::kFsOk);
}

TEST_F(FatTest, SeekBeforeStartFails)
{
    formatAndMount();

    std::int32_t h = fs::open("/seek.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    EXPECT_LT(fs::seek(h, -1, fs::kSeekSet), 0);

    EXPECT_EQ(fs::close(h), fs::kFsOk);
}

// ---- Stat tests ----

TEST_F(FatTest, StatExistingFile)
{
    formatAndMount();

    std::int32_t h = fs::open("/info.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    const char *msg = "some data here";
    fs::write(h, reinterpret_cast<const std::uint8_t *>(msg),
              static_cast<std::uint32_t>(std::strlen(msg)));
    fs::close(h);

    fs::FileStat st;
    EXPECT_EQ(fs::stat("/info.txt", &st), fs::kFsOk);
    EXPECT_EQ(st.size, std::strlen(msg));
    EXPECT_EQ(st.attributes & fs::kAttrDirectory, 0);
}

TEST_F(FatTest, StatNonExistent)
{
    formatAndMount();

    fs::FileStat st;
    EXPECT_EQ(fs::stat("/nope.txt", &st), fs::kFsErrNotFound);
}

TEST_F(FatTest, StatRoot)
{
    formatAndMount();

    fs::FileStat st;
    EXPECT_EQ(fs::stat("/", &st), fs::kFsOk);
    EXPECT_NE(st.attributes & fs::kAttrDirectory, 0);
}

// ---- Directory tests ----

TEST_F(FatTest, MkdirAndStat)
{
    formatAndMount();

    EXPECT_EQ(fs::mkdir("/mydir"), fs::kFsOk);

    fs::FileStat st;
    EXPECT_EQ(fs::stat("/mydir", &st), fs::kFsOk);
    EXPECT_NE(st.attributes & fs::kAttrDirectory, 0);
}

TEST_F(FatTest, MkdirAlreadyExists)
{
    formatAndMount();

    EXPECT_EQ(fs::mkdir("/mydir"), fs::kFsOk);
    EXPECT_EQ(fs::mkdir("/mydir"), fs::kFsErrExists);
}

TEST_F(FatTest, CreateFileInSubdir)
{
    formatAndMount();

    EXPECT_EQ(fs::mkdir("/sub"), fs::kFsOk);

    std::int32_t h = fs::open("/sub/test.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    const char *msg = "subdir file";
    fs::write(h, reinterpret_cast<const std::uint8_t *>(msg),
              static_cast<std::uint32_t>(std::strlen(msg)));
    fs::close(h);

    // Read back
    h = fs::open("/sub/test.txt", fs::kFsRead);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 64> buf{};
    std::int32_t n = fs::read(h, buf.data(), 64);
    EXPECT_EQ(n, static_cast<std::int32_t>(std::strlen(msg)));
    EXPECT_EQ(std::memcmp(buf.data(), msg, std::strlen(msg)), 0);

    fs::close(h);
}

TEST_F(FatTest, NestedDirectories)
{
    formatAndMount();

    EXPECT_EQ(fs::mkdir("/a"), fs::kFsOk);
    EXPECT_EQ(fs::mkdir("/a/b"), fs::kFsOk);

    std::int32_t h = fs::open("/a/b/deep.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);
    fs::close(h);

    fs::FileStat st;
    EXPECT_EQ(fs::stat("/a/b/deep.txt", &st), fs::kFsOk);
}

// ---- Remove tests ----

TEST_F(FatTest, RemoveFile)
{
    formatAndMount();

    std::int32_t h = fs::open("/rm.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);
    const char *msg = "delete me";
    fs::write(h, reinterpret_cast<const std::uint8_t *>(msg),
              static_cast<std::uint32_t>(std::strlen(msg)));
    fs::close(h);

    EXPECT_EQ(fs::remove("/rm.txt"), fs::kFsOk);

    fs::FileStat st;
    EXPECT_EQ(fs::stat("/rm.txt", &st), fs::kFsErrNotFound);
}

TEST_F(FatTest, RemoveOpenFileFails)
{
    formatAndMount();

    std::int32_t h = fs::open("/open.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    EXPECT_EQ(fs::remove("/open.txt"), fs::kFsErrInvalid);
    EXPECT_EQ(fs::close(h), fs::kFsOk);
    EXPECT_EQ(fs::remove("/open.txt"), fs::kFsOk);
}

TEST_F(FatTest, RemoveRejectsCyclicClusterChain)
{
    formatAndMount();

    std::int32_t h = fs::open("/cycle.bin", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);
    const std::uint8_t data = 0x42;
    ASSERT_EQ(fs::write(h, &data, 1), 1);
    ASSERT_EQ(fs::close(h), fs::kFsOk);

    const std::uint32_t fatEntryOffset = fs::kSectorSize + 2u * sizeof(std::uint16_t);
    test::g_mockDisk.storage[fatEntryOffset] = 2;
    test::g_mockDisk.storage[fatEntryOffset + 1] = 0;

    EXPECT_EQ(fs::remove("/cycle.bin"), fs::kFsErrCorrupt);
}

TEST_F(FatTest, RemoveNonExistent)
{
    formatAndMount();

    EXPECT_EQ(fs::remove("/ghost.txt"), fs::kFsErrNotFound);
}

TEST_F(FatTest, RemoveEmptyDir)
{
    formatAndMount();

    EXPECT_EQ(fs::mkdir("/rmdir"), fs::kFsOk);
    EXPECT_EQ(fs::remove("/rmdir"), fs::kFsOk);

    fs::FileStat st;
    EXPECT_EQ(fs::stat("/rmdir", &st), fs::kFsErrNotFound);
}

TEST_F(FatTest, RemoveNonEmptyDirFails)
{
    formatAndMount();

    EXPECT_EQ(fs::mkdir("/full"), fs::kFsOk);

    std::int32_t h = fs::open("/full/file.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);
    fs::close(h);

    EXPECT_EQ(fs::remove("/full"), fs::kFsErrNotEmpty);
}

// ---- Truncate tests ----

TEST_F(FatTest, TruncateOnOpen)
{
    formatAndMount();

    // Write some data
    std::int32_t h = fs::open("/trunc.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);
    const char *msg = "long data here";
    fs::write(h, reinterpret_cast<const std::uint8_t *>(msg),
              static_cast<std::uint32_t>(std::strlen(msg)));
    fs::close(h);

    // Reopen with truncate
    h = fs::open("/trunc.txt", fs::kFsRead | fs::kFsWrite | fs::kFsTrunc);
    ASSERT_GE(h, 0);

    // File should be empty
    std::array<std::uint8_t, 64> buf{};
    EXPECT_EQ(fs::read(h, buf.data(), 64), 0);

    fs::close(h);

    fs::FileStat st;
    EXPECT_EQ(fs::stat("/trunc.txt", &st), fs::kFsOk);
    EXPECT_EQ(st.size, 0u);
}

// ---- Append tests ----

TEST_F(FatTest, AppendToFile)
{
    formatAndMount();

    // Create and write
    std::int32_t h = fs::open("/app.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);
    const char *part1 = "Hello";
    fs::write(h, reinterpret_cast<const std::uint8_t *>(part1), 5);
    fs::close(h);

    // Reopen with append
    h = fs::open("/app.txt", fs::kFsRead | fs::kFsWrite | fs::kFsAppend);
    ASSERT_GE(h, 0);
    const char *part2 = " World";
    fs::write(h, reinterpret_cast<const std::uint8_t *>(part2), 6);

    // Seek to start and read all
    fs::seek(h, 0, fs::kSeekSet);
    std::array<std::uint8_t, 64> buf{};
    std::int32_t n = fs::read(h, buf.data(), 64);
    EXPECT_EQ(n, 11);
    EXPECT_EQ(std::memcmp(buf.data(), "Hello World", 11), 0);

    fs::close(h);
}

// ---- Free space test ----

TEST_F(FatTest, FreeSpaceDecreasesAfterWrite)
{
    formatAndMount();

    std::uint32_t freeBefore = 0;
    ASSERT_EQ(fs::freeSpace(&freeBefore), fs::kFsOk);
    EXPECT_GT(freeBefore, 0u);

    // Create a file with some data
    std::int32_t h = fs::open("/space.bin", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 512> data;
    data.fill(0xAA);
    fs::write(h, data.data(), 512);
    fs::close(h);

    std::uint32_t freeAfter = 0;
    ASSERT_EQ(fs::freeSpace(&freeAfter), fs::kFsOk);
    EXPECT_LT(freeAfter, freeBefore);
}

TEST_F(FatTest, FreeSpaceNullOutputFailsInvalid)
{
    formatAndMount();

    EXPECT_EQ(fs::freeSpace(nullptr), fs::kFsErrInvalid);
}

// ---- Multiple files ----

TEST_F(FatTest, MultipleFilesSimultaneous)
{
    formatAndMount();

    std::int32_t h1 = fs::open("/f1.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    std::int32_t h2 = fs::open("/f2.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h1, 0);
    ASSERT_GE(h2, 0);
    EXPECT_NE(h1, h2);

    const char *m1 = "file one";
    const char *m2 = "file two";
    fs::write(h1, reinterpret_cast<const std::uint8_t *>(m1), 8);
    fs::write(h2, reinterpret_cast<const std::uint8_t *>(m2), 8);

    // Read back each
    fs::seek(h1, 0, fs::kSeekSet);
    fs::seek(h2, 0, fs::kSeekSet);

    std::array<std::uint8_t, 16> buf1{};
    std::array<std::uint8_t, 16> buf2{};
    EXPECT_EQ(fs::read(h1, buf1.data(), 16), 8);
    EXPECT_EQ(fs::read(h2, buf2.data(), 16), 8);
    EXPECT_EQ(std::memcmp(buf1.data(), m1, 8), 0);
    EXPECT_EQ(std::memcmp(buf2.data(), m2, 8), 0);

    fs::close(h1);
    fs::close(h2);
}

TEST_F(FatTest, MaxOpenFilesExceeded)
{
    formatAndMount();

    std::array<std::int32_t, fs::kMaxOpenFiles> handles;
    for (std::uint32_t i = 0; i < fs::kMaxOpenFiles; ++i)
    {
        char name[16];
        std::snprintf(name, sizeof(name), "/f%u.txt", i);
        handles[i] = fs::open(name, fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
        ASSERT_GE(handles[i], 0) << "Failed to open file " << i;
    }

    // One more should fail
    std::int32_t h = fs::open("/toomany.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    EXPECT_EQ(h, fs::kFsErrNoHandle);

    // Close all
    for (auto fh : handles)
    {
        fs::close(fh);
    }
}

// ---- Case insensitive ----

TEST_F(FatTest, CaseInsensitiveNames)
{
    formatAndMount();

    std::int32_t h = fs::open("/Test.Txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);
    const char *msg = "case test";
    fs::write(h, reinterpret_cast<const std::uint8_t *>(msg), 9);
    fs::close(h);

    // Should find with different case (FAT stores uppercase)
    fs::FileStat st;
    EXPECT_EQ(fs::stat("/TEST.TXT", &st), fs::kFsOk);
    EXPECT_EQ(st.size, 9u);
}

// ---- Error path tests ----

TEST_F(FatTest, ReadErrorDuringMount)
{
    ASSERT_EQ(fs::format(), fs::kFsOk);

    // Make sector 0 unreadable
    test::g_mockDisk.readErrorAt = 0;

    EXPECT_EQ(fs::mount(), fs::kFsErrIo);
}

TEST_F(FatTest, WriteWithReadOnlyFlags)
{
    formatAndMount();

    std::int32_t h = fs::open("/ro.txt", fs::kFsRead | fs::kFsCreate);
    ASSERT_GE(h, 0);

    const char *msg = "no write";
    EXPECT_LT(fs::write(h, reinterpret_cast<const std::uint8_t *>(msg), 8), 0);

    fs::close(h);
}

TEST_F(FatTest, ReadWithWriteOnlyFlags)
{
    formatAndMount();

    std::int32_t h = fs::open("/wo.txt", fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 16> buf{};
    EXPECT_LT(fs::read(h, buf.data(), 16), 0);

    fs::close(h);
}

TEST_F(FatTest, OperationsWhenNotMounted)
{
    EXPECT_LT(fs::open("/file.txt", fs::kFsRead), 0);

    fs::FileStat st;
    EXPECT_LT(fs::stat("/file.txt", &st), 0);

    EXPECT_LT(fs::mkdir("/dir"), 0);
    EXPECT_LT(fs::remove("/file.txt"), 0);
}

TEST_F(FatTest, InvalidPath)
{
    formatAndMount();

    EXPECT_LT(fs::open(nullptr, fs::kFsRead), 0);
    EXPECT_LT(fs::open("no_slash", fs::kFsRead), 0);
}

TEST_F(FatTest, MockBlockDeviceRejectsNullBufferForNonZeroTransfers)
{
    EXPECT_LT(test::mockRead(0, nullptr, 1), 0);
    EXPECT_LT(test::mockWrite(0, nullptr, 1), 0);
}

TEST_F(FatTest, IllegalFat83CharactersFail)
{
    formatAndMount();

    EXPECT_EQ(fs::open("/bad+.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate), fs::kFsErrInvalid);
    EXPECT_EQ(fs::mkdir("/bad:name"), fs::kFsErrInvalid);
}

// ---- FAT32 specific tests ----

TEST_F(FatTest, Fat32CreateAndReadFile)
{
    test::initMockDisk(70000);  // ~35MB -> smallest FAT32 (dataClusters >= 65525)
    fs::init(&test::g_mockBlockDev);

    ASSERT_EQ(fs::format(), fs::kFsOk);
    ASSERT_EQ(fs::mount(), fs::kFsOk);

    std::int32_t h = fs::open("/fat32.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    const char *msg = "FAT32 works!";
    fs::write(h, reinterpret_cast<const std::uint8_t *>(msg),
              static_cast<std::uint32_t>(std::strlen(msg)));

    fs::seek(h, 0, fs::kSeekSet);

    std::array<std::uint8_t, 64> buf{};
    std::int32_t n = fs::read(h, buf.data(), 64);
    EXPECT_EQ(n, static_cast<std::int32_t>(std::strlen(msg)));
    EXPECT_EQ(std::memcmp(buf.data(), msg, std::strlen(msg)), 0);

    fs::close(h);
    fs::unmount();
}

TEST_F(FatTest, Fat32MkdirAndFileInSubdir)
{
    test::initMockDisk(70000);  // ~35MB -> smallest FAT32 (dataClusters >= 65525)
    fs::init(&test::g_mockBlockDev);

    ASSERT_EQ(fs::format(), fs::kFsOk);
    ASSERT_EQ(fs::mount(), fs::kFsOk);

    EXPECT_EQ(fs::mkdir("/logs"), fs::kFsOk);

    std::int32_t h = fs::open("/logs/crash.log", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);
    const char *data = "crash data";
    fs::write(h, reinterpret_cast<const std::uint8_t *>(data), 10);
    fs::close(h);

    fs::FileStat st;
    EXPECT_EQ(fs::stat("/logs/crash.log", &st), fs::kFsOk);
    EXPECT_EQ(st.size, 10u);

    fs::unmount();
}

// ---- Large file spanning clusters ----

TEST_F(FatTest, LargeFileMultipleClusters)
{
    formatAndMount();

    std::int32_t h = fs::open("/large.bin", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);

    // Write 4096 bytes (spans multiple clusters on a small disk)
    std::array<std::uint8_t, 4096> data;
    for (std::uint32_t i = 0; i < 4096; ++i)
    {
        data[i] = static_cast<std::uint8_t>(i & 0xFF);
    }

    std::int32_t written = fs::write(h, data.data(), 4096);
    EXPECT_EQ(written, 4096);

    // Verify
    fs::seek(h, 0, fs::kSeekSet);
    std::array<std::uint8_t, 4096> readBuf{};
    std::int32_t n = fs::read(h, readBuf.data(), 4096);
    EXPECT_EQ(n, 4096);
    EXPECT_EQ(std::memcmp(data.data(), readBuf.data(), 4096), 0);

    fs::close(h);
}

// ---- Remount persistence ----

TEST_F(FatTest, DataPersistsAcrossRemount)
{
    formatAndMount();

    // Write a file
    {
        std::int32_t h = fs::open("/keep.txt", fs::kFsRead | fs::kFsWrite | fs::kFsCreate);
        ASSERT_GE(h, 0);
        const char *msg = "survive remount";
        fs::write(h, reinterpret_cast<const std::uint8_t *>(msg), 15);
        fs::close(h);
    }

    // Unmount and remount (disk image is still in memory)
    ASSERT_EQ(fs::unmount(), fs::kFsOk);
    fs::init(&test::g_mockBlockDev);
    ASSERT_EQ(fs::mount(), fs::kFsOk);

    // Read back
    {
        std::int32_t h = fs::open("/keep.txt", fs::kFsRead);
        ASSERT_GE(h, 0);

        std::array<std::uint8_t, 64> buf{};
        std::int32_t n = fs::read(h, buf.data(), 64);
        EXPECT_EQ(n, 15);
        EXPECT_EQ(std::memcmp(buf.data(), "survive remount", 15), 0);
        fs::close(h);
    }
}

// ---- Opening root dir as file should fail ----

TEST_F(FatTest, OpenRootDirAsFileFails)
{
    formatAndMount();

    std::int32_t h = fs::open("/", fs::kFsRead);
    EXPECT_LT(h, 0);
}

// ---- Opening a directory as a file should fail ----

TEST_F(FatTest, OpenDirectoryAsFileFails)
{
    formatAndMount();

    EXPECT_EQ(fs::mkdir("/adir"), fs::kFsOk);

    std::int32_t h = fs::open("/adir", fs::kFsRead);
    EXPECT_EQ(h, fs::kFsErrIsDir);
}
