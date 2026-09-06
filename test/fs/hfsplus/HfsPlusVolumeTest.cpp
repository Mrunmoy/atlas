#include "fs/hfsplus/HfsPlusVolume.h"
#include "MockBlockDevice.h"
#include "fs/hfsplus/Endian.h"
#include "fs/hfsplus/MacTime.h"

#include "MockRegisters.h"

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
            test::resetMockState();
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

        void formatAndMount()
        {
            ASSERT_EQ(m_vol.format(), fs::kFsOk);
            ASSERT_EQ(m_vol.mount(), fs::kFsOk);
        }

        // Reads the primary volume header straight off the mock disk.
        static void readRawVolumeHeader(fs::hfsplus::VolumeHeader &out)
        {
            std::array<std::uint8_t, fs::hfsplus::kVolumeHeaderSize> raw{};
            std::memcpy(raw.data(),
                        test::g_mockDisk.storage.data() + fs::hfsplus::kVolumeHeaderOffset,
                        raw.size());
            ASSERT_TRUE(fs::hfsplus::decodeVolumeHeader(raw.data(), out));
        }

        static void writeRawVolumeHeader(const fs::hfsplus::VolumeHeader &vh)
        {
            std::array<std::uint8_t, fs::hfsplus::kVolumeHeaderSize> raw{};
            fs::hfsplus::encodeVolumeHeader(raw.data(), vh);
            std::memcpy(test::g_mockDisk.storage.data() + fs::hfsplus::kVolumeHeaderOffset,
                        raw.data(), raw.size());

            const std::uint64_t volBytes =
                static_cast<std::uint64_t>(vh.totalBlocks) * vh.blockSize;
            const std::uint64_t altOff = volBytes - fs::hfsplus::kAlternateVolumeHeaderOffset;
            std::memcpy(test::g_mockDisk.storage.data() + static_cast<std::size_t>(altOff),
                        raw.data(), raw.size());
        }

        // Wipe ms-os JNL2 magic so mount disables the redo journal (Mac-shaped).
        void stripMsosJournalMagic()
        {
            fs::hfsplus::VolumeHeader vh{};
            readRawVolumeHeader(vh);
            const std::uint32_t infoAbn = vh.startupFile.extents[0].startBlock;
            ASSERT_NE(infoAbn, 0u);
            const std::uint32_t blockSize = vh.blockSize;
            ASSERT_NE(blockSize, 0u);
            std::memset(test::g_mockDisk.storage.data() +
                            static_cast<std::size_t>(infoAbn) * blockSize,
                        0, blockSize);
        }

        // Clear startup fork extents entirely (no ms-os journal area).
        void clearStartupFork()
        {
            fs::hfsplus::VolumeHeader vh{};
            readRawVolumeHeader(vh);
            vh.startupFile = {};
            writeRawVolumeHeader(vh);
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

    const std::int32_t h = m_vol.open("/data/log.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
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
    const std::int32_t h = m_vol.open("/seek.bin", fs::kFsCreate | fs::kFsRead | fs::kFsWrite);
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

TEST_F(HfsPlusVolumeTest, MediaUsesFullDeviceNoClamp)
{
    test::initMockDisk(70000);
    ASSERT_EQ(m_vol.bind(&test::g_mockBlockDev), fs::kFsOk);
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);

    const std::uint32_t expected =
        static_cast<std::uint32_t>(70000ull * fs::kSectorSize / fs::hfsplus::kDefaultBlockSize);
    EXPECT_EQ(m_vol.volumeHeader().totalBlocks, expected);
}

TEST_F(HfsPlusVolumeTest, LargeVolumeUsesFullDevice)
{
    // Beyond the old 256 MiB static-bitmap era: format must keep the full size.
    static constexpr std::uint32_t kSectorsPerBlock =
        fs::hfsplus::kDefaultBlockSize / fs::kSectorSize;
    const std::uint32_t blocks = fs::hfsplus::kMaxBitmapBlocks + 64;
    const std::uint32_t sectors = blocks * kSectorsPerBlock;
    test::initMockDisk(sectors);
    ASSERT_EQ(m_vol.bind(&test::g_mockBlockDev), fs::kFsOk);
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_EQ(m_vol.volumeHeader().totalBlocks, blocks);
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

TEST_F(HfsPlusVolumeTest, FormatWritesMacMountableVolumeHeader)
{
    ASSERT_EQ(m_vol.format(), fs::kFsOk);

    fs::hfsplus::VolumeHeader vh{};
    readRawVolumeHeader(vh);

    EXPECT_EQ(vh.signature, fs::hfsplus::kSigHfsPlus);
    EXPECT_EQ(vh.version, fs::hfsplus::kVersionHfsPlus);
    EXPECT_EQ(vh.lastMountedVersion, fs::hfsplus::kMountVersionHfsPlus);

    // macOS refuses to write to a volume that is not flagged cleanly unmounted,
    // and will not mount one that claims a journal ms-os did not write.
    EXPECT_NE(vh.attributes & fs::hfsplus::kAttrUnmounted, 0u);
    EXPECT_EQ(vh.attributes & fs::hfsplus::kAttrJournaled, 0u);
    EXPECT_EQ(vh.journalInfoBlock, 0u);

    // TN1150: folderCount excludes the root folder.
    EXPECT_EQ(vh.folderCount, 0u);
    EXPECT_EQ(vh.fileCount, 0u);
    EXPECT_EQ(vh.nextCatalogId, fs::hfsplus::kCnFirstUser);
    EXPECT_EQ(vh.blockSize, fs::hfsplus::kDefaultBlockSize);

    // Metadata forks must be present and inside the volume.
    EXPECT_GT(vh.allocationFile.totalBlocks, 0u);
    EXPECT_GT(vh.catalogFile.totalBlocks, 0u);
    EXPECT_GT(vh.extentsFile.totalBlocks, 0u);
    EXPECT_LE(vh.catalogFile.extents[0].startBlock + vh.catalogFile.extents[0].blockCount,
              vh.totalBlocks);
}

TEST_F(HfsPlusVolumeTest, AlternateVolumeHeaderMatchesPrimary)
{
    ASSERT_EQ(m_vol.format(), fs::kFsOk);

    fs::hfsplus::VolumeHeader primary{};
    readRawVolumeHeader(primary);

    const std::uint64_t volBytes =
        static_cast<std::uint64_t>(primary.totalBlocks) * primary.blockSize;
    // TN1150 puts the alternate header 1024 bytes before the volume end, which is
    // where macOS and fsck_hfs look for it.
    const std::uint64_t altOffset = volBytes - fs::hfsplus::kAlternateVolumeHeaderOffset;
    std::array<std::uint8_t, fs::hfsplus::kVolumeHeaderSize> raw{};
    std::memcpy(raw.data(), test::g_mockDisk.storage.data() + altOffset, raw.size());

    fs::hfsplus::VolumeHeader alt{};
    ASSERT_TRUE(fs::hfsplus::decodeVolumeHeader(raw.data(), alt));
    EXPECT_EQ(alt.signature, primary.signature);
    EXPECT_EQ(alt.totalBlocks, primary.totalBlocks);
    EXPECT_EQ(alt.catalogFile.extents[0].startBlock, primary.catalogFile.extents[0].startBlock);
}

TEST_F(HfsPlusVolumeTest, LastAllocationBlockIsReservedForAlternateHeader)
{
    formatAndMount();

    fs::hfsplus::VolumeHeader vh{};
    readRawVolumeHeader(vh);

    // The alternate header lives in the final allocation block, so that block must
    // never be handed out to a file. Everything else is either metadata or free.
    const std::uint32_t metadata = 1 + vh.allocationFile.totalBlocks + vh.extentsFile.totalBlocks +
                                   vh.catalogFile.totalBlocks + vh.startupFile.totalBlocks;
    EXPECT_EQ(vh.freeBlocks, vh.totalBlocks - metadata - 1);
}

TEST_F(HfsPlusVolumeTest, FormatNamesRootCatalogRecord)
{
    formatAndMount();

    char name[64] = {};
    ASSERT_GT(m_vol.volumeName(name, sizeof(name)), 0);
    EXPECT_STREQ(name, fs::hfsplus::kDefaultVolumeName);
}

TEST_F(HfsPlusVolumeTest, MountClearsUnmountedBitAndUnmountRestoresIt)
{
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);

    fs::hfsplus::VolumeHeader mounted{};
    readRawVolumeHeader(mounted);
    EXPECT_EQ(mounted.attributes & fs::hfsplus::kAttrUnmounted, 0u)
        << "a mounted volume must look dirty to the next mounter";

    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);
    fs::hfsplus::VolumeHeader unmounted{};
    readRawVolumeHeader(unmounted);
    EXPECT_NE(unmounted.attributes & fs::hfsplus::kAttrUnmounted, 0u);
}

TEST_F(HfsPlusVolumeTest, JournaledVolumeWithDirtyAppleJournalMountsReadOnly)
{
    ASSERT_EQ(m_vol.format(), fs::kFsOk);

    // Turn the formatted volume into something that looks Mac-journaled: set the
    // journaled attribute, point journalInfoBlock at a JournalInfoBlock, and give
    // the Apple journal header start != end so it has unreplayed transactions.
    fs::hfsplus::VolumeHeader vh{};
    readRawVolumeHeader(vh);
    const std::uint32_t jibAbn = vh.startupFile.extents[0].startBlock;
    ASSERT_GT(jibAbn, 0u);
    const std::uint32_t journalAbn = jibAbn + 1;

    std::uint8_t *jib = test::g_mockDisk.storage.data() +
                        static_cast<std::size_t>(jibAbn) * fs::hfsplus::kDefaultBlockSize;
    std::memset(jib, 0, fs::hfsplus::kDefaultBlockSize);
    fs::hfsplus::storeBe32(jib + fs::hfsplus::kJibFlagsOffset, fs::hfsplus::kJiJournalInFsMask);
    fs::hfsplus::storeBe64(jib + fs::hfsplus::kJibOffsetOffset,
                           static_cast<std::uint64_t>(journalAbn) * fs::hfsplus::kDefaultBlockSize);
    fs::hfsplus::storeBe64(jib + fs::hfsplus::kJibSizeOffset, fs::hfsplus::kDefaultBlockSize);

    std::uint8_t *jhdr = test::g_mockDisk.storage.data() +
                         static_cast<std::size_t>(journalAbn) * fs::hfsplus::kDefaultBlockSize;
    std::memset(jhdr, 0, fs::hfsplus::kDefaultBlockSize);
    fs::hfsplus::storeBe32(jhdr, fs::hfsplus::kAppleJournalMagic);
    fs::hfsplus::storeBe64(jhdr + fs::hfsplus::kAppleJnlStartOffset, 0x1000);
    fs::hfsplus::storeBe64(jhdr + fs::hfsplus::kAppleJnlEndOffset, 0x2000);

    vh.attributes |= fs::hfsplus::kAttrJournaled;
    vh.journalInfoBlock = jibAbn;
    std::array<std::uint8_t, fs::hfsplus::kVolumeHeaderSize> raw{};
    fs::hfsplus::encodeVolumeHeader(raw.data(), vh);
    std::memcpy(test::g_mockDisk.storage.data() + fs::hfsplus::kVolumeHeaderOffset, raw.data(),
                raw.size());

    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_TRUE(m_vol.isReadOnly());
    EXPECT_EQ(m_vol.mkdir("/nope"), fs::kFsErrReadOnly);

    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/", st), fs::kFsOk) << "reads must still work";
}

TEST_F(HfsPlusVolumeTest, JournaledVolumeWithCleanAppleJournalMountsWritable)
{
    ASSERT_EQ(m_vol.format(), fs::kFsOk);

    fs::hfsplus::VolumeHeader vh{};
    readRawVolumeHeader(vh);
    const std::uint32_t jibAbn = vh.startupFile.extents[0].startBlock;
    const std::uint32_t journalAbn = jibAbn + 1;

    std::uint8_t *jib = test::g_mockDisk.storage.data() +
                        static_cast<std::size_t>(jibAbn) * fs::hfsplus::kDefaultBlockSize;
    std::memset(jib, 0, fs::hfsplus::kDefaultBlockSize);
    fs::hfsplus::storeBe32(jib + fs::hfsplus::kJibFlagsOffset, fs::hfsplus::kJiJournalInFsMask);
    fs::hfsplus::storeBe64(jib + fs::hfsplus::kJibOffsetOffset,
                           static_cast<std::uint64_t>(journalAbn) * fs::hfsplus::kDefaultBlockSize);
    fs::hfsplus::storeBe64(jib + fs::hfsplus::kJibSizeOffset, fs::hfsplus::kDefaultBlockSize);

    std::uint8_t *jhdr = test::g_mockDisk.storage.data() +
                         static_cast<std::size_t>(journalAbn) * fs::hfsplus::kDefaultBlockSize;
    std::memset(jhdr, 0, fs::hfsplus::kDefaultBlockSize);
    fs::hfsplus::storeBe32(jhdr, fs::hfsplus::kAppleJournalMagic);
    fs::hfsplus::storeBe64(jhdr + fs::hfsplus::kAppleJnlStartOffset, 0x1000);
    fs::hfsplus::storeBe64(jhdr + fs::hfsplus::kAppleJnlEndOffset, 0x1000);

    vh.attributes |= fs::hfsplus::kAttrJournaled;
    vh.journalInfoBlock = jibAbn;
    std::array<std::uint8_t, fs::hfsplus::kVolumeHeaderSize> raw{};
    fs::hfsplus::encodeVolumeHeader(raw.data(), vh);
    std::memcpy(test::g_mockDisk.storage.data() + fs::hfsplus::kVolumeHeaderOffset, raw.data(),
                raw.size());

    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_FALSE(m_vol.isReadOnly());
    EXPECT_EQ(m_vol.mkdir("/ok"), fs::kFsOk);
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

TEST_F(HfsPlusVolumeTest, RemoveFileWhileUnrelatedFileIsOpenWorks)
{
    formatAndMount();
    const std::int32_t keep = m_vol.open("/keep.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(keep, 0);
    const std::int32_t doomed =
        m_vol.open("/doomed.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(doomed, 0);
    ASSERT_EQ(m_vol.close(doomed), fs::kFsOk);

    EXPECT_EQ(m_vol.remove("/doomed.txt"), fs::kFsOk);
    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/doomed.txt", st), fs::kFsErrNotFound);
    EXPECT_EQ(m_vol.close(keep), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, RemoveOpenFileReturnsBusy)
{
    formatAndMount();
    const std::int32_t h = m_vol.open("/busy.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(h, 0);
    EXPECT_EQ(m_vol.remove("/busy.txt"), fs::kFsErrBusy);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);
    EXPECT_EQ(m_vol.remove("/busy.txt"), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, RemoveFileWithResourceForkFreesAllBlocks)
{
    formatAndMount();
    const std::int32_t h =
        m_vol.open("/with-rsrc.bin", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(h, 0);
    std::array<std::uint8_t, 64> payload{};
    payload.fill(0x42);
    ASSERT_EQ(m_vol.write(h, payload.data(), static_cast<std::uint32_t>(payload.size())),
              static_cast<std::int32_t>(payload.size()));
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    std::uint32_t freeBefore = 0;
    ASSERT_EQ(m_vol.freeSpace(freeBefore), fs::kFsOk);

    // Attach a one-block resource fork using a freshly allocated user ABN.
    std::uint32_t rsrcStart = 0;
    ASSERT_EQ(m_vol.allocation().findFree(1, m_vol.volumeHeader().nextAllocation, rsrcStart),
              fs::kFsOk);
    ASSERT_GE(rsrcStart, m_vol.firstUserAbn());
    ASSERT_EQ(m_vol.allocation().setRange(rsrcStart, 1), fs::kFsOk);
    m_vol.volumeHeader().freeBlocks -= 1;
    m_vol.volumeHeader().nextAllocation = rsrcStart + 1;

    fs::hfsplus::CatalogLookupResult lr{};
    ASSERT_EQ(m_vol.catalog().lookup(fs::hfsplus::kCnRootFolder, "with-rsrc.bin", lr), fs::kFsOk);
    fs::hfsplus::CatalogFileRecord fr{};
    ASSERT_EQ(fs::hfsplus::Catalog::decodeFileRecord(lr.recordBuf, lr.recordLen, fr), fs::kFsOk);
    fs::hfsplus::ForkData rsrc{};
    rsrc.logicalSize = m_vol.blockIo().blockSize();
    rsrc.totalBlocks = 1;
    rsrc.extents[0].startBlock = rsrcStart;
    rsrc.extents[0].blockCount = 1;
    ASSERT_EQ(m_vol.catalog().updateFileForks(fs::hfsplus::kCnRootFolder, "with-rsrc.bin",
                                              fr.dataFork, &rsrc),
              fs::kFsOk);
    ASSERT_EQ(m_vol.allocation().flush(), fs::kFsOk);

    std::uint32_t freeMid = 0;
    ASSERT_EQ(m_vol.freeSpace(freeMid), fs::kFsOk);
    EXPECT_LT(freeMid, freeBefore);

    ASSERT_EQ(m_vol.remove("/with-rsrc.bin"), fs::kFsOk);
    std::uint32_t freeAfter = 0;
    ASSERT_EQ(m_vol.freeSpace(freeAfter), fs::kFsOk);
    EXPECT_GE(freeAfter, freeBefore);
}

TEST_F(HfsPlusVolumeTest, RenameOpenFileFlushesToNewNameOnClose)
{
    formatAndMount();
    const std::int32_t h = m_vol.open("/oldname.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.rename("/oldname.txt", "/newname.txt"), fs::kFsOk);

    const char payload[] = "after-rename";
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>(payload),
                          static_cast<std::uint32_t>(sizeof(payload) - 1)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    fs::FileStat gone{};
    EXPECT_EQ(m_vol.stat("/oldname.txt", gone), fs::kFsErrNotFound);

    const std::int32_t r = m_vol.open("/newname.txt", fs::kFsRead);
    ASSERT_GE(r, 0);
    char buf[32] = {};
    EXPECT_EQ(m_vol.read(r, reinterpret_cast<std::uint8_t *>(buf), sizeof(buf)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_STREQ(buf, payload);
    ASSERT_EQ(m_vol.close(r), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, RenameDirectoryIntoOwnSubdirectoryFails)
{
    formatAndMount();
    ASSERT_EQ(m_vol.mkdir("/parent"), fs::kFsOk);
    ASSERT_EQ(m_vol.mkdir("/parent/child"), fs::kFsOk);
    EXPECT_EQ(m_vol.rename("/parent", "/parent/child/nested"), fs::kFsErrInvalid);
    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/parent", st), fs::kFsOk);
    EXPECT_EQ(m_vol.stat("/parent/child", st), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, OpenRequiresAccessFlagsAndEnforcesThem)
{
    formatAndMount();
    EXPECT_EQ(m_vol.open("/x.txt", fs::kFsCreate), fs::kFsErrInvalid);

    const std::int32_t w = m_vol.open("/x.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(w, 0);
    const char payload[] = "rw";
    ASSERT_EQ(m_vol.write(w, reinterpret_cast<const std::uint8_t *>(payload), 2), 2);
    ASSERT_EQ(m_vol.close(w), fs::kFsOk);

    const std::int32_t ro = m_vol.open("/x.txt", fs::kFsRead);
    ASSERT_GE(ro, 0);
    std::uint8_t scratch[2] = {};
    EXPECT_EQ(m_vol.write(ro, scratch, 2), fs::kFsErrInvalid);
    EXPECT_EQ(m_vol.read(ro, scratch, 2), 2);
    ASSERT_EQ(m_vol.close(ro), fs::kFsOk);

    const std::int32_t wo = m_vol.open("/x.txt", fs::kFsWrite);
    ASSERT_GE(wo, 0);
    EXPECT_EQ(m_vol.read(wo, scratch, 2), fs::kFsErrInvalid);
    ASSERT_EQ(m_vol.close(wo), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, FormatStampsVolumeHeaderFromRtc)
{
    test::g_rtcReady = true;
    test::g_rtcYear = 26;
    test::g_rtcMonth = 9;
    test::g_rtcDay = 6;
    test::g_rtcHours = 6;
    test::g_rtcMinutes = 18;
    test::g_rtcSeconds = 0;
    const std::uint32_t expected = fs::hfsplus::MacTime::fromCalendar(2026, 9, 6, 6, 18, 0);

    formatAndMount();

    fs::hfsplus::VolumeHeader vh{};
    readRawVolumeHeader(vh);
    EXPECT_EQ(vh.createDate, expected);
    EXPECT_EQ(vh.modifyDate, expected);
}

TEST_F(HfsPlusVolumeTest, WriteBumpsFileContentModDate)
{
    formatAndMount();

    test::g_rtcYear = 26;
    test::g_rtcMonth = 9;
    test::g_rtcDay = 6;
    test::g_rtcHours = 10;
    test::g_rtcMinutes = 0;
    test::g_rtcSeconds = 0;
    const std::uint32_t tCreate = fs::hfsplus::MacTime::fromCalendar(2026, 9, 6, 10, 0, 0);

    const std::int32_t h = m_vol.open("/stamp.txt", fs::kFsWrite | fs::kFsCreate);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    fs::hfsplus::CatalogLookupResult lr{};
    ASSERT_EQ(m_vol.catalog().lookup(fs::hfsplus::kCnRootFolder, "stamp.txt", lr), fs::kFsOk);
    fs::hfsplus::CatalogFileRecord fr{};
    ASSERT_EQ(fs::hfsplus::Catalog::decodeFileRecord(lr.recordBuf, lr.recordLen, fr), fs::kFsOk);
    EXPECT_EQ(fr.createDate, tCreate);
    EXPECT_EQ(fr.contentModDate, tCreate);

    test::g_rtcHours = 11;
    const std::uint32_t tWrite = fs::hfsplus::MacTime::fromCalendar(2026, 9, 6, 11, 0, 0);
    const std::int32_t w = m_vol.open("/stamp.txt", fs::kFsWrite);
    ASSERT_GE(w, 0);
    const char *payload = "hi";
    ASSERT_EQ(m_vol.write(w, reinterpret_cast<const std::uint8_t *>(payload), 2), 2);
    ASSERT_EQ(m_vol.close(w), fs::kFsOk);

    ASSERT_EQ(m_vol.catalog().lookup(fs::hfsplus::kCnRootFolder, "stamp.txt", lr), fs::kFsOk);
    ASSERT_EQ(fs::hfsplus::Catalog::decodeFileRecord(lr.recordBuf, lr.recordLen, fr), fs::kFsOk);
    EXPECT_EQ(fr.createDate, tCreate);
    EXPECT_EQ(fr.contentModDate, tWrite);
}

TEST_F(HfsPlusVolumeTest, FormatUsesFallbackWhenRtcNotReady)
{
    test::g_rtcReady = false;
    formatAndMount();

    fs::hfsplus::VolumeHeader vh{};
    readRawVolumeHeader(vh);
    EXPECT_EQ(vh.createDate, fs::hfsplus::MacTime::kFallback);
}

TEST_F(HfsPlusVolumeTest, CreateStampsMacUnicodeTextEncoding)
{
    formatAndMount();
    ASSERT_EQ(m_vol.mkdir("/enc"), fs::kFsOk);

    const std::int32_t h = m_vol.open("/enc/a.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    fs::hfsplus::CatalogLookupResult lr{};
    ASSERT_EQ(m_vol.catalog().lookup(fs::hfsplus::kCnRootFolder, "enc", lr), fs::kFsOk);
    fs::hfsplus::CatalogFolderRecord folder{};
    ASSERT_EQ(fs::hfsplus::Catalog::decodeFolderRecord(lr.recordBuf, lr.recordLen, folder),
              fs::kFsOk);
    EXPECT_EQ(folder.textEncoding, fs::hfsplus::kTextEncodingMacUnicode);

    ASSERT_EQ(m_vol.catalog().lookup(folder.folderId, "a.txt", lr), fs::kFsOk);
    fs::hfsplus::CatalogFileRecord file{};
    ASSERT_EQ(fs::hfsplus::Catalog::decodeFileRecord(lr.recordBuf, lr.recordLen, file),
              fs::kFsOk);
    EXPECT_EQ(file.textEncoding, fs::hfsplus::kTextEncodingMacUnicode);
}

TEST_F(HfsPlusVolumeTest, ForeignVolumeWithoutJournalMagicSupportsCrud)
{
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    stripMsosJournalMagic();

    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_FALSE(m_vol.journal().enabled());
    EXPECT_FALSE(m_vol.isReadOnly());

    fs::hfsplus::VolumeHeader before{};
    readRawVolumeHeader(before);
    const std::uint32_t freeBefore = before.freeBlocks;
    const std::uint32_t filesBefore = before.fileCount;
    const std::uint32_t foldersBefore = before.folderCount;
    const std::uint32_t nextIdBefore = before.nextCatalogId;

    ASSERT_EQ(m_vol.mkdir("/foreign"), fs::kFsOk);
    const std::int32_t h =
        m_vol.open("/foreign/note.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(h, 0);
    const char payload[] = "mac-shaped";
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>(payload),
                          static_cast<std::uint32_t>(sizeof(payload) - 1)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);
    ASSERT_EQ(m_vol.rename("/foreign/note.txt", "/foreign/moved.txt"), fs::kFsOk);

    const std::int32_t dh = m_vol.opendir("/foreign");
    ASSERT_GE(dh, 0);
    fs::DirEnt ent{};
    bool sawMoved = false;
    for (;;)
    {
        const std::int32_t rc = m_vol.readdir(dh, ent);
        if (rc == fs::kFsErrNotFound)
        {
            break;
        }
        ASSERT_EQ(rc, fs::kFsOk);
        if (std::strcmp(ent.name, "moved.txt") == 0)
        {
            sawMoved = true;
        }
    }
    EXPECT_TRUE(sawMoved);
    ASSERT_EQ(m_vol.closedir(dh), fs::kFsOk);

    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);

    fs::hfsplus::VolumeHeader afterUnmount{};
    readRawVolumeHeader(afterUnmount);
    EXPECT_NE(afterUnmount.attributes & fs::hfsplus::kAttrUnmounted, 0u);
    EXPECT_EQ(afterUnmount.fileCount, filesBefore + 1);
    EXPECT_EQ(afterUnmount.folderCount, foldersBefore + 1);
    EXPECT_GT(afterUnmount.nextCatalogId, nextIdBefore);
    EXPECT_LT(afterUnmount.freeBlocks, freeBefore);

    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_FALSE(m_vol.journal().enabled());

    const std::int32_t rh = m_vol.open("/foreign/moved.txt", fs::kFsRead);
    ASSERT_GE(rh, 0);
    char buf[16] = {};
    EXPECT_EQ(m_vol.read(rh, reinterpret_cast<std::uint8_t *>(buf), sizeof(buf)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_STREQ(buf, payload);
    ASSERT_EQ(m_vol.close(rh), fs::kFsOk);

    ASSERT_EQ(m_vol.remove("/foreign/moved.txt"), fs::kFsOk);
    ASSERT_EQ(m_vol.remove("/foreign"), fs::kFsOk);
    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, ForeignVolumeWithEmptyStartupForkSupportsWrite)
{
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    clearStartupFork();

    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_FALSE(m_vol.journal().enabled());

    const std::int32_t h = m_vol.open("/nostart.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const char payload[] = "ok";
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>(payload), 2), 2);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);
    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);

    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/nostart.txt", st), fs::kFsOk);
    EXPECT_EQ(st.size, 2u);
}

