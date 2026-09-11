#include "fs/hfsplus/HfsPlusVolume.h"
#include "MockBlockDevice.h"
#include "fs/hfsplus/BTree.h"
#include "fs/hfsplus/Endian.h"
#include "fs/hfsplus/HotFiles.h"
#include "fs/hfsplus/MacTime.h"

#include "MockRegisters.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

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

        // Make a default journaled format look like a plain foreign unjournaled volume.
        void makeForeignUnjournaled()
        {
            fs::hfsplus::VolumeHeader vh{};
            readRawVolumeHeader(vh);
            vh.attributes &= ~fs::hfsplus::kAttrJournaled;
            vh.journalInfoBlock = 0;
            vh.startupFile = {};
            writeRawVolumeHeader(vh);
        }

        // Clear startup fork extents entirely (no ms-os journal area).
        void clearStartupFork()
        {
            fs::hfsplus::VolumeHeader vh{};
            readRawVolumeHeader(vh);
            vh.startupFile = {};
            writeRawVolumeHeader(vh);
        }

        // Overwrites a catalog thread record's parentId in place, by scanning
        // the raw on-disk leaf chain for the key (cnid, "") -- keyLen==6 (a
        // bare 4-byte primary + 2-byte nameLen=0) uniquely identifies a
        // thread record versus a real folder/file entry, which always has a
        // non-empty name.
        static void corruptThreadParent(std::uint32_t cnid, std::uint32_t newParent)
        {
            fs::hfsplus::VolumeHeader vh{};
            readRawVolumeHeader(vh);
            std::uint8_t *cat =
                test::g_mockDisk.storage.data() +
                static_cast<std::size_t>(vh.catalogFile.extents[0].startBlock) * vh.blockSize;
            const std::uint16_t nodeSize = fs::hfsplus::loadBe16(cat + 14 + 18);
            std::uint32_t node = fs::hfsplus::loadBe32(cat + 14 + 10);

            while (node != 0)
            {
                std::uint8_t *n = cat + static_cast<std::size_t>(node) * nodeSize;
                const std::uint16_t count = fs::hfsplus::loadBe16(n + 10);
                for (std::uint16_t i = 0; i < count; ++i)
                {
                    const std::uint16_t off = fs::hfsplus::loadBe16(n + nodeSize - 2 * (i + 1));
                    const std::uint16_t keyLen = fs::hfsplus::loadBe16(n + off);
                    const std::uint32_t primary = fs::hfsplus::loadBe32(n + off + 2);
                    if (primary == cnid && keyLen == 6)
                    {
                        std::uint16_t dataOff = static_cast<std::uint16_t>(off + 2 + keyLen);
                        if ((dataOff & 1u) != 0)
                        {
                            ++dataOff;
                        }
                        // record: recordType(2) reserved(2) parentId(4) ...
                        fs::hfsplus::storeBe32(n + dataOff + 4, newParent);
                        return;
                    }
                }
                node = fs::hfsplus::loadBe32(n + 0);
            }
            FAIL() << "thread record for cnid " << cnid << " not found";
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

    // macOS refuses to write to a volume that is not flagged cleanly unmounted.
    // Journaled volumes expose Apple JournalInfoBlock + empty JNLx (M14).
    EXPECT_NE(vh.attributes & fs::hfsplus::kAttrUnmounted, 0u);
    EXPECT_NE(vh.attributes & fs::hfsplus::kAttrJournaled, 0u);
    EXPECT_NE(vh.journalInfoBlock, 0u);

    // TN1150: folderCount excludes the root folder.
    EXPECT_EQ(vh.folderCount, 0u);
    EXPECT_EQ(vh.fileCount, 1u);  // ".hotfiles.btree"
    EXPECT_EQ(vh.nextCatalogId, fs::hfsplus::kCnFirstUser + 1u);
    EXPECT_EQ(vh.blockSize, fs::hfsplus::kDefaultBlockSize);

    // Metadata forks must be present and inside the volume.
    EXPECT_GT(vh.allocationFile.totalBlocks, 0u);
    EXPECT_GT(vh.catalogFile.totalBlocks, 0u);
    EXPECT_GT(vh.extentsFile.totalBlocks, 0u);
    EXPECT_LE(vh.catalogFile.extents[0].startBlock + vh.catalogFile.extents[0].blockCount,
              vh.totalBlocks);

    // Empty JNLx: start == end.
    const std::uint32_t jibAbn = vh.journalInfoBlock;
    std::uint8_t *jib = test::g_mockDisk.storage.data() +
                        static_cast<std::size_t>(jibAbn) * fs::hfsplus::kDefaultBlockSize;
    EXPECT_NE(fs::hfsplus::loadBe32(jib + fs::hfsplus::kJibFlagsOffset) &
                  fs::hfsplus::kJiJournalInFsMask,
              0u);
    const std::uint64_t jOff = fs::hfsplus::loadBe64(jib + fs::hfsplus::kJibOffsetOffset);
    std::uint8_t *jhdr = test::g_mockDisk.storage.data() + static_cast<std::size_t>(jOff);
    EXPECT_EQ(fs::hfsplus::loadBe32(jhdr), fs::hfsplus::kAppleJournalMagic);
    EXPECT_EQ(fs::hfsplus::loadBe64(jhdr + fs::hfsplus::kAppleJnlStartOffset),
              fs::hfsplus::loadBe64(jhdr + fs::hfsplus::kAppleJnlEndOffset));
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
    // Journaled formats reserve JIB + journal buffer outside the startup fork.
    const std::uint32_t journalBlocks =
        (vh.journalInfoBlock != 0) ? (1u + fs::hfsplus::kFormatJournalBlocks) : 0u;
    const std::uint32_t metadata = 1 + vh.allocationFile.totalBlocks + vh.extentsFile.totalBlocks +
                                   vh.catalogFile.totalBlocks + vh.attributesFile.totalBlocks +
                                   vh.startupFile.totalBlocks + journalBlocks;
    // One extra ABN reserved for alt VH; Hot Files B-tree consumes 2 ABNs at format.
    EXPECT_EQ(vh.freeBlocks, vh.totalBlocks - metadata - 2 - 1);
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

    // Corrupt the clean Apple journal into an unrecognized dirty state (start !=
    // end without a replayable transaction). Mount must fall back to read-only.
    fs::hfsplus::VolumeHeader vh{};
    readRawVolumeHeader(vh);
    const std::uint32_t jibAbn = vh.journalInfoBlock;
    ASSERT_GT(jibAbn, 0u);

    std::uint8_t *jib = test::g_mockDisk.storage.data() +
                        static_cast<std::size_t>(jibAbn) * fs::hfsplus::kDefaultBlockSize;
    const std::uint64_t journalOff = fs::hfsplus::loadBe64(jib + fs::hfsplus::kJibOffsetOffset);

    std::uint8_t *jhdr = test::g_mockDisk.storage.data() + static_cast<std::size_t>(journalOff);
    fs::hfsplus::storeBe64(jhdr + fs::hfsplus::kAppleJnlStartOffset, 0x1000);
    fs::hfsplus::storeBe64(jhdr + fs::hfsplus::kAppleJnlEndOffset, 0x2000);

    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_TRUE(m_vol.isReadOnly());
    EXPECT_EQ(m_vol.mkdir("/nope"), fs::kFsErrReadOnly);

    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/", st), fs::kFsOk) << "reads must still work";
}

TEST_F(HfsPlusVolumeTest, JournaledVolumeWithCleanAppleJournalMountsWritable)
{
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_FALSE(m_vol.isReadOnly());
    EXPECT_EQ(m_vol.journal().mode(), fs::hfsplus::JournalMode::Apple);
    EXPECT_EQ(m_vol.mkdir("/ok"), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, CrashBeforeCommitApplyLeavesCatalogHomeUnchanged)
{
    // Catalog/bitmap/VH home writes are deferred until journal commit applies.
    // Injecting failure after the journal is durable must not leave partial
    // metadata on the live forks.
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);

    m_vol.journal().setInjectFailAfterJournalWrite(true);
    EXPECT_EQ(m_vol.mkdir("/partial"), fs::kFsErrIo);
    EXPECT_TRUE(m_vol.journal().dirty());
    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);

    // Wipe the dirty journal so remount cannot replay, then confirm the live
    // catalog never received the mkdir metadata.
    fs::hfsplus::VolumeHeader vh{};
    {
        fs::hfsplus::BlockIo io;
        io.bind(&test::g_mockBlockDev, fs::hfsplus::kDefaultBlockSize);
        std::array<std::uint8_t, fs::hfsplus::kVolumeHeaderSize> raw{};
        ASSERT_EQ(io.readBytes(fs::hfsplus::kVolumeHeaderOffset, raw.data(), raw.size()),
                  fs::kFsOk);
        ASSERT_TRUE(fs::hfsplus::decodeVolumeHeader(raw.data(), vh));
    }
    const std::uint32_t jibAbn = vh.journalInfoBlock;
    ASSERT_GT(jibAbn, 0u);
    std::uint8_t *jib = test::g_mockDisk.storage.data() +
                        static_cast<std::size_t>(jibAbn) * fs::hfsplus::kDefaultBlockSize;
    const std::uint64_t journalOff = fs::hfsplus::loadBe64(jib + fs::hfsplus::kJibOffsetOffset);
    const std::uint64_t journalSize = fs::hfsplus::loadBe64(jib + fs::hfsplus::kJibSizeOffset);
    std::memset(test::g_mockDisk.storage.data() + static_cast<std::size_t>(journalOff), 0,
                static_cast<std::size_t>(journalSize));
    // Force a clean Apple journal header so mount stays writable without replay.
    std::uint8_t *jhdr = test::g_mockDisk.storage.data() + static_cast<std::size_t>(journalOff);
    fs::hfsplus::storeBe32(jhdr, fs::hfsplus::kAppleJournalMagic);
    fs::hfsplus::storeBe32(jhdr + 4, fs::hfsplus::kAppleJournalEndian);
    fs::hfsplus::storeBe64(jhdr + fs::hfsplus::kAppleJnlStartOffset, fs::hfsplus::kAppleJnlHdrSize);
    fs::hfsplus::storeBe64(jhdr + fs::hfsplus::kAppleJnlEndOffset, fs::hfsplus::kAppleJnlHdrSize);
    fs::hfsplus::storeBe64(jhdr + fs::hfsplus::kAppleJnlSizeOffset, journalSize);
    fs::hfsplus::storeBe32(jhdr + fs::hfsplus::kAppleJnlBlhdrSizeOffset,
                           fs::hfsplus::kAppleBlhdrSize);
    fs::hfsplus::storeBe32(jhdr + fs::hfsplus::kAppleJnlJhdrSizeOffset,
                           fs::hfsplus::kAppleJnlHdrSize);
    const std::uint32_t ck =
        fs::hfsplus::Journal::appleChecksum(jhdr, fs::hfsplus::kAppleJnlJhdrSizeOffset + 4);
    fs::hfsplus::storeBe32(jhdr + fs::hfsplus::kAppleJnlChecksumOffset, ck);

    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_FALSE(m_vol.isReadOnly());
    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/partial", st), fs::kFsErrNotFound);
}

TEST_F(HfsPlusVolumeTest, DirtyAppleJournalReplaysOnRemount)
{
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    ASSERT_EQ(m_vol.mkdir("/kept"), fs::kFsOk);

    const std::uint32_t targetAbn = m_vol.firstUserAbn();
    ASSERT_GT(targetAbn, 0u);
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> updated{};
    updated.fill(0x5A);

    ASSERT_EQ(m_vol.journal().begin(), fs::kFsOk);
    ASSERT_EQ(m_vol.journal().logBlock(targetAbn, updated.data(),
                                       static_cast<std::uint32_t>(updated.size())),
              fs::kFsOk);
    m_vol.journal().setInjectFailAfterJournalWrite(true);
    EXPECT_EQ(m_vol.journal().commit(), fs::kFsErrIo);
    EXPECT_TRUE(m_vol.journal().dirty());
    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);

    // Clobber the live block so only journal replay restores it.
    std::memset(test::g_mockDisk.storage.data() +
                    static_cast<std::size_t>(targetAbn) * fs::hfsplus::kDefaultBlockSize,
                0, fs::hfsplus::kDefaultBlockSize);

    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_FALSE(m_vol.isReadOnly());
    EXPECT_FALSE(m_vol.journal().dirty());

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> restored{};
    ASSERT_EQ(m_vol.blockIo().readBlock(targetAbn, restored.data(),
                                        static_cast<std::uint32_t>(restored.size())),
              fs::kFsOk);
    EXPECT_EQ(std::memcmp(restored.data(), updated.data(), updated.size()), 0);

    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/kept", st), fs::kFsOk);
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
    const std::int32_t h = m_vol.open("/with-rsrc.bin", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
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
    ASSERT_EQ(fs::hfsplus::Catalog::decodeFileRecord(lr.recordBuf, lr.recordLen, file), fs::kFsOk);
    EXPECT_EQ(file.textEncoding, fs::hfsplus::kTextEncodingMacUnicode);
}

TEST_F(HfsPlusVolumeTest, ForeignVolumeWithoutJournalMagicSupportsCrud)
{
    ASSERT_EQ(m_vol.format(false, false), fs::kFsOk);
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
    ASSERT_EQ(m_vol.format(false, false), fs::kFsOk);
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

TEST_F(HfsPlusVolumeTest, HfsXFormatAllowsDistinctCaseNames)
{
    ASSERT_EQ(m_vol.format(true), fs::kFsOk);
    fs::hfsplus::VolumeHeader vh{};
    readRawVolumeHeader(vh);
    EXPECT_EQ(vh.signature, fs::hfsplus::kSigHfsX);
    EXPECT_EQ(vh.version, fs::hfsplus::kVersionHfsX);

    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_EQ(m_vol.mkdir("/A"), fs::kFsOk);
    EXPECT_EQ(m_vol.mkdir("/a"), fs::kFsOk);

    fs::FileStat stA{};
    fs::FileStat stALower{};
    EXPECT_EQ(m_vol.stat("/A", stA), fs::kFsOk);
    EXPECT_EQ(m_vol.stat("/a", stALower), fs::kFsOk);
    EXPECT_NE(0u, stA.attributes & fs::kAttrDirectory);
    EXPECT_NE(0u, stALower.attributes & fs::kAttrDirectory);
}

TEST_F(HfsPlusVolumeTest, HfsPlusFormatCollidesOnCaseFoldedNames)
{
    formatAndMount();
    EXPECT_EQ(m_vol.mkdir("/A"), fs::kFsOk);
    EXPECT_EQ(m_vol.mkdir("/a"), fs::kFsErrExists);
}

TEST_F(HfsPlusVolumeTest, ResourceForkWriteSurvivesRemount)
{
    formatAndMount();

    const std::int32_t dataH = m_vol.open("/forks.bin", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(dataH, 0);
    const char dataPayload[] = "DATA";
    ASSERT_EQ(m_vol.write(dataH, reinterpret_cast<const std::uint8_t *>(dataPayload), 4), 4);
    ASSERT_EQ(m_vol.close(dataH), fs::kFsOk);

    const std::int32_t rsrcH =
        m_vol.open("/forks.bin", fs::kFsWrite | fs::kFsRead | fs::kFsRsrcFork);
    ASSERT_GE(rsrcH, 0);
    const char rsrcPayload[] = "RSRC-PAYLOAD";
    ASSERT_EQ(m_vol.write(rsrcH, reinterpret_cast<const std::uint8_t *>(rsrcPayload),
                          static_cast<std::uint32_t>(sizeof(rsrcPayload) - 1)),
              static_cast<std::int32_t>(sizeof(rsrcPayload) - 1));
    ASSERT_EQ(m_vol.close(rsrcH), fs::kFsOk);

    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);

    const std::int32_t dataR = m_vol.open("/forks.bin", fs::kFsRead);
    ASSERT_GE(dataR, 0);
    char dataBuf[8] = {};
    EXPECT_EQ(m_vol.read(dataR, reinterpret_cast<std::uint8_t *>(dataBuf), sizeof(dataBuf)), 4);
    EXPECT_STREQ(dataBuf, "DATA");
    ASSERT_EQ(m_vol.close(dataR), fs::kFsOk);

    const std::int32_t rsrcR = m_vol.open("/forks.bin", fs::kFsRead | fs::kFsRsrcFork);
    ASSERT_GE(rsrcR, 0);
    char rsrcBuf[32] = {};
    EXPECT_EQ(m_vol.read(rsrcR, reinterpret_cast<std::uint8_t *>(rsrcBuf), sizeof(rsrcBuf)),
              static_cast<std::int32_t>(sizeof(rsrcPayload) - 1));
    EXPECT_STREQ(rsrcBuf, rsrcPayload);
    ASSERT_EQ(m_vol.close(rsrcR), fs::kFsOk);

    fs::FileStat st{};
    ASSERT_EQ(m_vol.stat("/forks.bin", st), fs::kFsOk);
    EXPECT_EQ(st.size, 4u);
}

TEST_F(HfsPlusVolumeTest, JournaledFormatLeavesStartupEmpty)
{
    ASSERT_EQ(m_vol.format(false, true), fs::kFsOk);
    fs::hfsplus::VolumeHeader vh{};
    readRawVolumeHeader(vh);
    EXPECT_NE(vh.attributes & fs::hfsplus::kAttrJournaled, 0u);
    EXPECT_EQ(vh.startupFile.totalBlocks, 0u);
    EXPECT_EQ(vh.startupFile.extents[0].startBlock, 0u);
}

TEST_F(HfsPlusVolumeTest, CatalogIdWrapSetsReusedBit)
{
    formatAndMount();
    m_vol.volumeHeader().nextCatalogId = 0xFFFFFFFFu;
    ASSERT_EQ(m_vol.mkdir("/wrap"), fs::kFsOk);
    EXPECT_NE(m_vol.volumeHeader().attributes & fs::hfsplus::kAttrCatalogNodeIdsReused, 0u);
    EXPECT_GE(m_vol.volumeHeader().nextCatalogId, fs::hfsplus::kCnFirstUser);
    EXPECT_LT(m_vol.volumeHeader().nextCatalogId, 0xFFFFFFFFu);
}

TEST_F(HfsPlusVolumeTest, SpareBlockSetsSparedFlagAndBlocksReuse)
{
    formatAndMount();
    const std::uint32_t abn = m_vol.metadataZoneEnd();
    ASSERT_LT(abn + 1, m_vol.volumeHeader().totalBlocks);
    ASSERT_EQ(m_vol.spareBlock(abn), fs::kFsOk);
    EXPECT_NE(m_vol.volumeHeader().attributes & fs::hfsplus::kAttrSparedBlocks, 0u);
    EXPECT_TRUE(m_vol.allocation().isUsed(abn));
    EXPECT_EQ(m_vol.spareBlock(abn), fs::kFsErrInvalid);
}

TEST_F(HfsPlusVolumeTest, FormatSetsNextAllocationPastMetadataZone)
{
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_GE(m_vol.metadataZoneEnd(), m_vol.firstUserAbn());
    EXPECT_EQ(m_vol.volumeHeader().nextAllocation, m_vol.metadataZoneEnd());
    EXPECT_GT(m_vol.volumeHeader().finderInfo[fs::hfsplus::kFinderInfoHotFileStart], 0u);
}

TEST_F(HfsPlusVolumeTest, CheckCleanVolumeReportsZeroErrors)
{
    formatAndMount();
    std::uint32_t errors = 99;
    EXPECT_EQ(m_vol.check(errors), fs::kFsOk);
    EXPECT_EQ(errors, 0u);
}

TEST_F(HfsPlusVolumeTest, CheckAcceptsAttrForkDataExtents)
{
    formatAndMount();
    ASSERT_EQ(m_vol.open("/ax.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kAttrInlineMaxSize + 64> payload{};
    payload.fill(0x3C);
    ASSERT_EQ(m_vol.setxattr("/ax.txt", "user.big", payload.data(),
                             static_cast<std::uint32_t>(payload.size())),
              fs::kFsOk);

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), fs::kFsOk);
    EXPECT_EQ(errors, 0u);
}

TEST_F(HfsPlusVolumeTest, CheckDetectsAttrForkBitmapHole)
{
    formatAndMount();
    ASSERT_EQ(m_vol.open("/hole.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kAttrInlineMaxSize + 8> payload{};
    payload.fill(0x11);
    ASSERT_EQ(m_vol.setxattr("/hole.txt", "user.big", payload.data(),
                             static_cast<std::uint32_t>(payload.size())),
              fs::kFsOk);

    std::uint32_t cnid = 0;
    ASSERT_EQ(m_vol.catalog().resolvePath("/hole.txt", cnid), fs::kFsOk);
    std::uint32_t recType = 0;
    fs::hfsplus::ForkData fork{};
    ASSERT_EQ(m_vol.attributes().inspect(cnid, "user.big", recType, fork), fs::kFsOk);
    ASSERT_EQ(recType, fs::hfsplus::kAttrRecForkData);
    ASSERT_GT(fork.extents[0].blockCount, 0u);

    ASSERT_EQ(m_vol.allocation().clearRange(fork.extents[0].startBlock, 1), fs::kFsOk);

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), fs::kFsErrCorrupt);
    EXPECT_GT(errors, 0u);
}

TEST_F(HfsPlusVolumeTest, CheckAcceptsAttrExtentsOverflow)
{
    formatAndMount();

    const std::uint32_t userStart = m_vol.firstUserAbn();
    const std::uint32_t total = m_vol.volumeHeader().totalBlocks;
    for (std::uint32_t abn = userStart; abn < total; abn += 2)
    {
        if (!m_vol.allocation().isUsed(abn))
        {
            ASSERT_EQ(m_vol.allocation().setRange(abn, 1), fs::kFsOk);
            ASSERT_GT(m_vol.volumeHeader().freeBlocks, 0u);
            --m_vol.volumeHeader().freeBlocks;
        }
    }

    ASSERT_EQ(m_vol.open("/ae.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    const std::uint32_t bs = m_vol.volumeHeader().blockSize;
    const std::uint32_t kSize = 9u * bs;
    std::vector<std::uint8_t> payload(kSize, 0x5E);
    ASSERT_EQ(m_vol.setxattr("/ae.txt", "user.ae", payload.data(), kSize), fs::kFsOk);

    std::uint32_t cnid = 0;
    ASSERT_EQ(m_vol.catalog().resolvePath("/ae.txt", cnid), fs::kFsOk);
    std::uint32_t recType = 0;
    fs::hfsplus::ForkData fork{};
    ASSERT_EQ(m_vol.attributes().inspect(cnid, "user.ae", recType, fork), fs::kFsOk);
    ASSERT_EQ(recType, fs::hfsplus::kAttrRecForkData);
    std::uint32_t covered = 0;
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        covered += fork.extents[i].blockCount;
    }
    ASSERT_EQ(covered, 8u);
    std::array<fs::hfsplus::Extent, 8> overflow{};
    bool found = false;
    ASSERT_EQ(m_vol.attributes().lookupAttrExtents(cnid, "user.ae", covered, overflow, found),
              fs::kFsOk);
    ASSERT_TRUE(found);

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), fs::kFsOk);
    EXPECT_EQ(errors, 0u);
}

TEST_F(HfsPlusVolumeTest, CheckDetectsAttrExtentsBitmapHole)
{
    formatAndMount();

    const std::uint32_t userStart = m_vol.firstUserAbn();
    const std::uint32_t total = m_vol.volumeHeader().totalBlocks;
    for (std::uint32_t abn = userStart; abn < total; abn += 2)
    {
        if (!m_vol.allocation().isUsed(abn))
        {
            ASSERT_EQ(m_vol.allocation().setRange(abn, 1), fs::kFsOk);
            ASSERT_GT(m_vol.volumeHeader().freeBlocks, 0u);
            --m_vol.volumeHeader().freeBlocks;
        }
    }

    ASSERT_EQ(m_vol.open("/aehole.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    const std::uint32_t bs = m_vol.volumeHeader().blockSize;
    const std::uint32_t kSize = 9u * bs;
    std::vector<std::uint8_t> payload(kSize, 0x44);
    ASSERT_EQ(m_vol.setxattr("/aehole.txt", "user.ae", payload.data(), kSize), fs::kFsOk);

    std::uint32_t cnid = 0;
    ASSERT_EQ(m_vol.catalog().resolvePath("/aehole.txt", cnid), fs::kFsOk);
    std::uint32_t recType = 0;
    fs::hfsplus::ForkData fork{};
    ASSERT_EQ(m_vol.attributes().inspect(cnid, "user.ae", recType, fork), fs::kFsOk);
    ASSERT_EQ(recType, fs::hfsplus::kAttrRecForkData);
    std::uint32_t covered = 0;
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        covered += fork.extents[i].blockCount;
    }
    ASSERT_EQ(covered, 8u);

    std::array<fs::hfsplus::Extent, 8> overflow{};
    bool found = false;
    ASSERT_EQ(m_vol.attributes().lookupAttrExtents(cnid, "user.ae", covered, overflow, found),
              fs::kFsOk);
    ASSERT_TRUE(found);
    ASSERT_GT(overflow[0].blockCount, 0u);

    ASSERT_EQ(m_vol.allocation().clearRange(overflow[0].startBlock, 1), fs::kFsOk);

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), fs::kFsErrCorrupt);
    EXPECT_GT(errors, 0u);
}

TEST_F(HfsPlusVolumeTest, CheckDetectsFileCountMismatch)
{
    formatAndMount();
    ASSERT_EQ(m_vol.mkdir("/d"), fs::kFsOk);
    std::uint32_t errors = 0;
    ASSERT_EQ(m_vol.check(errors), fs::kFsOk);

    // Poison VH fileCount without touching the catalog.
    m_vol.volumeHeader().fileCount += 7;
    errors = 0;
    EXPECT_EQ(m_vol.check(errors), fs::kFsErrCorrupt);
    EXPECT_GT(errors, 0u);
}

TEST_F(HfsPlusVolumeTest, CheckBoundsWalkForCorruptedExtentBlockCount)
{
    formatAndMount();
    ASSERT_EQ(m_vol.mkdir("/d"), fs::kFsOk);

    // A corrupted/crafted extent blockCount is an untrusted on-disk field
    // (up to 4 billion); check() must not spend anywhere near that many
    // AllocationBitmap::isUsed() iterations walking a single extent.
    m_vol.volumeHeader().catalogFile.extents[0].blockCount = 0xFFFFFFFFu;

    std::uint32_t errors = 0;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(m_vol.check(errors), fs::kFsErrCorrupt);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_GT(errors, 0u);
    EXPECT_LT(elapsed, std::chrono::seconds(2))
        << "check() should bound its walk to the volume's own total block count";
}

TEST_F(HfsPlusVolumeTest, CheckDetectsCorruptVolumeHeaderSignature)
{
    formatAndMount();

    // Corrupt only the alternate header after mount has finished writing.
    const std::uint64_t volBytes = static_cast<std::uint64_t>(m_vol.volumeHeader().totalBlocks) *
                                   m_vol.volumeHeader().blockSize;
    const std::uint64_t altOff = volBytes - fs::hfsplus::kAlternateVolumeHeaderOffset;
    test::g_mockDisk.storage[static_cast<std::size_t>(altOff)] = 0x00;
    test::g_mockDisk.storage[static_cast<std::size_t>(altOff) + 1] = 0x00;

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), fs::kFsErrCorrupt);
    EXPECT_GT(errors, 0u);
}

TEST_F(HfsPlusVolumeTest, MountUnwrapsHfsWrapper)
{
    ASSERT_EQ(m_vol.format(), fs::kFsOk);

    // Insert classic-wrapper padding so the HFS+ image starts at allocation block 1.
    constexpr std::uint32_t kWrapperAlBlkSiz = 4096;
    constexpr std::uint16_t kEmbedStartAbn = 1;
    const std::uint64_t embedOff = static_cast<std::uint64_t>(kEmbedStartAbn) * kWrapperAlBlkSiz;
    auto &storage = test::g_mockDisk.storage;
    storage.insert(storage.begin(), static_cast<std::size_t>(embedOff), 0);
    test::g_mockDisk.sectorCount = static_cast<std::uint32_t>(storage.size() / fs::kSectorSize);

    // Classic HFS MDB at byte 1024 with embedded HFS+ descriptor.
    std::uint8_t *mdb = storage.data() + fs::hfsplus::kVolumeHeaderOffset;
    fs::hfsplus::storeBe16(mdb + fs::hfsplus::kMdbSigOffset, fs::hfsplus::kSigHfsMdb);
    fs::hfsplus::storeBe32(mdb + fs::hfsplus::kMdbAlBlkSizOffset, kWrapperAlBlkSiz);
    fs::hfsplus::storeBe16(mdb + fs::hfsplus::kMdbAlBlStOffset, 0);
    fs::hfsplus::storeBe16(mdb + fs::hfsplus::kMdbEmbedSigOffset, fs::hfsplus::kSigHfsPlus);
    fs::hfsplus::storeBe16(mdb + fs::hfsplus::kMdbEmbedExtentOffset, kEmbedStartAbn);
    fs::hfsplus::storeBe16(mdb + fs::hfsplus::kMdbEmbedExtentOffset + 2, 100);

    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_EQ(m_vol.blockIo().volumeByteOffset(), embedOff);
    EXPECT_EQ(m_vol.mkdir("/wrapped"), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, FormatCreatesHotFilesBtree)
{
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    fs::FileStat st{};
    ASSERT_EQ(m_vol.stat("/.hotfiles.btree", st), fs::kFsOk);
    EXPECT_GT(st.size, 0u);

    // HotFilesInfo lives in the B-tree header user-data record.
    const std::int32_t h = m_vol.open("/.hotfiles.btree", fs::kFsRead);
    ASSERT_GE(h, 0);
    std::array<std::uint8_t, 512> hdr{};
    ASSERT_EQ(m_vol.read(h, hdr.data(), static_cast<std::uint32_t>(hdr.size())),
              static_cast<std::int32_t>(hdr.size()));
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);
    fs::hfsplus::HotFilesInfo info{};
    fs::hfsplus::decodeHotFilesInfo(hdr.data() + fs::hfsplus::kBtHeaderDataOffset, info);
    EXPECT_EQ(info.magic, fs::hfsplus::kHotFilesInfoMagic);
    EXPECT_EQ(info.duration, fs::hfsplus::kHotFileDefaultDuration);
    EXPECT_EQ(info.maxFileCount, fs::hfsplus::kHotFileDefaultMaxFileCount);
}

TEST_F(HfsPlusVolumeTest, ReadRecordsHotFileThread)
{
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    const char msg[] = "hot";
    const std::int32_t w = m_vol.open("/hot.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(w, 0);
    ASSERT_EQ(m_vol.write(w, reinterpret_cast<const std::uint8_t *>(msg),
                          static_cast<std::uint32_t>(sizeof(msg) - 1)),
              static_cast<std::int32_t>(sizeof(msg) - 1));
    ASSERT_EQ(m_vol.close(w), fs::kFsOk);

    // Auto-record on read() must not collide with user data extents.
    {
        fs::hfsplus::CatalogLookupResult hl{};
        ASSERT_EQ(m_vol.catalog().lookup(fs::hfsplus::kCnRootFolder, ".hotfiles.btree", hl),
                  fs::kFsOk);
        fs::hfsplus::CatalogFileRecord hf{};
        ASSERT_EQ(fs::hfsplus::Catalog::decodeFileRecord(hl.recordBuf, hl.recordLen, hf),
                  fs::kFsOk);
        fs::hfsplus::CatalogLookupResult fl{};
        ASSERT_EQ(m_vol.catalog().lookup(fs::hfsplus::kCnRootFolder, "hot.txt", fl), fs::kFsOk);
        fs::hfsplus::CatalogFileRecord ff{};
        ASSERT_EQ(fs::hfsplus::Catalog::decodeFileRecord(fl.recordBuf, fl.recordLen, ff),
                  fs::kFsOk);
        const std::uint32_t hotStart = hf.dataFork.extents[0].startBlock;
        const std::uint32_t hotEnd = hotStart + hf.dataFork.extents[0].blockCount;
        const std::uint32_t fileStart = ff.dataFork.extents[0].startBlock;
        EXPECT_GE(fileStart, hotEnd);
    }

    fs::hfsplus::CatalogLookupResult fileLr{};
    ASSERT_EQ(m_vol.catalog().lookup(fs::hfsplus::kCnRootFolder, "hot.txt", fileLr), fs::kFsOk);
    fs::hfsplus::CatalogFileRecord fileFr{};
    ASSERT_EQ(fs::hfsplus::Catalog::decodeFileRecord(fileLr.recordBuf, fileLr.recordLen, fileFr),
              fs::kFsOk);

    const std::int32_t r = m_vol.open("/hot.txt", fs::kFsRead);
    ASSERT_GE(r, 0);
    char buf[8]{};
    ASSERT_EQ(m_vol.read(r, reinterpret_cast<std::uint8_t *>(buf), sizeof(buf)), 3);
    EXPECT_STREQ(buf, "hot");
    ASSERT_EQ(m_vol.close(r), fs::kFsOk);

    fs::hfsplus::CatalogLookupResult lr{};
    ASSERT_EQ(m_vol.catalog().lookup(fs::hfsplus::kCnRootFolder, ".hotfiles.btree", lr), fs::kFsOk);
    fs::hfsplus::CatalogFileRecord hotFr{};
    ASSERT_EQ(fs::hfsplus::Catalog::decodeFileRecord(lr.recordBuf, lr.recordLen, hotFr), fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kCatalogNodeSize> node{};
    fs::hfsplus::BTree hotTree{};
    hotTree.bind(&m_vol.blockIo(), &hotFr.dataFork, node.data());
    fs::hfsplus::BtHeader hh{};
    ASSERT_EQ(hotTree.readHeader(hh), fs::kFsOk);
    EXPECT_GE(hh.leafRecords, 1u);

    std::uint8_t threadKey[fs::hfsplus::kHotFileKeyLength]{};
    fs::hfsplus::encodeHotFileKey(fs::hfsplus::kForkTypeData, fs::hfsplus::kHotFileLookupTag,
                                  fileFr.fileId, threadKey);
    std::uint32_t nodeNum = 0;
    std::uint16_t recIdx = 0;
    bool found = false;
    ASSERT_EQ(hotTree.search(threadKey, fs::hfsplus::kHotFileKeyLength,
                             fs::hfsplus::hotFileKeyCompare, nullptr, nodeNum, recIdx, found),
              fs::kFsOk);
    EXPECT_TRUE(found);
}

TEST_F(HfsPlusVolumeTest, ReadBumpsHotFileTemperature)
{
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    const std::int32_t w = m_vol.open("/bump.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(w, 0);
    ASSERT_EQ(m_vol.write(w, reinterpret_cast<const std::uint8_t *>("ab"), 2), 2);
    ASSERT_EQ(m_vol.close(w), fs::kFsOk);

    fs::hfsplus::CatalogLookupResult fileLr{};
    ASSERT_EQ(m_vol.catalog().lookup(fs::hfsplus::kCnRootFolder, "bump.txt", fileLr), fs::kFsOk);
    fs::hfsplus::CatalogFileRecord fileFr{};
    ASSERT_EQ(fs::hfsplus::Catalog::decodeFileRecord(fileLr.recordBuf, fileLr.recordLen, fileFr),
              fs::kFsOk);

    auto readOnce = [&]()
    {
        const std::int32_t h = m_vol.open("/bump.txt", fs::kFsRead);
        ASSERT_GE(h, 0);
        char b[4]{};
        ASSERT_EQ(m_vol.read(h, reinterpret_cast<std::uint8_t *>(b), sizeof(b)), 2);
        ASSERT_EQ(m_vol.close(h), fs::kFsOk);
    };
    readOnce();
    readOnce();

    fs::hfsplus::CatalogLookupResult lr{};
    ASSERT_EQ(m_vol.catalog().lookup(fs::hfsplus::kCnRootFolder, ".hotfiles.btree", lr), fs::kFsOk);
    fs::hfsplus::CatalogFileRecord hotFr{};
    ASSERT_EQ(fs::hfsplus::Catalog::decodeFileRecord(lr.recordBuf, lr.recordLen, hotFr), fs::kFsOk);
    std::array<std::uint8_t, fs::hfsplus::kCatalogNodeSize> node{};
    fs::hfsplus::BTree hotTree{};
    hotTree.bind(&m_vol.blockIo(), &hotFr.dataFork, node.data());
    fs::hfsplus::BtHeader hh{};
    ASSERT_EQ(hotTree.readHeader(hh), fs::kFsOk);

    std::uint8_t threadKey[fs::hfsplus::kHotFileKeyLength]{};
    fs::hfsplus::encodeHotFileKey(fs::hfsplus::kForkTypeData, fs::hfsplus::kHotFileLookupTag,
                                  fileFr.fileId, threadKey);
    std::uint32_t nodeNum = 0;
    std::uint16_t recIdx = 0;
    bool found = false;
    ASSERT_EQ(hotTree.search(threadKey, fs::hfsplus::kHotFileKeyLength,
                             fs::hfsplus::hotFileKeyCompare, nullptr, nodeNum, recIdx, found),
              fs::kFsOk);
    ASSERT_TRUE(found);
    std::uint16_t dataLen = 0;
    const std::uint8_t *data = hotTree.recordData(recIdx, dataLen);
    ASSERT_NE(data, nullptr);
    ASSERT_GE(dataLen, 4u);
    EXPECT_EQ(fs::hfsplus::loadBe32(data), fs::hfsplus::kHotFileMinTemperature + 1u);
}

TEST_F(HfsPlusVolumeTest, FormatWrappedMountsViaMdb)
{
    ASSERT_EQ(m_vol.formatWrapped(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_EQ(m_vol.blockIo().volumeByteOffset(), 4096u);
    ASSERT_EQ(m_vol.mkdir("/wrapped"), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, RenameCycleCheckBoundedByFolderCountNotCatalogIdHighWaterMark)
{
    formatAndMount();
    ASSERT_EQ(m_vol.mkdir("/a"), fs::kFsOk);
    ASSERT_EQ(m_vol.mkdir("/b"), fs::kFsOk);
    ASSERT_EQ(m_vol.mkdir("/c"), fs::kFsOk);

    fs::hfsplus::CatalogLookupResult bLr{};
    fs::hfsplus::CatalogLookupResult cLr{};
    ASSERT_EQ(m_vol.catalog().lookup(fs::hfsplus::kCnRootFolder, "b", bLr), fs::kFsOk);
    ASSERT_EQ(m_vol.catalog().lookup(fs::hfsplus::kCnRootFolder, "c", cLr), fs::kFsOk);

    // A corrupted thread-parent chain that cycles between b and c only --
    // deliberately excluding both the root and the folder actually being
    // moved (a), so the walk can never terminate by reaching either of
    // those and must instead run to the loop's own bound.
    corruptThreadParent(bLr.cnid, cLr.cnid);
    corruptThreadParent(cLr.cnid, bLr.cnid);

    // Simulate a long-lived, heavily soak-tested volume: nextCatalogId is
    // huge (it only ever grows) while the real folder count stays tiny.
    // Pre-fix, the cycle-check loop bound tracked nextCatalogId directly, so
    // this alone would make a single corrupted-cycle rename spin through
    // millions of blocking catalog lookups.
    m_vol.volumeHeader().nextCatalogId = 10000000u;

    const auto start = std::chrono::steady_clock::now();
    const std::int32_t rn = m_vol.rename("/a", "/c/moved-a");
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_EQ(rn, fs::kFsErrCorrupt)
        << "an unresolvable ancestor chain (never reaching root or the moving "
           "folder) must report corruption once the bound is exhausted";
    EXPECT_LT(elapsed, std::chrono::seconds(2))
        << "cycle check should bound its walk to the volume's own folder count";
}

TEST_F(HfsPlusVolumeTest, WriteFailsCleanlyOnDiskFullAndVolumeStaysConsistent)
{
    // Finding #23 test-gap: drive a real formatted volume to genuine
    // exhaustion via write() and confirm the failure is clean (no partial/
    // corrupt growth, no crash) and the volume is still fully usable and
    // consistent afterward -- including a *second* operation (mkdir) that
    // must also see the same disk-full condition rather than corrupting
    // something while trying to claim space that isn't there.
    formatAndMount();

    std::uint32_t freeBefore = 0;
    ASSERT_EQ(m_vol.freeSpace(freeBefore), fs::kFsOk);
    ASSERT_GT(freeBefore, 0u);

    const std::int32_t h = m_vol.open("/hog.bin", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 64 * 1024> chunk{};
    chunk.fill(0x7E);

    std::uint64_t written = 0;
    std::int32_t lastRc = fs::kFsOk;
    // Generous cap: even at the smallest allocation block size this test's
    // volume cannot possibly need anywhere near this many 64 KiB writes to
    // fill up -- a real bug (e.g. an infinite retry) must not hang the suite.
    for (std::uint32_t i = 0; i < 4096; ++i)
    {
        lastRc = m_vol.write(h, chunk.data(), static_cast<std::uint32_t>(chunk.size()));
        if (lastRc < 0)
        {
            break;
        }
        written += static_cast<std::uint64_t>(lastRc);
    }

    ASSERT_LT(lastRc, 0) << "test volume did not actually fill up -- widen the loop or shrink "
                            "the volume";
    EXPECT_TRUE(lastRc == fs::kFsErrNoSpace || lastRc == fs::kFsErrDiskFull)
        << "unexpected error code on disk-full: " << lastRc;

    // The failed write must not have grown the file at all (all-or-nothing).
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);
    fs::FileStat st{};
    ASSERT_EQ(m_vol.stat("/hog.bin", st), fs::kFsOk);
    EXPECT_EQ(st.size, written);

    // A second, unrelated catalog operation must behave sanely once user
    // data blocks are exhausted: mkdir needs no fork data blocks (just a
    // catalog record pair), so it may legitimately still succeed off the
    // catalog tree's own pre-reserved node capacity -- but it must not
    // silently corrupt anything while doing so, and a subsequent stat must
    // agree with whatever mkdir actually reported.
    const std::int32_t mkrc = m_vol.mkdir("/one-more-dir");
    fs::FileStat dirSt{};
    if (mkrc == fs::kFsOk)
    {
        EXPECT_EQ(m_vol.stat("/one-more-dir", dirSt), fs::kFsOk);
    }
    else
    {
        EXPECT_LT(mkrc, 0);
        EXPECT_EQ(m_vol.stat("/one-more-dir", dirSt), fs::kFsErrNotFound);
    }

    std::uint32_t freeAfter = 0;
    ASSERT_EQ(m_vol.freeSpace(freeAfter), fs::kFsOk);
    EXPECT_LT(freeAfter, freeBefore);

    std::uint32_t errors = 99;
    ASSERT_EQ(m_vol.check(errors), fs::kFsOk);
    EXPECT_EQ(errors, 0u);

    // Remount and confirm the fully-written prefix reads back intact.
    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);

    ASSERT_EQ(m_vol.stat("/hog.bin", st), fs::kFsOk);
    EXPECT_EQ(st.size, written);

    const std::int32_t rh = m_vol.open("/hog.bin", fs::kFsRead);
    ASSERT_GE(rh, 0);
    std::array<std::uint8_t, 64 * 1024> readBack{};
    std::uint64_t verified = 0;
    while (verified < written)
    {
        const std::uint32_t want = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(readBack.size(), written - verified));
        const std::int32_t rr = m_vol.read(rh, readBack.data(), want);
        ASSERT_EQ(rr, static_cast<std::int32_t>(want));
        for (std::uint32_t i = 0; i < want; ++i)
        {
            ASSERT_EQ(readBack[i], 0x7E) << "mismatch at byte " << (verified + i);
        }
        verified += want;
    }
    ASSERT_EQ(m_vol.close(rh), fs::kFsOk);

    errors = 99;
    ASSERT_EQ(m_vol.check(errors), fs::kFsOk);
    EXPECT_EQ(errors, 0u);
}

TEST_F(HfsPlusVolumeTest, BindJournalRejectsOverflowingStartupForkWithoutCrashing)
{
    // P2-15: bindJournal()'s legacy JNL2 bounds check used to be
    // `infoAbn + blocks > m_vh.totalBlocks`, which underflows/wraps in
    // uint32_t arithmetic for a corrupted startBlock near UINT32_MAX,
    // letting the journal bind to a wildly out-of-range block. A corrupted
    // volume with this shape must mount with the journal safely disabled
    // (matching the existing "unrecognized startup fork" fallback) rather
    // than crash or attempt I/O at the wrapped-around address.
    formatAndMount();
    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);

    fs::hfsplus::VolumeHeader vh{};
    readRawVolumeHeader(vh);
    vh.attributes &= ~fs::hfsplus::kAttrJournaled;
    vh.journalInfoBlock = 0;
    vh.startupFile = {};
    vh.startupFile.extents[0].startBlock = 0xFFFFFFF0u;
    vh.startupFile.extents[0].blockCount = 32u;
    writeRawVolumeHeader(vh);

    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    EXPECT_EQ(m_vol.journal().mode(), fs::hfsplus::JournalMode::Disabled);

    // The volume must still be fully usable with the journal disabled.
    EXPECT_EQ(m_vol.mkdir("/after-corrupt-startup"), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, MountRejectsCoreForkExtentBeyondTotalBlocks)
{
    // P2-16: initModules() bound the journalInfoBlock against totalBlocks but
    // never validated catalogFile/extentsFile/attributesFile/allocationFile's
    // own on-disk extents before reading through them. A crafted/corrupted
    // volume header with e.g. catalogFile pointed far past the volume must be
    // rejected at mount() rather than reaching the block-device layer with a
    // plausible-looking but out-of-range sector index.
    formatAndMount();
    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);

    fs::hfsplus::VolumeHeader vh{};
    readRawVolumeHeader(vh);
    vh.catalogFile.extents[0].startBlock = vh.totalBlocks + 1000u;
    writeRawVolumeHeader(vh);

    EXPECT_EQ(m_vol.mount(), fs::kFsErrCorrupt);
}

TEST_F(HfsPlusVolumeTest, MountRejectsCoreForkExtentThatOverflows)
{
    // Same as above, but the extent's startBlock+blockCount itself wraps
    // past UINT32_MAX -- forkEndAbn() must treat that as maximally
    // out-of-range rather than a small, in-range wrapped value.
    formatAndMount();
    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);

    fs::hfsplus::VolumeHeader vh{};
    readRawVolumeHeader(vh);
    vh.extentsFile.extents[0].startBlock = 0xFFFFFFF0u;
    vh.extentsFile.extents[0].blockCount = 32u;
    writeRawVolumeHeader(vh);

    EXPECT_EQ(m_vol.mount(), fs::kFsErrCorrupt);
}

TEST_F(HfsPlusVolumeTest, RenameToIdenticalPathIsANoOp)
{
    // P3-15: POSIX rename() treats renaming a path to itself as a harmless
    // no-op, not a collision with itself.
    formatAndMount();
    std::int32_t h = m_vol.open("/a.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>("hello"), 5), 5);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    EXPECT_EQ(m_vol.rename("/a.txt", "/a.txt"), fs::kFsOk);

    fs::FileStat st{};
    ASSERT_EQ(m_vol.stat("/a.txt", st), fs::kFsOk);
    EXPECT_EQ(st.size, 5u);

    const std::int32_t rh = m_vol.open("/a.txt", fs::kFsRead);
    ASSERT_GE(rh, 0);
    char data[8]{};
    ASSERT_EQ(m_vol.read(rh, reinterpret_cast<std::uint8_t *>(data), sizeof(data)), 5);
    EXPECT_STREQ(data, "hello");
    ASSERT_EQ(m_vol.close(rh), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, RenameToDifferentCaseOfSamePathStillRenames)
{
    // The identical-path short-circuit compares raw byte strings, not
    // case-folded names, so it must not swallow a legitimate same-parent
    // rename that only changes stored case on a (default) case-insensitive,
    // case-preserving volume.
    formatAndMount();
    std::int32_t h = m_vol.open("/a.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>("hi"), 2), 2);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    EXPECT_EQ(m_vol.rename("/a.txt", "/A.txt"), fs::kFsOk);

    fs::FileStat st{};
    ASSERT_EQ(m_vol.stat("/A.txt", st), fs::kFsOk);
    EXPECT_EQ(st.size, 2u);

    fs::hfsplus::CatalogLookupResult lr{};
    ASSERT_EQ(m_vol.catalog().lookup(fs::hfsplus::kCnRootFolder, "A.txt", lr), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, CheckReportsIncompleteWhenCatalogWalkIsCapped)
{
    // P2-5: Fsck's catalog leaf walk caps at kMaxWalk (4096) records. Below
    // that cap, the fix is a no-op (still compares files/folders against the
    // volume header). Past it, a genuine fileCount/folderCount mismatch was
    // previously silently skipped and check() could return kFsOk on a
    // catalog whose header disagreed with reality -- it must now report the
    // check as incomplete (kFsErrCorrupt) instead of false confidence.
    test::initMockDisk(262144);  // 128 MiB: room for 4096+ catalog entries.
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);

    constexpr std::uint32_t kFileCount = 4200;  // > Fsck's kMaxWalk
    for (std::uint32_t i = 0; i < kFileCount; ++i)
    {
        char path[32];
        std::snprintf(path, sizeof(path), "/f%05u", i);
        ASSERT_EQ(m_vol.mkdir(path), fs::kFsOk) << "i=" << i;
    }

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), fs::kFsErrCorrupt);
    EXPECT_GT(errors, 0u);
}

TEST_F(HfsPlusVolumeTest, CheckDetectsCorruptHotFilesHeader)
{
    // P3-7: the Hot Files B-tree header check only verified readHeader()'s
    // own success and nodeSize != 0 -- no cross-check of the header's
    // internal consistency. Corrupt freeNodes to exceed totalNodes (an
    // invariant BTree::allocateNode itself relies on elsewhere) via the
    // normal file API against the real ".hotfiles.btree" pass-through file.
    ASSERT_EQ(m_vol.format(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);

    const std::int32_t h = m_vol.open("/.hotfiles.btree", fs::kFsRead | fs::kFsWrite);
    ASSERT_GE(h, 0);
    constexpr std::int32_t kFreeNodesOffset =
        static_cast<std::int32_t>(fs::hfsplus::kBtNodeDescSize) + 26;
    ASSERT_EQ(m_vol.seek(h, kFreeNodesOffset, fs::kSeekSet), kFreeNodesOffset);
    const std::uint8_t bogusFreeNodes[4] = {0xFF, 0xFF, 0xFF, 0xFF};
    ASSERT_EQ(m_vol.write(h, bogusFreeNodes, 4), 4);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), fs::kFsErrCorrupt);
    EXPECT_GT(errors, 0u);
}

TEST_F(HfsPlusVolumeTest, OpenTruncPersistsFreedBlocksInVolumeHeader)
{
    // open(O_TRUNC) must flush the allocation bitmap and volume header inside
    // the same journal transaction as freeForkExtents(), so freed ABNs are
    // durable before close() updates the catalog fork record.
    formatAndMount();

    constexpr std::uint32_t kBytes = fs::hfsplus::kDefaultBlockSize * 8;
    std::vector<std::uint8_t> payload(kBytes, 0xAB);
    std::int32_t h = m_vol.open("/trunc-me.bin", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.write(h, payload.data(), kBytes), static_cast<std::int32_t>(kBytes));
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    fs::hfsplus::VolumeHeader before{};
    readRawVolumeHeader(before);

    h = m_vol.open("/trunc-me.bin", fs::kFsWrite | fs::kFsTrunc);
    ASSERT_GE(h, 0);

    fs::hfsplus::VolumeHeader after{};
    readRawVolumeHeader(after);
    EXPECT_GT(after.freeBlocks, before.freeBlocks);

    ASSERT_EQ(m_vol.close(h), fs::kFsOk);
    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);

    // Freed space must still be usable after remount.
    h = m_vol.open("/reuse.bin", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.write(h, payload.data(), kBytes), static_cast<std::int32_t>(kBytes));
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);
}

TEST_F(HfsPlusVolumeTest, MountRejectsHostileAppleJournalInfoBlockGeometry)
{
    formatAndMount();
    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);

    fs::hfsplus::VolumeHeader vh{};
    readRawVolumeHeader(vh);
    ASSERT_NE(vh.journalInfoBlock, 0u);
    ASSERT_NE((vh.attributes & fs::hfsplus::kAttrJournaled), 0u);

    const std::uint32_t bs = vh.blockSize;
    std::uint8_t *jib =
        test::g_mockDisk.storage.data() + static_cast<std::size_t>(vh.journalInfoBlock) * bs;
    fs::hfsplus::storeBe32(jib + fs::hfsplus::kJibFlagsOffset, fs::hfsplus::kJiJournalInFsMask);
    fs::hfsplus::storeBe64(jib + fs::hfsplus::kJibOffsetOffset, UINT64_MAX - 1024u);
    fs::hfsplus::storeBe64(jib + fs::hfsplus::kJibSizeOffset, 4096u);

    EXPECT_EQ(m_vol.mount(), fs::kFsErrCorrupt);
}
