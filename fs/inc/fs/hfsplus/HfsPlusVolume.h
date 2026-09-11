#pragma once

// HFS+ volume facade: format, mount, file CRUD via VolumeOps adapter.
// All state in static arrays; no heap.

#include "fs/Types.h"
#include "fs/hfsplus/Allocation.h"
#include "fs/hfsplus/Attributes.h"
#include "fs/hfsplus/BTree.h"
#include "fs/hfsplus/BlockIo.h"
#include "fs/hfsplus/Catalog.h"
#include "fs/hfsplus/Decmpfs.h"
#include "fs/hfsplus/Extents.h"
#include "fs/hfsplus/Journal.h"
#include "fs/hfsplus/OnDisk.h"

#include <array>
#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        static constexpr std::uint32_t kMinVolumeBytes = 768 * 1024;
        static constexpr std::uint32_t kFormatCatalogNodes = 128;
        static constexpr std::uint32_t kFormatExtentsNodes = 16;
        static constexpr std::uint32_t kFormatAttributesNodes = 16;
        // Sized so kMaxJournalEntries (Journal.h) data blocks plus the Apple
        // jhdr+blhdr overhead fit inside this many reserved 4 KiB blocks. A
        // transaction bootstrapping the attributes B-tree for the very first
        // xattr on a volume (e.g. the first hard link ever created) can log
        // up to 32 blocks; keep headroom above that.
        static constexpr std::uint32_t kFormatJournalBlocks = 40;
        static constexpr std::uint32_t kFormatHotFilesNodes = 2;

        // macOS shows this in Finder and it is the nodeName of the root catalog
        // record; TN1150 requires a non-empty root name.
        static constexpr const char *kDefaultVolumeName = "Elysium";

        struct OpenSlot
        {
            bool inUse = false;
            std::uint32_t cnid = 0;
            std::uint32_t parentCnid = 0;
            std::array<char, kMaxPathLen> name{};
            // Selected fork for read/write/seek/trunc; companion is the other.
            ForkData fork{};
            ForkData companionFork{};
            bool resourceFork = false;
            bool hardLink = false;
            // When hardLink, forks live on the indirect node under dataParent/dataName.
            std::uint32_t dataParentCnid = 0;
            std::array<char, kMaxPathLen> dataName{};
            std::uint64_t position = 0;
            std::uint32_t flags = 0;
            bool dirty = false;
            // Set when any successful read occurs; close may refresh accessDate.
            bool accessed = false;
            // When true, data-fork reads come from m_decmpfsCache (shared volume buffer).
            bool compressed = false;
            std::uint32_t compressedSize = 0;
        };

        struct DirSlot
        {
            bool inUse = false;
            CatalogDirCursor cursor{};
        };

        class HfsPlusVolume
        {
        public:
            [[nodiscard]] std::int32_t bind(BlockDevice *dev);
            // caseSensitive=true formats HFSX (HX / binary keyCompareType).
            // journaled=true (default) writes Apple JournalInfoBlock + empty JNLx.
            // embedByteOffset>0 places the HFS+ volume after a classic HFS wrapper MDB.
            [[nodiscard]] std::int32_t format(bool caseSensitive = false, bool journaled = true,
                                              std::uint64_t embedByteOffset = 0);
            // Format with a classic HFS wrapper (MDB at byte 1024, HFS+ at 4096).
            [[nodiscard]] std::int32_t formatWrapped(bool caseSensitive = false,
                                                     bool journaled = true);
            [[nodiscard]] std::int32_t mount();
            [[nodiscard]] std::int32_t unmount();

            [[nodiscard]] std::int32_t open(const char *path, std::uint32_t flags);
            [[nodiscard]] std::int32_t close(std::int32_t handle);
            [[nodiscard]] std::int32_t read(std::int32_t handle, std::uint8_t *buf,
                                            std::uint32_t count);
            [[nodiscard]] std::int32_t write(std::int32_t handle, const std::uint8_t *buf,
                                             std::uint32_t count);
            [[nodiscard]] std::int32_t seek(std::int32_t handle, std::int32_t offset,
                                            std::uint32_t whence);
            [[nodiscard]] std::int32_t stat(const char *path, FileStat &out);
            [[nodiscard]] std::int32_t mkdir(const char *path);
            [[nodiscard]] std::int32_t remove(const char *path);
            [[nodiscard]] std::int32_t rename(const char *oldPath, const char *newPath);
            [[nodiscard]] std::int32_t freeSpace(std::uint32_t &freeBytes);

            [[nodiscard]] std::int32_t opendir(const char *path);
            [[nodiscard]] std::int32_t readdir(std::int32_t dirHandle, DirEnt &out);
            [[nodiscard]] std::int32_t closedir(std::int32_t dirHandle);

            // Extended attributes (Attributes File). Size-query: bufSize==0.
            // listxattr/getxattr return byte count (>=0) or negative error.
            [[nodiscard]] std::int32_t listxattr(const char *path, char *buf,
                                                 std::uint32_t bufSize);
            [[nodiscard]] std::int32_t getxattr(const char *path, const char *name,
                                                std::uint8_t *buf, std::uint32_t bufSize);
            [[nodiscard]] std::int32_t setxattr(const char *path, const char *name,
                                                const std::uint8_t *buf, std::uint32_t bufSize);
            [[nodiscard]] std::int32_t removexattr(const char *path, const char *name);

            // ACL blob stored as com.apple.system.Security (opaque round-trip).
            [[nodiscard]] std::int32_t setAclBlob(const char *path, const std::uint8_t *buf,
                                                  std::uint32_t bufSize);
            [[nodiscard]] std::int32_t getAclBlob(const char *path, std::uint8_t *buf,
                                                  std::uint32_t bufSize);

            // Symlink: target UTF-8 in data fork; open follows one absolute same-volume hop.
            [[nodiscard]] std::int32_t symlink(const char *target, const char *linkPath);
            // Returns bytes written (excl. NUL) or needed size when bufSize==0.
            [[nodiscard]] std::int32_t readlink(const char *path, char *buf, std::uint32_t bufSize);
            [[nodiscard]] std::int32_t link(const char *existingPath, const char *newPath);
            [[nodiscard]] std::int32_t chmod(const char *path, std::uint16_t mode);
            [[nodiscard]] std::int32_t chown(const char *path, std::uint32_t uid,
                                             std::uint32_t gid);

            // Mark an allocation block as bad (TN1150 bad-block file / CNID 5).
            // Sets kAttrSparedBlocks, allocates the ABN, and records an overflow extent.
            [[nodiscard]] std::int32_t spareBlock(std::uint32_t abn);

            // TN1150 consistency checks (see Fsck.cpp). Returns kFsOk when clean.
            [[nodiscard]] std::int32_t check(std::uint32_t &errorCount);

            // Volume name as stored in the root catalog thread record.
            [[nodiscard]] std::int32_t volumeName(char *out, std::uint32_t outMax);

            [[nodiscard]] bool isReadOnly() const
            {
                return m_readOnly;
            }

            // First ABN past format-time metadata forks (allocation/catalog/etc.).
            std::uint32_t firstUserAbn() const;

            // End of the reserved metadata zone (nextAllocation hint for user data).
            std::uint32_t metadataZoneEnd() const
            {
                return m_metadataZoneEnd;
            }

            Journal &journal()
            {
                return m_journal;
            }

            Catalog &catalog()
            {
                return m_catalog;
            }

            AllocationBitmap &allocation()
            {
                return m_alloc;
            }

            ExtentMap &extentMap()
            {
                return m_extentMap;
            }

            BTree &extentsTree()
            {
                return m_extentsTree;
            }

            Attributes &attributes()
            {
                return m_attributes;
            }

            // TN1150 Hot Files: record a file access (thread + temperature keys).
            [[nodiscard]] std::int32_t recordHotFileAccess(std::uint32_t cnid,
                                                           std::uint8_t forkType);

            BTree &attributesTree()
            {
                return m_attributesTree;
            }

            [[nodiscard]] bool isMounted() const
            {
                return m_mounted;
            }

            BlockIo &blockIo()
            {
                return m_io;
            }

            VolumeHeader &volumeHeader()
            {
                return m_vh;
            }

        private:
            [[nodiscard]] std::int32_t readVolumeHeader();
            [[nodiscard]] std::int32_t writeVolumeHeader();
            [[nodiscard]] std::int32_t writeAlternateVolumeHeader();
            [[nodiscard]] std::int32_t initModules();
            [[nodiscard]] std::int32_t bindJournal();
            [[nodiscard]] std::int32_t setCleanFlag(bool clean);
            [[nodiscard]] std::int32_t detectAndUnwrapHfsWrapper();
            [[nodiscard]] std::int32_t allocateCatalogId(std::uint32_t &outId);
            [[nodiscard]] std::int32_t allocateBlocks(std::uint32_t count, std::uint32_t hint,
                                                      std::uint32_t &start);
            void refreshMetadataZoneEnd();
            [[nodiscard]] std::int32_t freeInlineForkExtents(const ForkData &fork);
            [[nodiscard]] std::int32_t freeForkExtents(std::uint32_t cnid, std::uint8_t forkType,
                                                       const ForkData &fork);
            [[nodiscard]] std::int32_t growFork(ForkData &fork, std::uint32_t cnid,
                                                std::uint8_t forkType,
                                                std::uint64_t newLogicalSize);
            [[nodiscard]] std::int32_t extendBTreeFork(ForkData &fork, std::uint32_t cnid,
                                                       std::uint32_t addNodes,
                                                       std::uint16_t nodeSize);
            [[nodiscard]] static std::int32_t extendCatalogHandler(void *ctx,
                                                                   std::uint32_t addNodes);
            [[nodiscard]] static std::int32_t extendExtentsHandler(void *ctx,
                                                                   std::uint32_t addNodes);
            [[nodiscard]] static std::int32_t extendAttributesHandler(void *ctx,
                                                                      std::uint32_t addNodes);
            [[nodiscard]] std::int32_t persistVolumeHeaderAt(std::uint64_t byteOffset);
            [[nodiscard]] std::int32_t resolveXattrCnid(const char *path, std::uint32_t &outCnid);
            [[nodiscard]] std::int32_t allocateAttrFork(std::uint32_t byteSize,
                                                        std::uint32_t fileId, const char *utf8Name,
                                                        ForkData &outFork);
            [[nodiscard]] std::int32_t resolveAttrAbn(const ForkData &fork, std::uint32_t fileId,
                                                      const char *utf8Name,
                                                      std::uint32_t logicalBlock,
                                                      std::uint32_t &outAbn);
            [[nodiscard]] std::int32_t readAttrFork(const ForkData &fork, std::uint32_t fileId,
                                                    const char *utf8Name, std::uint8_t *buf,
                                                    std::uint32_t len);
            [[nodiscard]] std::int32_t writeAttrFork(ForkData &fork, std::uint32_t fileId,
                                                     const char *utf8Name, const std::uint8_t *buf,
                                                     std::uint32_t len);
            [[nodiscard]] std::int32_t freeAttrFork(std::uint32_t fileId, const char *utf8Name,
                                                    const ForkData &fork);
            [[nodiscard]] std::int32_t loadDecmpfsIntoSlot(OpenSlot &slot);
            [[nodiscard]] std::int32_t parentAndName(const char *path, std::uint32_t &parent,
                                                     char *nameOut);
            [[nodiscard]] std::int32_t findOpenSlot();
            OpenSlot *slotForHandle(std::int32_t handle);
            [[nodiscard]] bool isFileOpen(std::uint32_t cnid, std::uint32_t parentCnid,
                                          const char *name) const;
            [[nodiscard]] std::int32_t renameWouldCycle(std::uint32_t movingCnid,
                                                        std::uint32_t newParent);
            [[nodiscard]] std::int32_t ensurePrivateDataFolder(std::uint32_t &outCnid);
            [[nodiscard]] std::int32_t lookupIndirectNode(std::uint32_t linkRef,
                                                          CatalogLookupResult &out,
                                                          std::uint32_t &privateCnid,
                                                          char *inodeNameOut);
            [[nodiscard]] std::int32_t makeHardLinkRecord(CatalogFileRecord &out,
                                                          std::uint32_t fileId,
                                                          std::uint32_t linkRef,
                                                          std::uint32_t createDate);
            [[nodiscard]] std::int32_t writeTargetFork(std::uint32_t parent, const char *name,
                                                       std::uint32_t cnid, const char *target,
                                                       std::uint32_t targetLen);
            [[nodiscard]] std::int32_t loadFileAtPath(const char *path, std::uint32_t &parent,
                                                      char *nameOut, CatalogFileRecord &fr);
            [[nodiscard]] std::int32_t resolveHardLinkTarget(const CatalogFileRecord &linkFr,
                                                             CatalogFileRecord &inodeFr,
                                                             std::uint32_t &inodeParent,
                                                             char *inodeNameOut);
            [[nodiscard]] std::int32_t updatePermissionsAtPath(const char *path, bool setMode,
                                                               std::uint16_t mode, bool setOwner,
                                                               std::uint32_t uid,
                                                               std::uint32_t gid);

            BlockDevice *m_dev = nullptr;
            BlockIo m_io{};
            VolumeHeader m_vh{};
            bool m_mounted = false;
            bool m_readOnly = false;
            std::uint32_t m_metadataZoneEnd = 0;

            AllocationBitmap m_alloc{};
            BTree m_catalogTree{};
            BTree m_extentsTree{};
            BTree m_attributesTree{};
            Catalog m_catalog{};
            Attributes m_attributes{};
            Journal m_journal{};
            ExtentMap m_extentMap{};

            std::array<std::uint8_t, kMaxNodeSize> m_catalogNodeBuf{};
            std::array<std::uint8_t, kMaxNodeSize> m_extentsNodeBuf{};
            std::array<std::uint8_t, kMaxNodeSize> m_attributesNodeBuf{};
            std::array<std::uint8_t, kJournalStagingSize> m_journalStaging{};
            std::array<OpenSlot, kMaxOpenFiles> m_openFiles{};
            std::array<DirSlot, kMaxOpenDirs> m_openDirs{};
            std::array<std::uint8_t, kMaxAllocationBlockSize> m_blockScratch{};
            std::int32_t m_decmpfsOwner = -1;
            ForkData m_hotFilesFork{};
            std::uint32_t m_hotFilesCnid = 0;
            bool m_hotFilesBound = false;
        };

    }  // namespace hfsplus
}  // namespace fs
