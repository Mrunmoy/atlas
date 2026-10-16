#include "fs/hfsplus/Catalog.h"
#include "MockBlockDevice.h"
#include "fs/hfsplus/Endian.h"
#include "fs/hfsplus/HfsPlusVolume.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstring>

namespace
{
    class CatalogTest : public ::testing::Test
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

        // Reads a folder's valence straight out of the on-disk catalog, using
        // TN1150 record framing rather than the volume's own accessors.
        std::int64_t folderValenceOnDisk(std::uint32_t cnid)
        {
            fs::hfsplus::VolumeHeader vh{};
            if (!fs::hfsplus::decodeVolumeHeader(
                    test::g_mockDisk.storage.data() + fs::hfsplus::kVolumeHeaderOffset, vh))
            {
                return -1;
            }

            const std::uint8_t *cat =
                test::g_mockDisk.storage.data() +
                static_cast<std::size_t>(vh.catalogFile.extents[0].startBlock) * vh.blockSize;
            const std::uint16_t nodeSize = fs::hfsplus::loadBe16(cat + 14 + 18);
            std::uint32_t node = fs::hfsplus::loadBe32(cat + 14 + 10);

            while (node != 0)
            {
                const std::uint8_t *n = cat + static_cast<std::size_t>(node) * nodeSize;
                const std::uint16_t count = fs::hfsplus::loadBe16(n + 10);
                for (std::uint16_t i = 0; i < count; ++i)
                {
                    const std::uint16_t off = fs::hfsplus::loadBe16(n + nodeSize - 2 * (i + 1));
                    const std::uint16_t next = fs::hfsplus::loadBe16(n + nodeSize - 2 * (i + 2));
                    std::uint16_t dataOff =
                        static_cast<std::uint16_t>(off + 2 + fs::hfsplus::loadBe16(n + off));
                    if ((dataOff & 1u) != 0)
                    {
                        ++dataOff;
                    }

                    fs::hfsplus::CatalogFolderRecord fr{};
                    if (fs::hfsplus::Catalog::decodeFolderRecord(
                            n + dataOff, static_cast<std::uint16_t>(next - dataOff), fr) !=
                        fs::kFsOk)
                    {
                        continue;
                    }
                    if (fr.folderId == cnid)
                    {
                        return static_cast<std::int64_t>(fr.valence);
                    }
                }
                node = fs::hfsplus::loadBe32(n + 0);
            }
            return -1;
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

TEST_F(CatalogTest, RenameAcrossFoldersKeepsForkContents)
{
    // rename() re-keys the catalog record verbatim, so the data fork extents (and
    // therefore the file contents) survive a move to a different parent.
    ASSERT_EQ(m_vol.mkdir("/src"), fs::kFsOk);
    ASSERT_EQ(m_vol.mkdir("/dst"), fs::kFsOk);

    const std::int32_t h = m_vol.open("/src/data.bin", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const std::uint8_t payload[] = {1, 2, 3, 4, 5};
    ASSERT_EQ(m_vol.write(h, payload, sizeof(payload)), static_cast<std::int32_t>(sizeof(payload)));
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    ASSERT_EQ(m_vol.rename("/src/data.bin", "/dst/moved.bin"), fs::kFsOk);

    fs::FileStat gone{};
    EXPECT_EQ(m_vol.stat("/src/data.bin", gone), fs::kFsErrNotFound);

    fs::FileStat moved{};
    ASSERT_EQ(m_vol.stat("/dst/moved.bin", moved), fs::kFsOk);
    EXPECT_EQ(moved.size, sizeof(payload));

    const std::int32_t r = m_vol.open("/dst/moved.bin", fs::kFsRead);
    ASSERT_GE(r, 0);
    std::uint8_t out[sizeof(payload)] = {};
    EXPECT_EQ(m_vol.read(r, out, sizeof(out)), static_cast<std::int32_t>(sizeof(out)));
    EXPECT_EQ(std::memcmp(out, payload, sizeof(payload)), 0);
    EXPECT_EQ(m_vol.close(r), fs::kFsOk);
}

TEST_F(CatalogTest, FolderValenceTracksImmediateChildren)
{
    // fsck_hfs treats a stale valence as a repairable error, so every create,
    // delete and move has to keep it in step. Format seeds ".hotfiles.btree".
    EXPECT_EQ(folderValenceOnDisk(fs::hfsplus::kCnRootFolder), 1);

    ASSERT_EQ(m_vol.mkdir("/docs"), fs::kFsOk);
    std::uint32_t docsCnid = 0;
    ASSERT_EQ(m_vol.catalog().resolvePath("/docs", docsCnid), fs::kFsOk);
    EXPECT_EQ(folderValenceOnDisk(fs::hfsplus::kCnRootFolder), 2);
    EXPECT_EQ(folderValenceOnDisk(docsCnid), 0);

    for (int i = 0; i < 3; ++i)
    {
        char path[32] = {};
        std::snprintf(path, sizeof(path), "/docs/f%d.bin", i);
        const std::int32_t h = m_vol.open(path, fs::kFsCreate | fs::kFsWrite);
        ASSERT_GE(h, 0);
        ASSERT_EQ(m_vol.close(h), fs::kFsOk);
    }
    EXPECT_EQ(folderValenceOnDisk(docsCnid), 3);
    EXPECT_EQ(folderValenceOnDisk(fs::hfsplus::kCnRootFolder), 2);

    // Nested folders count once in their parent, not in the grandparent.
    ASSERT_EQ(m_vol.mkdir("/docs/sub"), fs::kFsOk);
    EXPECT_EQ(folderValenceOnDisk(docsCnid), 4);
    EXPECT_EQ(folderValenceOnDisk(fs::hfsplus::kCnRootFolder), 2);

    ASSERT_EQ(m_vol.remove("/docs/f1.bin"), fs::kFsOk);
    EXPECT_EQ(folderValenceOnDisk(docsCnid), 3);

    // A move must decrement the old parent and increment the new one.
    ASSERT_EQ(m_vol.rename("/docs/f0.bin", "/moved.bin"), fs::kFsOk);
    EXPECT_EQ(folderValenceOnDisk(docsCnid), 2);
    EXPECT_EQ(folderValenceOnDisk(fs::hfsplus::kCnRootFolder), 3);

    // Renaming in place leaves the count alone.
    ASSERT_EQ(m_vol.rename("/moved.bin", "/still-here.bin"), fs::kFsOk);
    EXPECT_EQ(folderValenceOnDisk(fs::hfsplus::kCnRootFolder), 3);

    ASSERT_EQ(m_vol.remove("/docs/sub"), fs::kFsOk);
    EXPECT_EQ(folderValenceOnDisk(docsCnid), 1);
}

TEST_F(CatalogTest, ValenceSurvivesRemount)
{
    ASSERT_EQ(m_vol.mkdir("/keep"), fs::kFsOk);
    std::uint32_t keepCnid = 0;
    ASSERT_EQ(m_vol.catalog().resolvePath("/keep", keepCnid), fs::kFsOk);
    const std::int32_t h = m_vol.open("/keep/a.bin", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);

    // Root already contains ".hotfiles.btree" from format.
    EXPECT_EQ(folderValenceOnDisk(fs::hfsplus::kCnRootFolder), 2);
    EXPECT_EQ(folderValenceOnDisk(keepCnid), 1);
}

TEST_F(CatalogTest, RemoveNonEmptyDirectoryFails)
{
    ASSERT_EQ(m_vol.mkdir("/nest"), fs::kFsOk);
    const std::int32_t h = m_vol.open("/nest/child.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    EXPECT_EQ(m_vol.remove("/nest"), fs::kFsErrNotEmpty);
    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/nest/child.txt", st), fs::kFsOk);
}

TEST_F(CatalogTest, RenameRefusesExistingDestination)
{
    const std::int32_t a = m_vol.open("/a.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(a, 0);
    ASSERT_EQ(m_vol.close(a), fs::kFsOk);
    const std::int32_t b = m_vol.open("/b.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(b, 0);
    ASSERT_EQ(m_vol.close(b), fs::kFsOk);

    EXPECT_EQ(m_vol.rename("/a.txt", "/b.txt"), fs::kFsErrExists);
    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/a.txt", st), fs::kFsOk);
}

TEST_F(CatalogTest, AccentedNameNfcLookupIsCaseInsensitive)
{
    // NFC input is stored as HFS+ NFD; case-insensitive compare finds É/é forms.
    ASSERT_EQ(m_vol.mkdir("/caf\xC3\xA9"), fs::kFsOk);  // café
    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat("/caf\xC3\xA9", st), fs::kFsOk);
    EXPECT_EQ(m_vol.stat("/CAF\xC3\x89", st), fs::kFsOk);  // CAFÉ
    EXPECT_TRUE((st.attributes & fs::kAttrDirectory) != 0);
}

TEST_F(CatalogTest, DirEntNameCapacityExceedsPathLimit)
{
    // Path APIs stay at kMaxPathLen; readdir must fit HFS+ 255 UTF-16 -> UTF-8.
    EXPECT_EQ(fs::kMaxPathLen, 64u);
    EXPECT_GE(fs::kMaxDirEntNameLen, 255u * 3u + 1u);
    EXPECT_EQ(sizeof(static_cast<fs::DirEnt *>(nullptr)->name), fs::kMaxDirEntNameLen);
}

TEST_F(CatalogTest, OpendirListsChildrenSkipsThreads)
{
    ASSERT_EQ(m_vol.mkdir("/list"), fs::kFsOk);
    ASSERT_EQ(m_vol.mkdir("/list/sub"), fs::kFsOk);
    const std::int32_t h = m_vol.open("/list/a.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    const char payload[] = "hi";
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>(payload), 2), 2);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    const std::int32_t d = m_vol.opendir("/list");
    ASSERT_GE(d, 0);

    bool sawSub = false;
    bool sawFile = false;
    for (;;)
    {
        fs::DirEnt ent{};
        const std::int32_t rc = m_vol.readdir(d, ent);
        if (rc == fs::kFsErrNotFound)
        {
            break;
        }
        ASSERT_EQ(rc, fs::kFsOk) << ent.name;
        ASSERT_NE(ent.name[0], '\0');
        if (std::strcmp(ent.name, "sub") == 0)
        {
            EXPECT_TRUE((ent.attributes & fs::kAttrDirectory) != 0);
            sawSub = true;
        }
        else if (std::strcmp(ent.name, "a.txt") == 0)
        {
            EXPECT_EQ(ent.size, 2u);
            EXPECT_TRUE((ent.attributes & fs::kAttrDirectory) == 0);
            sawFile = true;
        }
    }
    EXPECT_TRUE(sawSub);
    EXPECT_TRUE(sawFile);
    EXPECT_EQ(m_vol.closedir(d), fs::kFsOk);

    // Empty directory yields immediate end.
    ASSERT_EQ(m_vol.mkdir("/empty"), fs::kFsOk);
    const std::int32_t e = m_vol.opendir("/empty");
    ASSERT_GE(e, 0);
    fs::DirEnt none{};
    EXPECT_EQ(m_vol.readdir(e, none), fs::kFsErrNotFound);
    EXPECT_EQ(m_vol.closedir(e), fs::kFsOk);
}

TEST_F(CatalogTest, MkdirUnderFileFails)
{
    const std::int32_t h = m_vol.open("/file.txt", fs::kFsCreate | fs::kFsWrite);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);
    EXPECT_EQ(m_vol.mkdir("/file.txt/child"), fs::kFsErrNotFound);
}

TEST(HfsPlusCatalogRecords, FolderRecordIsEightyEightBytesAtTn1150Offsets)
{
    fs::hfsplus::CatalogFolderRecord in{};
    in.valence = 7;
    in.folderId = 0x11223344;
    in.createDate = 0xC0000001;
    in.contentModDate = 0xC0000002;
    in.attributeModDate = 0xC0000003;
    in.accessDate = 0xC0000004;
    in.backupDate = 0xC0000005;
    in.permissions.ownerId = 501;
    in.permissions.groupId = 20;
    in.permissions.fileMode = 0x41ED;  // drwxr-xr-x
    in.userInfo[0] = 0xAB;
    in.finderInfo[15] = 0xCD;
    in.textEncoding = 0;

    std::array<std::uint8_t, 128> raw{};
    std::uint16_t len = 0;
    ASSERT_EQ(fs::hfsplus::Catalog::encodeFolderRecord(in, raw.data(),
                                                       static_cast<std::uint16_t>(raw.size()), len),
              fs::kFsOk);
    EXPECT_EQ(len, fs::hfsplus::kCatalogFolderRecordSize);

    EXPECT_EQ(static_cast<std::int16_t>(fs::hfsplus::loadBe16(raw.data() + 0)),
              fs::hfsplus::kCatalogFolderRecord);
    EXPECT_EQ(fs::hfsplus::loadBe16(raw.data() + 2), fs::hfsplus::kCatalogThreadExistsMask);
    EXPECT_EQ(fs::hfsplus::loadBe32(raw.data() + 4), 7u);
    EXPECT_EQ(fs::hfsplus::loadBe32(raw.data() + 8), 0x11223344u);
    EXPECT_EQ(fs::hfsplus::loadBe32(raw.data() + 12), 0xC0000001u);
    EXPECT_EQ(fs::hfsplus::loadBe32(raw.data() + 28), 0xC0000005u);
    EXPECT_EQ(fs::hfsplus::loadBe32(raw.data() + 32), 501u);     // BSDInfo.ownerID
    EXPECT_EQ(fs::hfsplus::loadBe16(raw.data() + 42), 0x41EDu);  // BSDInfo.fileMode
    EXPECT_EQ(raw[48], 0xAB);                                    // userInfo
    EXPECT_EQ(raw[79], 0xCD);                                    // finderInfo last byte
    EXPECT_EQ(fs::hfsplus::loadBe32(raw.data() + 80), 0u);       // textEncoding

    fs::hfsplus::CatalogFolderRecord out{};
    ASSERT_EQ(fs::hfsplus::Catalog::decodeFolderRecord(raw.data(), len, out), fs::kFsOk);
    EXPECT_EQ(out.recordType, in.recordType);
    EXPECT_EQ(out.valence, in.valence);
    EXPECT_EQ(out.folderId, in.folderId);
    EXPECT_EQ(out.backupDate, in.backupDate);
    EXPECT_EQ(out.permissions.ownerId, in.permissions.ownerId);
    EXPECT_EQ(out.permissions.fileMode, in.permissions.fileMode);
    EXPECT_EQ(out.userInfo, in.userInfo);
    EXPECT_EQ(out.finderInfo, in.finderInfo);
}

TEST(HfsPlusCatalogRecords, FolderRecordDecodeRejectsShortData)
{
    std::array<std::uint8_t, fs::hfsplus::kCatalogFolderRecordSize> raw{};
    fs::hfsplus::CatalogFolderRecord out{};
    EXPECT_EQ(fs::hfsplus::Catalog::decodeFolderRecord(
                  raw.data(), fs::hfsplus::kCatalogFolderRecordSize - 1, out),
              fs::kFsErrCorrupt);
}

TEST(HfsPlusCatalogRecords, FileRecordIsTwoHundredFortyEightBytesWithBothForks)
{
    fs::hfsplus::CatalogFileRecord in{};
    in.fileId = 0x00001234;
    in.createDate = 0xC0000010;
    in.backupDate = 0xC0000014;
    in.permissions.fileMode = 0x81A4;  // -rw-r--r--
    in.textEncoding = 0;
    in.dataFork.logicalSize = 0x2000;
    in.dataFork.totalBlocks = 2;
    in.dataFork.clumpSize = fs::hfsplus::kDefaultBlockSize;
    in.dataFork.extents[0].startBlock = 200;
    in.dataFork.extents[0].blockCount = 2;
    in.resourceFork.logicalSize = 0x1000;
    in.resourceFork.totalBlocks = 1;
    in.resourceFork.extents[0].startBlock = 300;
    in.resourceFork.extents[0].blockCount = 1;

    std::array<std::uint8_t, 256> raw{};
    std::uint16_t len = 0;
    ASSERT_EQ(fs::hfsplus::Catalog::encodeFileRecord(in, raw.data(),
                                                     static_cast<std::uint16_t>(raw.size()), len),
              fs::kFsOk);
    EXPECT_EQ(len, fs::hfsplus::kCatalogFileRecordSize);

    EXPECT_EQ(static_cast<std::int16_t>(fs::hfsplus::loadBe16(raw.data() + 0)),
              fs::hfsplus::kCatalogFileRecord);
    EXPECT_EQ(fs::hfsplus::loadBe32(raw.data() + 8), 0x1234u);
    EXPECT_EQ(fs::hfsplus::loadBe16(raw.data() + 42), 0x81A4u);
    // dataFork at 88, resourceFork at 168.
    EXPECT_EQ(fs::hfsplus::loadBe64(raw.data() + 88), 0x2000u);
    EXPECT_EQ(fs::hfsplus::loadBe32(raw.data() + 88 + 16), 200u);
    EXPECT_EQ(fs::hfsplus::loadBe64(raw.data() + 168), 0x1000u);
    EXPECT_EQ(fs::hfsplus::loadBe32(raw.data() + 168 + 16), 300u);

    fs::hfsplus::CatalogFileRecord out{};
    ASSERT_EQ(fs::hfsplus::Catalog::decodeFileRecord(raw.data(), len, out), fs::kFsOk);
    EXPECT_EQ(out.fileId, in.fileId);
    EXPECT_EQ(out.dataFork.logicalSize, in.dataFork.logicalSize);
    EXPECT_EQ(out.dataFork.extents[0].startBlock, 200u);
    EXPECT_EQ(out.resourceFork.extents[0].startBlock, 300u);
    EXPECT_EQ(out.permissions.fileMode, in.permissions.fileMode);
}

TEST(HfsPlusCatalogRecords, ThreadRecordPutsParentIdAtOffsetFour)
{
    fs::hfsplus::CatalogThreadRecord in{};
    in.recordType = fs::hfsplus::kCatalogFileThreadRecord;
    in.parentId = 0x0A0B0C0D;
    in.nameLen = 3;
    in.nameBe[0] = 'a';
    in.nameBe[1] = 'b';
    in.nameBe[2] = 'c';

    std::array<std::uint8_t, fs::hfsplus::kCatalogRecordMax> raw{};
    std::uint16_t len = 0;
    ASSERT_EQ(fs::hfsplus::Catalog::encodeThreadRecord(in, raw.data(),
                                                       static_cast<std::uint16_t>(raw.size()), len),
              fs::kFsOk);
    EXPECT_EQ(len, fs::hfsplus::kCatalogThreadMinSize + 3 * 2);

    EXPECT_EQ(static_cast<std::int16_t>(fs::hfsplus::loadBe16(raw.data() + 0)),
              fs::hfsplus::kCatalogFileThreadRecord);
    EXPECT_EQ(fs::hfsplus::loadBe16(raw.data() + 2), 0u);  // reserved is u16, not u32
    EXPECT_EQ(fs::hfsplus::loadBe32(raw.data() + 4), 0x0A0B0C0Du);
    EXPECT_EQ(fs::hfsplus::loadBe16(raw.data() + 8), 3u);
    EXPECT_EQ(fs::hfsplus::loadBe16(raw.data() + 10), static_cast<std::uint16_t>('a'));
    EXPECT_EQ(fs::hfsplus::loadBe16(raw.data() + 14), static_cast<std::uint16_t>('c'));

    fs::hfsplus::CatalogThreadRecord out{};
    ASSERT_EQ(fs::hfsplus::Catalog::decodeThreadRecord(raw.data(), len, out), fs::kFsOk);
    EXPECT_EQ(out.recordType, in.recordType);
    EXPECT_EQ(out.parentId, in.parentId);
    EXPECT_EQ(out.nameLen, 3u);
    EXPECT_EQ(out.nameBe[2], static_cast<std::uint16_t>('c'));
}

TEST(HfsPlusCatalogRecords, MaximumLengthThreadRecordFits)
{
    fs::hfsplus::CatalogThreadRecord in{};
    in.parentId = 2;
    in.nameLen = fs::hfsplus::kMaxUtf16Name;
    for (std::uint16_t i = 0; i < in.nameLen; ++i)
    {
        in.nameBe[i] = static_cast<std::uint16_t>('A' + (i % 26));
    }

    std::array<std::uint8_t, fs::hfsplus::kCatalogRecordMax> raw{};
    std::uint16_t len = 0;
    ASSERT_EQ(fs::hfsplus::Catalog::encodeThreadRecord(in, raw.data(),
                                                       static_cast<std::uint16_t>(raw.size()), len),
              fs::kFsOk);
    EXPECT_EQ(len, fs::hfsplus::kCatalogRecordMax);

    fs::hfsplus::CatalogThreadRecord out{};
    ASSERT_EQ(fs::hfsplus::Catalog::decodeThreadRecord(raw.data(), len, out), fs::kFsOk);
    EXPECT_EQ(out.nameLen, fs::hfsplus::kMaxUtf16Name);
}

TEST(HfsPlusCatalogRecords, ThreadRecordDecodeRejectsTruncatedName)
{
    std::array<std::uint8_t, fs::hfsplus::kCatalogRecordMax> raw{};
    fs::hfsplus::storeBe16(raw.data() + 0,
                           static_cast<std::uint16_t>(fs::hfsplus::kCatalogFolderThreadRecord));
    fs::hfsplus::storeBe32(raw.data() + 4, 2);
    fs::hfsplus::storeBe16(raw.data() + 8, 8);  // claims 8 code units

    fs::hfsplus::CatalogThreadRecord out{};
    EXPECT_EQ(fs::hfsplus::Catalog::decodeThreadRecord(raw.data(), 12, out), fs::kFsErrCorrupt);
}

TEST(HfsPlusCatalogRecords, CatalogKeyIsParentIdThenUniStr255)
{
    const std::array<std::uint16_t, 2> name = {'h', 'i'};
    std::array<std::uint8_t, fs::hfsplus::kCatalogKeyMaxLength> key{};
    std::uint16_t len = 0;
    ASSERT_EQ(fs::hfsplus::Catalog::encodeCatalogKey(fs::hfsplus::kCnRootFolder, name.data(), 2,
                                                     key.data(),
                                                     static_cast<std::uint16_t>(key.size()), len),
              fs::kFsOk);

    // keyLength excludes the length field itself: 4 + 2 + 2*2.
    EXPECT_EQ(len, 10u);
    EXPECT_EQ(fs::hfsplus::loadBe32(key.data() + 0), fs::hfsplus::kCnRootFolder);
    EXPECT_EQ(fs::hfsplus::loadBe16(key.data() + 4), 2u);
    EXPECT_EQ(fs::hfsplus::loadBe16(key.data() + 6), static_cast<std::uint16_t>('h'));

    // A 255-character name is exactly the TN1150 maximum key length.
    std::array<std::uint16_t, fs::hfsplus::kMaxUtf16Name> longName{};
    ASSERT_EQ(fs::hfsplus::Catalog::encodeCatalogKey(2, longName.data(), fs::hfsplus::kMaxUtf16Name,
                                                     key.data(),
                                                     static_cast<std::uint16_t>(key.size()), len),
              fs::kFsOk);
    EXPECT_EQ(len, fs::hfsplus::kCatalogKeyMaxLength);
}

TEST(HfsPlusCatalog, EncodeCatalogKeyRejectsNameLenAboveMaximum)
{
    // A nameLen past kMaxUtf16Name (255) is never legitimate. Pre-fix, the
    // buffer-size guard computed `need` as a truncating uint16_t cast of
    // (4 + 2 + nameLen*2); nameLen=32768 wrapped that to 6, which let the
    // write loop below run 65536 bytes into a much smaller caller buffer.
    std::array<std::uint16_t, 4> nameBe = {1, 2, 3, 4};
    std::array<std::uint8_t, 512> key{};
    std::uint16_t len = 0xFFFF;
    EXPECT_EQ(fs::hfsplus::Catalog::encodeCatalogKey(2, nameBe.data(), 32768, key.data(),
                                                     static_cast<std::uint16_t>(key.size()), len),
              fs::kFsErrInvalid);
    EXPECT_EQ(len, 0xFFFF) << "outLen must be left untouched on rejection";

    EXPECT_EQ(fs::hfsplus::Catalog::encodeCatalogKey(2, nameBe.data(),
                                                     fs::hfsplus::kMaxUtf16Name + 1, key.data(),
                                                     static_cast<std::uint16_t>(key.size()), len),
              fs::kFsErrInvalid);
}

TEST_F(CatalogTest, Utf16EntryPointsRejectNameLenAboveMaximum)
{
    // P3-1: lookupUtf16/createFileRecordUtf16/createFolderRecordUtf16/
    // updateFileRecordUtf16 all delegate to encodeCatalogKey internally --
    // confirm the rejection actually propagates through each public entry
    // point, not just the lower-level encode function directly.
    std::array<std::uint16_t, 4> nameBe = {'x', 'y', 'z', 'w'};
    const std::uint16_t badLen = fs::hfsplus::kMaxUtf16Name + 1;

    fs::hfsplus::CatalogLookupResult lr{};
    EXPECT_EQ(m_vol.catalog().lookupUtf16(fs::hfsplus::kCnRootFolder, nameBe.data(), badLen, lr),
              fs::kFsErrInvalid);

    fs::hfsplus::CatalogFileRecord fileRec{};
    EXPECT_EQ(m_vol.catalog().createFileRecordUtf16(fs::hfsplus::kCnRootFolder, nameBe.data(),
                                                    badLen, fileRec),
              fs::kFsErrInvalid);

    fs::hfsplus::CatalogFolderRecord folderRec{};
    EXPECT_EQ(m_vol.catalog().createFolderRecordUtf16(fs::hfsplus::kCnRootFolder, nameBe.data(),
                                                      badLen, folderRec),
              fs::kFsErrInvalid);

    EXPECT_EQ(m_vol.catalog().updateFileRecordUtf16(fs::hfsplus::kCnRootFolder, nameBe.data(),
                                                    badLen, fileRec),
              fs::kFsErrInvalid);
}

TEST_F(CatalogTest, CreateLeavesNoOrphanedRecordOnDiskFull)
{
    // P3-1: insertEntry() documents "both go in or neither does" for the
    // primary+thread record pair (Catalog.h). No test previously forced a
    // real mid-operation failure to confirm that invariant. mkdir() (no
    // data-fork allocation at all) exhausts catalog/allocation capacity
    // directly rather than data blocks, so the failure genuinely lands
    // inside catalog record insertion.
    std::int32_t lastRc = fs::kFsOk;
    std::uint32_t i = 0;
    char path[32];
    for (; i < 100000; ++i)
    {
        std::snprintf(path, sizeof(path), "/d%06u", i);
        lastRc = m_vol.mkdir(path);
        if (lastRc != fs::kFsOk)
        {
            break;
        }
    }
    ASSERT_LT(lastRc, 0) << "test volume did not actually exhaust -- widen the loop";

    // The failed entry must leave no trace: neither a dangling primary
    // record findable by name, nor an orphaned thread record findable by
    // CNID (which would exist if the primary rolled back but the thread
    // insert that preceded/followed it did not, or vice versa).
    fs::FileStat st{};
    EXPECT_EQ(m_vol.stat(path, st), fs::kFsErrNotFound)
        << "a failed create must leave no partial catalog state behind";
}
