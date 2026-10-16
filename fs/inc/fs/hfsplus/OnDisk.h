#pragma once

// HFS+ on-disk constants and packed layout helpers (TN1150 / hfs_format.h).
// Host-endian structs are filled via Endian load/store -- no packed ABI reliance.

#include "fs/Types.h"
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
        static constexpr std::uint16_t kSigHfsMdb = 0x4244u;   // 'BD' classic HFS MDB
        static constexpr std::uint16_t kVersionHfsPlus = 4;
        static constexpr std::uint16_t kVersionHfsX = 5;
        static constexpr std::uint32_t kMountVersionHfsJ = 0x4846534Au;     // 'HFSJ'
        static constexpr std::uint32_t kMountVersionHfsPlus = 0x31302E30u;  // '10.0'

        // Classic HFS Master Directory Block (wrapper) field offsets.
        static constexpr std::uint32_t kMdbSigOffset = 0;
        static constexpr std::uint32_t kMdbAlBlkSizOffset = 0x14;
        static constexpr std::uint32_t kMdbAlBlStOffset = 0x1C;
        static constexpr std::uint32_t kMdbEmbedSigOffset = 0x7C;
        static constexpr std::uint32_t kMdbEmbedExtentOffset = 0x7E;

        // VH finderInfo slots used by Mac OS X for hot-file recording times (Mac epoch).
        static constexpr std::uint32_t kFinderInfoHotFileStart = 5;
        static constexpr std::uint32_t kFinderInfoHotFileEnd = 6;

        // Hot Files B-tree (TN1150 / Apple hfs_hotfiles.h).
        static constexpr const char *kHotFilesFileName = ".hotfiles.btree";
        static constexpr std::uint32_t kHotFileLookupTag = 0xFFFFFFFFu;
        static constexpr std::uint32_t kHotFileMinTemperature = 24;
        static constexpr std::uint32_t kHotFileDefaultDuration = 3600u * 60u;  // 60 hours
        static constexpr std::uint32_t kHotFileDefaultThreshold = 24;
        static constexpr std::uint32_t kHotFileDefaultMaxFileCount = 1000;
        // HotFileKey after B-tree keyLength: forkType(1)+pad(1)+temperature(4)+fileID(4).
        static constexpr std::uint16_t kHotFileKeyLength = 10;
        // HotFilesInfo in header user-data record (big-endian fields).
        static constexpr std::uint32_t kHotFilesInfoSize = 32;

        struct HotFilesInfo
        {
            std::uint32_t magic = 0;       // 'HOTF' / 0x484F5446 when stamped
            std::uint32_t version = 1;
            std::uint32_t duration = 0;    // sample period (seconds)
            std::uint32_t timebase = 0;    // recording start (Mac epoch)
            std::uint32_t timeleft = 0;    // remaining in period
            std::uint32_t threshold = 0;   // admission temperature
            std::uint32_t maxFileCount = 0;
            std::uint32_t reserved = 0;
        };

        static constexpr std::uint32_t kHotFilesInfoMagic = 0x484F5446u;  // 'HOTF'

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

        // HFSPlusCatalogFolder/File.flags bits (Apple hfs_format.h).
        static constexpr std::uint16_t kCatalogFileLockedMask = 0x0001;
        static constexpr std::uint16_t kCatalogThreadExistsMask = 0x0002;
        static constexpr std::uint16_t kCatalogHasAttributesMask = 0x0004;
        static constexpr std::uint16_t kCatalogHasSecurityMask = 0x0008;
        static constexpr std::uint16_t kCatalogHasFolderCountMask = 0x0010;
        static constexpr std::uint16_t kCatalogHasLinkChainMask = 0x0020;
        static constexpr std::uint16_t kCatalogHasChildLinkMask = 0x0040;
        static constexpr std::uint16_t kCatalogHasDateAddedMask = 0x0080;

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

        // Attributes B-tree (TN1150 / hfs_format.h HFSPlusAttr*).
        static constexpr std::uint32_t kAttrRecInlineData = 0x10;
        static constexpr std::uint32_t kAttrRecForkData = 0x20;
        static constexpr std::uint32_t kAttrRecExtents = 0x30;
        static constexpr std::uint16_t kMaxAttrNameLen = 127;
        // Key bytes after the B-tree keyLength field: pad(2)+fileID(4)+startBlock(4)+
        // attrNameLen(2)+name(2*N). Empty name => 12; max name => 266.
        static constexpr std::uint16_t kAttrKeyMinLength = 12;
        static constexpr std::uint16_t kAttrKeyMaxLength =
            static_cast<std::uint16_t>(kAttrKeyMinLength + kMaxAttrNameLen * 2);
        // HFSPlusAttrData header: recordType + reserved[2] + attrSize.
        static constexpr std::uint16_t kAttrInlineHeaderSize = 16;
        // Inline attr payload cap: fits in a 4 KiB attributes leaf with a max-length
        // key and AttrData header (TN1150 inline records; fork-data still available
        // for larger values via encodeForkDataRecord).
        static constexpr std::uint16_t kAttrInlineMaxSize = 2048;
        static constexpr std::uint16_t kAttrInlineRecordMax =
            static_cast<std::uint16_t>(kAttrInlineHeaderSize + kAttrInlineMaxSize);
        // Large xattrs use AttrForkData (+ AttrExtents when >8 extent descriptors).
        static constexpr std::uint32_t kAttrForkDataMaxSize = 65536u;
        // HFSPlusAttrForkData: recordType + reserved + ForkData.
        static constexpr std::uint16_t kAttrForkDataRecordSize =
            static_cast<std::uint16_t>(4 + 4 + kForkDataSize);
        // HFSPlusAttrExtents: recordType + reserved + 8 extents.
        static constexpr std::uint16_t kAttrExtentsRecordSize = 4 + 4 + 64;

        static constexpr std::uint32_t kHfsPlusHashKey = 0x000000CF;  // case-folding
        static constexpr std::uint32_t kHfsPlusBinaryKey = 0x000000BC;

        // Catalog record textEncoding hint (Carbon TextEncoding).
        // HFS+ names are Unicode; MacRoman (0) is the wrong hint for NFD UTF-16.
        static constexpr std::uint32_t kTextEncodingMacUnicode = 0x7Eu;

        // TN1150 hard-link / symlink Finder type+creator (FileInfo in userInfo).
        static constexpr std::uint32_t kHardLinkFileType = 0x686C6E6Bu;  // 'hlnk'
        static constexpr std::uint32_t kHfsPlusCreator = 0x6866732Bu;    // 'hfs+'
        static constexpr std::uint32_t kSymLinkFileType = 0x736C6E6Bu;   // 'slnk'
        static constexpr std::uint32_t kSymLinkCreator = 0x72686170u;    // 'rhap'
        static constexpr std::uint16_t kFinderHasBeenInited = 0x0100;
        static constexpr std::uint16_t kFinderIsInvisible = 0x4000;
        static constexpr std::uint16_t kFinderNameLocked = 0x1000;
        // Private metadata folder: four U+0000 + "HFS+ Private Data" (21 units).
        static constexpr std::uint16_t kPrivateDataNameLen = 21;
        static constexpr const char *kFirstLinkXattrName = "com.apple.system.hfs.firstlink";
        static constexpr std::uint32_t kMinLinkReference = 100;

        // Apple JournalInfoBlock (hfs_format.h): flags, device_signature[8],
        // offset at 0x24, size at 0x2C.
        static constexpr std::uint32_t kJibFlagsOffset = 0;
        static constexpr std::uint32_t kJibOffsetOffset = 0x24;
        static constexpr std::uint32_t kJibSizeOffset = 0x2C;
        static constexpr std::uint32_t kJiJournalInFsMask = 0x00000001;
        static constexpr std::uint32_t kJiJournalNeedInitMask = 0x00000004;

        // Apple journal_header (vfs_journal.h / TN1150): magic, endian, start, end,
        // size, blhdr_size, checksum, jhdr_size. Written in host endian of the
        // creator; ms-os writes big-endian.
        static constexpr std::uint32_t kAppleJournalMagic = 0x4A4E4C78u;  // 'JNLx'
        static constexpr std::uint32_t kAppleJournalEndian = 0x12345678u;
        static constexpr std::uint32_t kAppleJnlStartOffset = 8;
        static constexpr std::uint32_t kAppleJnlEndOffset = 16;
        static constexpr std::uint32_t kAppleJnlSizeOffset = 24;
        static constexpr std::uint32_t kAppleJnlBlhdrSizeOffset = 32;
        static constexpr std::uint32_t kAppleJnlChecksumOffset = 36;
        static constexpr std::uint32_t kAppleJnlJhdrSizeOffset = 40;
        // Default sizes for our Apple journal stub (sector-sized header; 1 KiB
        // block-list header holds dummy + up to 63 block_info entries).
        static constexpr std::uint32_t kAppleJnlHdrSize = kSectorSize;
        static constexpr std::uint32_t kAppleBlhdrSize = 1024;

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

        inline BsdInfo defaultFileBsdInfo()
        {
            BsdInfo b{};
            b.ownerId = 0;
            b.groupId = 0;
            b.fileMode = static_cast<std::uint16_t>(kSIfReg | 0644);
            return b;
        }

        inline BsdInfo defaultDirBsdInfo()
        {
            BsdInfo b{};
            b.ownerId = 0;
            b.groupId = 0;
            b.fileMode = static_cast<std::uint16_t>(kSIfDir | 0755);
            return b;
        }

        inline BsdInfo defaultSymlinkBsdInfo()
        {
            BsdInfo b{};
            b.ownerId = 0;
            b.groupId = 0;
            b.fileMode = static_cast<std::uint16_t>(kSIfLnk | 0777);
            return b;
        }

        inline void setFinderFileTypeCreator(FinderInfo &info, std::uint32_t type,
                                             std::uint32_t creator)
        {
            storeBe32(info.data() + 0, type);
            storeBe32(info.data() + 4, creator);
        }

        inline std::uint32_t finderFileType(const FinderInfo &info)
        {
            return loadBe32(info.data() + 0);
        }

        inline std::uint32_t finderFileCreator(const FinderInfo &info)
        {
            return loadBe32(info.data() + 4);
        }

        inline void setFinderFlags(FinderInfo &info, std::uint16_t flags)
        {
            storeBe16(info.data() + 8, flags);
        }

        inline void fillPrivateDataFolderName(std::uint16_t *out, std::uint16_t outMax,
                                              std::uint16_t &outLen)
        {
            static constexpr char kTail[] = "HFS+ Private Data";
            outLen = 0;
            if (out == nullptr || outMax < kPrivateDataNameLen)
            {
                return;
            }
            out[0] = 0;
            out[1] = 0;
            out[2] = 0;
            out[3] = 0;
            for (std::uint16_t i = 0; kTail[i] != '\0'; ++i)
            {
                out[static_cast<std::uint16_t>(4 + i)] =
                    static_cast<std::uint16_t>(static_cast<unsigned char>(kTail[i]));
            }
            outLen = kPrivateDataNameLen;
        }

        [[nodiscard]] inline bool isHardLinkFile(const FinderInfo &userInfo)
        {
            return finderFileType(userInfo) == kHardLinkFileType &&
                   finderFileCreator(userInfo) == kHfsPlusCreator;
        }

        [[nodiscard]] inline bool isSymLinkMode(std::uint16_t fileMode)
        {
            return (fileMode & kSIfmt) == kSIfLnk;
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
        [[nodiscard]] inline bool decodeVolumeHeader(const std::uint8_t *raw, VolumeHeader &vh)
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
            // P2-7: validate the full contract (power-of-two, >= 512, AND
            // <= kMaxAllocationBlockSize) here in the single foundational
            // decode routine, rather than relying on every caller to
            // separately re-check the upper bound afterward.
            return vh.blockSize >= 512 && vh.blockSize <= kMaxAllocationBlockSize &&
                   (vh.blockSize & (vh.blockSize - 1)) == 0;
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
