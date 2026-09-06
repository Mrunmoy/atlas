#pragma once

// HFS+ volume facade: format, mount, file CRUD via VolumeOps adapter.
// All state in static arrays; no heap.

#include "fs/Types.h"
#include "fs/hfsplus/Allocation.h"
#include "fs/hfsplus/BTree.h"
#include "fs/hfsplus/BlockIo.h"
#include "fs/hfsplus/Catalog.h"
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
        static constexpr std::uint32_t kFormatJournalBlocks = 32;

        // macOS shows this in Finder and it is the nodeName of the root catalog
        // record; TN1150 requires a non-empty root name.
        static constexpr const char *kDefaultVolumeName = "Elysium";

        struct OpenSlot
        {
            bool inUse = false;
            std::uint32_t cnid = 0;
            std::uint32_t parentCnid = 0;
            std::array<char, kMaxPathLen> name{};
            ForkData fork{};
            std::uint64_t position = 0;
            std::uint32_t flags = 0;
            bool dirty = false;
        };

        struct DirSlot
        {
            bool inUse = false;
            CatalogDirCursor cursor{};
        };

        class HfsPlusVolume
        {
        public:
            std::int32_t bind(BlockDevice *dev);
            std::int32_t format();
            std::int32_t mount();
            std::int32_t unmount();

            std::int32_t open(const char *path, std::uint32_t flags);
            std::int32_t close(std::int32_t handle);
            std::int32_t read(std::int32_t handle, std::uint8_t *buf, std::uint32_t count);
            std::int32_t write(std::int32_t handle, const std::uint8_t *buf, std::uint32_t count);
            std::int32_t seek(std::int32_t handle, std::int32_t offset, std::uint32_t whence);
            std::int32_t stat(const char *path, FileStat &out);
            std::int32_t mkdir(const char *path);
            std::int32_t remove(const char *path);
            std::int32_t rename(const char *oldPath, const char *newPath);
            std::int32_t freeSpace(std::uint32_t &freeBytes);

            std::int32_t opendir(const char *path);
            std::int32_t readdir(std::int32_t dirHandle, DirEnt &out);
            std::int32_t closedir(std::int32_t dirHandle);

            // Volume name as stored in the root catalog thread record.
            std::int32_t volumeName(char *out, std::uint32_t outMax);

            bool isReadOnly() const
            {
                return m_readOnly;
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

            bool isMounted() const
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

            // First ABN past format-time metadata forks (allocation/catalog/etc.).
            std::uint32_t firstUserAbn() const;

        private:
            std::int32_t readVolumeHeader();
            std::int32_t writeVolumeHeader();
            std::int32_t writeAlternateVolumeHeader();
            std::int32_t initModules();
            std::int32_t bindJournal();
            std::int32_t checkForeignJournal();
            std::int32_t setCleanFlag(bool clean);
            std::int32_t allocateBlocks(std::uint32_t count, std::uint32_t hint,
                                        std::uint32_t &start);
            std::int32_t freeInlineForkExtents(const ForkData &fork);
            std::int32_t freeForkExtents(std::uint32_t cnid, std::uint8_t forkType,
                                         const ForkData &fork);
            std::int32_t growFork(ForkData &fork, std::uint32_t cnid, std::uint64_t newLogicalSize);
            std::int32_t parentAndName(const char *path, std::uint32_t &parent, char *nameOut);
            std::int32_t findOpenSlot();
            OpenSlot *slotForHandle(std::int32_t handle);
            bool isFileOpen(std::uint32_t cnid, std::uint32_t parentCnid, const char *name) const;
            std::int32_t renameWouldCycle(std::uint32_t movingCnid, std::uint32_t newParent);

            BlockDevice *m_dev = nullptr;
            BlockIo m_io{};
            VolumeHeader m_vh{};
            bool m_mounted = false;
            bool m_readOnly = false;

            AllocationBitmap m_alloc{};
            BTree m_catalogTree{};
            BTree m_extentsTree{};
            Catalog m_catalog{};
            Journal m_journal{};
            ExtentMap m_extentMap{};

            std::array<std::uint8_t, kMaxNodeSize> m_catalogNodeBuf{};
            std::array<std::uint8_t, kMaxNodeSize> m_extentsNodeBuf{};
            std::array<std::uint8_t, kJournalStagingSize> m_journalStaging{};
            std::array<OpenSlot, kMaxOpenFiles> m_openFiles{};
            std::array<DirSlot, kMaxOpenDirs> m_openDirs{};
            std::array<std::uint8_t, kMaxAllocationBlockSize> m_blockScratch{};
        };

    }  // namespace hfsplus
}  // namespace fs
