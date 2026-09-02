#include "MockBlockDevice.h"
#include "fs/hfsplus/HfsPlusVolume.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstring>

namespace
{
    class HfsPlusVolumeTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            test::initMockDisk(2048);
            ASSERT_EQ(m_vol.bind(&test::g_mockBlockDev), fs::kFsOk);
        }

        void TearDown() override
        {
            if (m_vol.isMounted())
            {
                (void)m_vol.unmount();
            }
        }

        void formatAndMount()
        {
            ASSERT_EQ(m_vol.format(), fs::kFsOk);
            ASSERT_EQ(m_vol.mount(), fs::kFsOk);
        }

        fs::hfsplus::HfsPlusVolume m_vol;
    };
}  // namespace

TEST_F(HfsPlusVolumeTest, FormatMountRequiresBind)
{
    fs::hfsplus::HfsPlusVolume unbound;
    EXPECT_EQ(unbound.format(), fs::kFsErrInvalid);
}

TEST_F(HfsPlusVolumeTest, MountWithoutFormatFails)
{
    test::initMockDisk(2048);
    ASSERT_EQ(m_vol.bind(&test::g_mockBlockDev), fs::kFsOk);
    EXPECT_NE(m_vol.mount(), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, FormatAndMount)
{
    formatAndMount();
    EXPECT_TRUE(m_vol.isMounted());
}

TEST_F(HfsPlusVolumeTest, MkdirOpenWriteCloseRead)
{
    formatAndMount();
    ASSERT_EQ(m_vol.mkdir("/data"), fs::kFsOk);

    const std::int32_t h =
        m_vol.open("/data/log.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(h, 0);

    const char payload[] = "hfsplus-volume";
    EXPECT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>(payload),
                          static_cast<std::uint32_t>(sizeof(payload) - 1)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(m_vol.close(h), fs::kFsOk);

    const std::int32_t rh = m_vol.open("/data/log.txt", fs::kFsRead);
    ASSERT_GE(rh, 0);
    char buf[32] = {};
    EXPECT_EQ(m_vol.read(rh, reinterpret_cast<std::uint8_t *>(buf), sizeof(buf)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_STREQ(buf, payload);
    EXPECT_EQ(m_vol.close(rh), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, DataPersistsAcrossRemount)
{
    formatAndMount();

    std::int32_t h = m_vol.open("/persist.bin", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const std::uint8_t bytes[] = {0xDE, 0xAD, 0xBE, 0xEF};
    ASSERT_EQ(m_vol.write(h, bytes, sizeof(bytes)), static_cast<std::int32_t>(sizeof(bytes)));
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);
    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);

    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    h = m_vol.open("/persist.bin", fs::kFsRead);
    ASSERT_GE(h, 0);
    std::uint8_t out[4] = {};
    EXPECT_EQ(m_vol.read(h, out, sizeof(out)), 4);
    EXPECT_EQ(std::memcmp(out, bytes, sizeof(bytes)), 0);
    EXPECT_EQ(m_vol.close(h), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, FreeSpaceDecreasesAfterWrite)
{
    formatAndMount();

    std::uint32_t before = 0;
    ASSERT_EQ(m_vol.freeSpace(before), fs::kFsOk);

    const std::int32_t h = m_vol.open("/big.bin", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize * 2> chunk{};
    chunk.fill(0x55);
    ASSERT_EQ(m_vol.write(h, chunk.data(), static_cast<std::uint32_t>(chunk.size())),
              static_cast<std::int32_t>(chunk.size()));
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    std::uint32_t after = 0;
    ASSERT_EQ(m_vol.freeSpace(after), fs::kFsOk);
    EXPECT_LT(after, before);
}

TEST_F(HfsPlusVolumeTest, RemoveFile)
{
    formatAndMount();

    const std::int32_t h = m_vol.open("/gone.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const char c = 'x';
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>(&c), 1), 1);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    EXPECT_EQ(m_vol.remove("/gone.txt"), fs::kFsOk);
    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/gone.txt", st), fs::kFsErrNotFound);
}

TEST_F(HfsPlusVolumeTest, SeekSetCurEnd)
{
    formatAndMount();
    const std::int32_t h =
        m_vol.open("/seek.bin", fs::kFsCreate | fs::kFsRead | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const std::uint8_t data[] = {0, 1, 2, 3, 4, 5, 6, 7};
    ASSERT_EQ(m_vol.write(h, data, sizeof(data)), static_cast<std::int32_t>(sizeof(data)));

    EXPECT_EQ(m_vol.seek(h, 2, fs::kSeekSet), 2);
    EXPECT_EQ(m_vol.seek(h, 2, fs::kSeekCur), 4);
    EXPECT_EQ(m_vol.seek(h, 0, fs::kSeekEnd), 8);
    EXPECT_LT(m_vol.seek(h, -1, fs::kSeekSet), 0);
    EXPECT_EQ(m_vol.close(h), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, AbsolutePathRequired)
{
    formatAndMount();
    EXPECT_EQ(m_vol.open("relative.txt", fs::kFsCreate | fs::kFsWrite), fs::kFsErrInvalid);
}

TEST_F(HfsPlusVolumeTest, VolumeTooSmallRejectsFormat)
{
    test::initMockDisk(256);
    fs::hfsplus::HfsPlusVolume small;
    ASSERT_EQ(small.bind(&test::g_mockBlockDev), fs::kFsOk);
    EXPECT_EQ(small.format(), fs::kFsErrInvalid);
}

TEST_F(HfsPlusVolumeTest, LargeVolumeClampsToBitmapLimit)
{
    // > kMaxBitmapBlocks allocation blocks (8192 * 8 sectors) reports huge media.
    test::initMockDisk(70000);
    ASSERT_EQ(m_vol.bind(&test::g_mockBlockDev), fs::kFsOk);
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_EQ(m_vol.volumeHeader().totalBlocks, fs::hfsplus::kMaxBitmapBlocks);
}

TEST_F(HfsPlusVolumeTest, ManyFilesSurviveRemountAfterLeafSplits)
{
    // Enough creates to force catalog leaf splits + index updates; header must
    // persist totalNodes or remount search returns Corrupt.
    formatAndMount();
    ASSERT_EQ(m_vol.mkdir("/bulk"), fs::kFsOk);

    char path[64];
    for (int i = 0; i < 80; ++i)
    {
        std::snprintf(path, sizeof(path), "/bulk/f%03d.txt", i);
        const std::int32_t h = m_vol.open(path, fs::kFsCreate | fs::kFsWrite);
        ASSERT_GE(h, 0) << path;
        const char payload[] = "x";
        ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>(payload), 1), 1);
        ASSERT_EQ(m_vol.close(h), fs::kFsOk);
    }

    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);

    for (int i = 0; i < 80; ++i)
    {
        std::snprintf(path, sizeof(path), "/bulk/f%03d.txt", i);
        fs::FileStat st{};
        ASSERT_EQ(m_vol.stat(path, st), fs::kFsOk) << path;
        EXPECT_EQ(st.size, 1u);
    }
}

TEST_F(HfsPlusVolumeTest, ChildNamedLikeParentFolderWorks)
{
    formatAndMount();
    ASSERT_EQ(m_vol.mkdir("/cli"), fs::kFsOk);
    const std::int32_t h = m_vol.open("/cli/cli", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);

    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/cli/cli", st), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, CreateDeleteChurnSurvivesRemount)
{
    formatAndMount();
    ASSERT_EQ(m_vol.mkdir("/s"), fs::kFsOk);
    ASSERT_EQ(m_vol.mkdir("/z"), fs::kFsOk);
    ASSERT_EQ(m_vol.mkdir("/cli"), fs::kFsOk);

    char path[64];
    char payload[32];
    for (int round = 0; round < 200; ++round)
    {
        for (int i = 0; i < 4; ++i)
        {
            std::snprintf(path, sizeof(path), "/s/f%d.txt", i);
            std::snprintf(payload, sizeof(payload), "stress-%d", i);
            const std::int32_t h =
                m_vol.open(path, fs::kFsRead | fs::kFsWrite | fs::kFsCreate | fs::kFsTrunc);
            ASSERT_GE(h, 0) << "round=" << round << " open " << path;
            ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>(payload),
                                  static_cast<std::uint32_t>(std::strlen(payload))),
                      static_cast<std::int32_t>(std::strlen(payload)));
            ASSERT_EQ(m_vol.close(h), fs::kFsOk);
            ASSERT_EQ(m_vol.remove(path), fs::kFsOk) << "round=" << round;
        }

        // fuzz-ish
        for (int i = 0; i < 8; ++i)
        {
            std::snprintf(path, sizeof(path), "/z/f%d", i);
            const std::int32_t h =
                m_vol.open(path, fs::kFsRead | fs::kFsWrite | fs::kFsCreate | fs::kFsTrunc);
            if (h >= 0)
            {
                (void)m_vol.write(h, reinterpret_cast<const std::uint8_t *>("fz"), 2);
                ASSERT_EQ(m_vol.close(h), fs::kFsOk);
            }
            if ((i % 3) == 0)
            {
                (void)m_vol.remove(path);
            }
        }

        if ((round % 5) == 0)
        {
            ASSERT_EQ(m_vol.unmount(), fs::kFsOk) << "round=" << round;
            ASSERT_EQ(m_vol.mount(), fs::kFsOk) << "round=" << round;
            const char *marker = "/cli/remount.marker";
            const std::int32_t h =
                m_vol.open(marker, fs::kFsRead | fs::kFsWrite | fs::kFsCreate | fs::kFsTrunc);
            ASSERT_GE(h, 0) << "round=" << round;
            ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>("remount-marker"), 14),
                      14);
            ASSERT_EQ(m_vol.close(h), fs::kFsOk);
            ASSERT_EQ(m_vol.unmount(), fs::kFsOk);
            ASSERT_EQ(m_vol.mount(), fs::kFsOk) << "remount round=" << round;
            const std::int32_t h2 = m_vol.open(marker, fs::kFsRead);
            ASSERT_GE(h2, 0) << "round=" << round;
            char buf[16]{};
            ASSERT_EQ(m_vol.read(h2, reinterpret_cast<std::uint8_t *>(buf), 14), 14);
            ASSERT_EQ(m_vol.close(h2), fs::kFsOk);
            ASSERT_EQ(m_vol.remove(marker), fs::kFsOk);
        }
    }
}

TEST_F(HfsPlusVolumeTest, LargeFileChunkedWritePastEightExtents)
{
    // Regression: 4 KiB writes used to consume one extent each and fail at 32 KiB.
    formatAndMount();
    ASSERT_EQ(m_vol.mkdir("/big"), fs::kFsOk);
    const std::int32_t h =
        m_vol.open("/big/blob.bin", fs::kFsRead | fs::kFsWrite | fs::kFsCreate | fs::kFsTrunc);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 4096> chunk{};
    const std::uint32_t total = 256u * 1024u;
    for (std::uint32_t off = 0; off < total; off += chunk.size())
    {
        for (std::size_t i = 0; i < chunk.size(); ++i)
        {
            chunk[i] = static_cast<std::uint8_t>(off + i);
        }
        ASSERT_EQ(m_vol.write(h, chunk.data(), static_cast<std::uint32_t>(chunk.size())),
                  static_cast<std::int32_t>(chunk.size()))
            << "off=" << off;
    }
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    const std::int32_t r = m_vol.open("/big/blob.bin", fs::kFsRead);
    ASSERT_GE(r, 0);
    for (std::uint32_t off = 0; off < total; off += chunk.size())
    {
        ASSERT_EQ(m_vol.read(r, chunk.data(), static_cast<std::uint32_t>(chunk.size())),
                  static_cast<std::int32_t>(chunk.size()));
        EXPECT_EQ(chunk[0], static_cast<std::uint8_t>(off));
        EXPECT_EQ(chunk[4095], static_cast<std::uint8_t>(off + 4095));
    }
    ASSERT_EQ(m_vol.close(r), fs::kFsOk);
}

