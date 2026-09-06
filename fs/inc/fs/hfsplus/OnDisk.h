#pragma once

// HFS+ on-disk constants and packed layout helpers (TN1150 / hfs_format.h).
// Host-endian structs are filled via Endian load/store -- no packed ABI reliance.

#include "fs/hfsplus/Endian.h"

#include <array>
#include <cstdint>
#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        static constexpr std::uint16_t kSigHfsPlus = 0x482Bu;  // 'H+'
        static constexpr std::uint16_t kSigHfsX = 0x4858u;     // 'HX'
        static constexpr std::uint16_t kVersionHfsPlus = 4;
        static constexpr std::uint16_t kVersionHfsX = 5;
        static constexpr std::uint32_t kMountVersionHfsJ = 0x4846534Au;     // 'HFSJ'
        static constexpr std::uint32_t kMountVersionHfsPlus = 0x31302E30u;  // '10.0'

        static constexpr std::uint32_t kVolumeHeaderOffset = 1024;
        static constexpr std::uint32_t kVolumeHeaderSize = 512;
        // Bytes from the end of the volume to the start of the alternate header.
        static constexpr std::uint32_t kAlternateVolumeHeaderOffset = 1024;
        static constexpr std::uint32_t kDefaultBlockSize = 4096;
        static constexpr std::uint32_t kCatalogNodeSize = 4096;
        // macOS often uses 8192-byte catalog nodes on multi-GiB volumes.
        static constexpr std::uint32_t kMaxNodeSize = 8192;
        static constexpr std::uint32_t kMaxAllocationBlockSize = 8192;
        static constexpr std::uint32_t kJournalStagingSize = 8192;
        static constexpr std::uint32_t kMaxUtf16Name = 255;
        static constexpr std::uint32_t kMaxUtf8Path = 255;

        static constexpr std::uint32_t kCnRootParent = 1;
        static constexpr std::uint32_t kCnRootFolder = 2;
        static constexpr std::uint32_t kCnExtentsFile = 3;
        static constexpr std::uint32_t kCnCatalogFile = 4;
        static constexpr std::uint32_t kCnBadBlockFile = 5;
        static constexpr std::uint32_t kCnAllocationFile = 6;
        static constexpr std::uint32_t kCnStartupFile = 7;
        static constexpr std::uint32_t kCnAttributesFile = 8;
        static constexpr std::uint32_t kCnRepairCatalog = 14;
        static constexpr std::uint32_t kCnBogusExtent = 15;
        static constexpr std::uint32_t kCnFirstUser = 16;

        // HFSPlusVolumeHeader.attributes bits (TN1150 / hfs_format.h).
        static constexpr std::uint32_t kAttrUnmounted = 1u << 8;
        static constexpr std::uint32_t kAttrSparedBlocks = 1u << 9;
        static constexpr std::uint32_t kAttrNoCacheRequired = 1u << 10;
        static constexpr std::uint32_t kAttrBootVolumeInconsistent = 1u << 11;
        static constexpr std::uint32_t kAttrCatalogNodeIdsReused = 1u << 12;
        static constexpr std::uint32_t kAttrJournaled = 1u << 13;
        static constexpr std::uint32_t kAttrSoftwareLock = 1u << 15;

        static constexpr std::uint8_t kNodeLeaf = 0xFF;
        static constexpr std::uint8_t kNodeIndex = 0x00;
        static constexpr std::uint8_t kNodeHeader = 0x01;
        static constexpr std::uint8_t kNodeMap = 0x02;

        // BTHeaderRec.attributes bits (TN1150).
        static constexpr std::uint32_t kBtBadCloseMask = 0x00000001;
        static constexpr std::uint32_t kBtBigKeysMask = 0x00000002;
        static constexpr std::uint32_t kBtVariableIndexKeysMask = 0x00000004;

        // BTHeaderRec.btreeType values.
        static constexpr std::uint8_t kBtreeTypeHfs = 0;

        static constexpr std::int16_t kCatalogFolderRecord = 1;
        static constexpr std::int16_t kCatalogFileRecord = 2;
        static constexpr std::int16_t kCatalogFolderThreadRecord = 3;
        static constexpr std::int16_t kCatalogFileThreadRecord = 4;
        // Retained spelling for folder threads; file threads use type 4.
        static constexpr std::int16_t kCatalogThreadRecord = kCatalogFolderThreadRecord;

        // HFSPlusCatalogFolder/File.flags bits.
        static constexpr std::uint16_t kCatalogFileLockedMask = 0x0001;
        static constexpr std::uint16_t kCatalogThreadExistsMask = 0x0002;

        // TN1150 fixed record and key sizes. These are the sizes macOS expects; a
        // shorter folder/file record makes the volume unreadable on a Mac.
        static constexpr std::uint32_t kForkDataSize = 80;
        static constexpr std::uint32_t kBsdInfoSize = 16;
        static constexpr std::uint32_t kFinderInfoSize = 16;
        static constexpr std::uint16_t kCatalogFolderRecordSize = 88;
        static constexpr std::uint16_t kCatalogFileRecordSize = 248;
        static constexpr std::uint16_t kCatalogThreadMinSize = 10;
        static constexpr std::uint16_t kCatalogKeyMaxLength = 516;
        static constexpr std::uint16_t kExtentKeyMaxLength = 10;
        // Largest catalog record: a thread with a 255-character name.
        static constexpr std::uint32_t kCatalogRecordMax = 520;

        static constexpr std::uint32_t kHfsPlusHashKey = 0x000000CF;  // case-folding
        static constexpr std::uint32_t kHfsPlusBinaryKey = 0x000000BC;

        // Catalog record textEncoding hint (Carbon TextEncoding).
        // HFS+ names are Unicode; MacRoman (0) is the wrong hint for NFD UTF-16.
        static constexpr std::uint32_t kTextEncodingMacUnicode = 0x7Eu;

        // Apple JournalInfoBlock (hfs_format.h): flags, device_signature[8],
        // offset at 0x24, size at 0x2C.
        static constexpr std::uint32_t kJibFlagsOffset = 0;
        static constexpr std::uint32_t kJibOffsetOffset = 0x24;
        static constexpr std::uint32_t kJibSizeOffset = 0x2C;
        static constexpr std::uint32_t kJiJournalInFsMask = 0x00000001;
        static constexpr std::uint32_t kJiJournalNeedInitMask = 0x00000004;

        // Apple journal_header (vfs_journal.h): magic, endian, start, end, size.
        static constexpr std::uint32_t kAppleJournalMagic = 0x4A4E4C78u;  // 'JNLx'
        static constexpr std::uint32_t kAppleJournalEndian = 0x12345678u;
        static constexpr std::uint32_t kAppleJnlStartOffset = 8;
        static constexpr std::uint32_t kAppleJnlEndOffset = 16;

        struct Extent
        {
            std::uint32_t startBlock = 0;
            std::uint32_t blockCount = 0;
        };

        struct ForkData
        {
            std::uint64_t logicalSize = 0;
            std::uint32_t clumpSize = 0;
            std::uint32_t totalBlocks = 0;
            std::array<Extent, 8> extents{};
        };

        // HFSPlusBSDInfo (16 bytes). A zero fileMode tells macOS the volume carries
        // no POSIX permissions, so mount-time uid/gid/mode defaults apply.
        struct BsdInfo
        {
            std::uint32_t ownerId = 0;
            std::uint32_t groupId = 0;
            std::uint8_t adminFlags = 0;
            std::uint8_t ownerFlags = 0;
            std::uint16_t fileMode = 0;
            std::uint32_t special = 0;  // iNodeNum / linkCount / rawDevice union
        };

        // FndrDirInfo / FndrFileInfo / FndrOpaqueInfo are opaque to ms-os; they are
        // carried through verbatim so Finder metadata survives a round trip.
        using FinderInfo = std::array<std::uint8_t, kFinderInfoSize>;

        struct VolumeHeader
        {
            std::uint16_t signature = 0;
            std::uint16_t version = 0;
            std::uint32_t attributes = 0;
            std::uint32_t lastMountedVersion = 0;
            std::uint32_t journalInfoBlock = 0;
            std::uint32_t createDate = 0;
            std::uint32_t modifyDate = 0;
            std::uint32_t backupDate = 0;
            std::uint32_t checkedDate = 0;
            std::uint32_t fileCount = 0;
            std::uint32_t folderCount = 0;
            std::uint32_t blockSize = kDefaultBlockSize;
            std::uint32_t totalBlocks = 0;
            std::uint32_t freeBlocks = 0;
            std::uint32_t nextAllocation = 1;
            std::uint32_t rsrcClumpSize = kDefaultBlockSize;
            std::uint32_t dataClumpSize = kDefaultBlockSize;
            std::uint32_t nextCatalogId = kCnFirstUser;
            std::uint32_t writeCount = 0;
            std::uint64_t encodingsBitmap = 1;  // MacRoman bit
            std::array<std::uint32_t, 8> finderInfo{};
            ForkData allocationFile{};
            ForkData extentsFile{};
            ForkData catalogFile{};
            ForkData attributesFile{};
            ForkData startupFile{};
        };

        inline void readExtent(const std::uint8_t *p, Extent &e)
        {
            e.startBlock = loadBe32(p);
            e.blockCount = loadBe32(p + 4);
        }

        inline void writeExtent(std::uint8_t *p, const Extent &e)
        {
            storeBe32(p, e.startBlock);
            storeBe32(p + 4, e.blockCount);
        }

        inline void readBsdInfo(const std::uint8_t *p, BsdInfo &b)
        {
            b.ownerId = loadBe32(p + 0);
            b.groupId = loadBe32(p + 4);
            b.adminFlags = p[8];
            b.ownerFlags = p[9];
            b.fileMode = loadBe16(p + 10);
            b.special = loadBe32(p + 12);
        }

        inline void writeBsdInfo(std::uint8_t *p, const BsdInfo &b)
        {
            storeBe32(p + 0, b.ownerId);
            storeBe32(p + 4, b.groupId);
            p[8] = b.adminFlags;
            p[9] = b.ownerFlags;
            storeBe16(p + 10, b.fileMode);
            storeBe32(p + 12, b.special);
        }

        inline void readForkData(const std::uint8_t *p, ForkData &f)
        {
            f.logicalSize = loadBe64(p);
            f.clumpSize = loadBe32(p + 8);
            f.totalBlocks = loadBe32(p + 12);
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                readExtent(p + 16 + i * 8, f.extents[i]);
            }
        }

        inline void writeForkData(std::uint8_t *p, const ForkData &f)
        {
            storeBe64(p, f.logicalSize);
            storeBe32(p + 8, f.clumpSize);
            storeBe32(p + 12, f.totalBlocks);
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                writeExtent(p + 16 + i * 8, f.extents[i]);
            }
        }

        // Decode 512-byte volume header image into host VolumeHeader.
        inline bool decodeVolumeHeader(const std::uint8_t *raw, VolumeHeader &vh)
        {
            vh.signature = loadBe16(raw + 0);
            vh.version = loadBe16(raw + 2);
            if (vh.signature != kSigHfsPlus && vh.signature != kSigHfsX)
            {
                return false;
            }
            vh.attributes = loadBe32(raw + 4);
            vh.lastMountedVersion = loadBe32(raw + 8);
            vh.journalInfoBlock = loadBe32(raw + 12);
            vh.createDate = loadBe32(raw + 16);
            vh.modifyDate = loadBe32(raw + 20);
            vh.backupDate = loadBe32(raw + 24);
            vh.checkedDate = loadBe32(raw + 28);
            vh.fileCount = loadBe32(raw + 32);
            vh.folderCount = loadBe32(raw + 36);
            vh.blockSize = loadBe32(raw + 40);
            vh.totalBlocks = loadBe32(raw + 44);
            vh.freeBlocks = loadBe32(raw + 48);
            vh.nextAllocation = loadBe32(raw + 52);
            vh.rsrcClumpSize = loadBe32(raw + 56);
            vh.dataClumpSize = loadBe32(raw + 60);
            vh.nextCatalogId = loadBe32(raw + 64);
            vh.writeCount = loadBe32(raw + 68);
            vh.encodingsBitmap = loadBe64(raw + 72);
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                vh.finderInfo[i] = loadBe32(raw + 80 + i * 4);
            }
            readForkData(raw + 112, vh.allocationFile);
            readForkData(raw + 192, vh.extentsFile);
            readForkData(raw + 272, vh.catalogFile);
            readForkData(raw + 352, vh.attributesFile);
            readForkData(raw + 432, vh.startupFile);
            return vh.blockSize >= 512 && (vh.blockSize & (vh.blockSize - 1)) == 0;
        }

        inline void encodeVolumeHeader(std::uint8_t *raw, const VolumeHeader &vh)
        {
            std::memset(raw, 0, kVolumeHeaderSize);
            storeBe16(raw + 0, vh.signature);
            storeBe16(raw + 2, vh.version);
            storeBe32(raw + 4, vh.attributes);
            storeBe32(raw + 8, vh.lastMountedVersion);
            storeBe32(raw + 12, vh.journalInfoBlock);
            storeBe32(raw + 16, vh.createDate);
            storeBe32(raw + 20, vh.modifyDate);
            storeBe32(raw + 24, vh.backupDate);
            storeBe32(raw + 28, vh.checkedDate);
            storeBe32(raw + 32, vh.fileCount);
            storeBe32(raw + 36, vh.folderCount);
            storeBe32(raw + 40, vh.blockSize);
            storeBe32(raw + 44, vh.totalBlocks);
            storeBe32(raw + 48, vh.freeBlocks);
            storeBe32(raw + 52, vh.nextAllocation);
            storeBe32(raw + 56, vh.rsrcClumpSize);
            storeBe32(raw + 60, vh.dataClumpSize);
            storeBe32(raw + 64, vh.nextCatalogId);
            storeBe32(raw + 68, vh.writeCount);
            storeBe64(raw + 72, vh.encodingsBitmap);
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                storeBe32(raw + 80 + i * 4, vh.finderInfo[i]);
            }
            writeForkData(raw + 112, vh.allocationFile);
            writeForkData(raw + 192, vh.extentsFile);
            writeForkData(raw + 272, vh.catalogFile);
            writeForkData(raw + 352, vh.attributesFile);
            writeForkData(raw + 432, vh.startupFile);
        }

    }  // namespace hfsplus
}  // namespace fs
