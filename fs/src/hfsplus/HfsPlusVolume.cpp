#include "fs/hfsplus/HfsPlusVolume.h"

#include "fs/hfsplus/Endian.h"

#include <algorithm>
#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        namespace
        {
            static constexpr std::uint32_t kAbnVolumeHeader = 0;
            static constexpr std::uint32_t kAbnAllocation = 1;
            static constexpr std::uint32_t kAbnExtentsTree = 2;
            static constexpr std::uint32_t kAbnCatalogTree = 2 + kFormatExtentsNodes;
            static constexpr std::uint32_t kAbnJournalInfo =
                kAbnCatalogTree + kFormatCatalogNodes;
            static constexpr std::uint32_t kAbnJournalStart = kAbnJournalInfo + 1;
            static constexpr std::uint32_t kAbnUserStart =
                kAbnJournalStart + kFormatJournalBlocks;

            std::uint32_t hfsNow()
            {
                return 0xC0000000u;
            }

            void setSingleExtent(ForkData &fork, std::uint32_t startAbn, std::uint32_t blockCount)
            {
                fork = {};
                fork.extents[0].startBlock = startAbn;
                fork.extents[0].blockCount = blockCount;
                fork.totalBlocks = blockCount;
                fork.logicalSize = static_cast<std::uint64_t>(blockCount) * kDefaultBlockSize;
                fork.clumpSize = kDefaultBlockSize;
            }
        }  // namespace

        std::int32_t HfsPlusVolume::bind(BlockDevice *dev)
        {
            if (dev == nullptr || dev->read == nullptr || dev->write == nullptr ||
                dev->sectorCount == nullptr)
            {
                return kFsErrInvalid;
            }
            m_dev = dev;
            m_io.bind(dev, kDefaultBlockSize);
            m_mounted = false;
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::readVolumeHeader()
        {
            const std::int32_t rc =
                m_io.readBytes(kVolumeHeaderOffset, m_blockScratch.data(), kVolumeHeaderSize);
            if (rc != kFsOk)
            {
                return rc;
            }

            if (!decodeVolumeHeader(m_blockScratch.data(), m_vh))
            {
                return kFsErrCorrupt;
            }
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::writeVolumeHeader()
        {
            encodeVolumeHeader(m_blockScratch.data(), m_vh);
            return m_io.writeBytes(kVolumeHeaderOffset, m_blockScratch.data(), kVolumeHeaderSize);
        }

        std::int32_t HfsPlusVolume::writeAlternateVolumeHeader()
        {
            const std::uint64_t volBytes =
                static_cast<std::uint64_t>(m_vh.totalBlocks) * m_vh.blockSize;
            const std::uint64_t altOff = volBytes - kVolumeHeaderOffset - kVolumeHeaderSize;
            encodeVolumeHeader(m_blockScratch.data(), m_vh);
            return m_io.writeBytes(altOff, m_blockScratch.data(), kVolumeHeaderSize);
        }

        std::int32_t HfsPlusVolume::initModules()
        {
            if (m_vh.totalBlocks > kMaxBitmapBlocks)
            {
                return kFsErrInvalid;
            }

            m_alloc.bind(&m_io, &m_vh.allocationFile, m_vh.totalBlocks);
            m_catalogTree.bind(&m_io, &m_vh.catalogFile, m_catalogNodeBuf.data());
            m_extentsTree.bind(&m_io, &m_vh.extentsFile, m_extentsNodeBuf.data());
            m_extentMap.bindOverflowTree(&m_extentsTree);

            BtHeader ch{};
            const std::int32_t cr = m_catalogTree.readHeader(ch);
            if (cr != kFsOk)
            {
                return cr;
            }

            const bool caseSensitive = (m_vh.signature == kSigHfsX);
            m_catalog.bind(&m_catalogTree, caseSensitive);

            m_journal.bind(&m_io, m_vh.journalInfoBlock, m_journalStaging.data(), kAbnJournalStart,
                           kFormatJournalBlocks);
            m_catalogTree.setJournal(&m_journal);
            m_extentsTree.setJournal(&m_journal);

            const std::int32_t ar = m_alloc.load();
            if (ar != kFsOk)
            {
                return ar;
            }

            return m_journal.replay();
        }

        std::int32_t HfsPlusVolume::mount()
        {
            if (m_dev == nullptr)
            {
                return kFsErrInvalid;
            }

            if (m_mounted)
            {
                return kFsOk;
            }

            const std::int32_t vr = readVolumeHeader();
            if (vr != kFsOk)
            {
                return vr;
            }

            m_readOnly = false;
            const std::int32_t im = initModules();
            if (im != kFsOk)
            {
                return im;
            }

            for (auto &s : m_openFiles)
            {
                s = {};
            }
            m_mounted = true;
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::unmount()
        {
            if (!m_mounted)
            {
                return kFsErrNotMounted;
            }

            for (const auto &s : m_openFiles)
            {
                if (s.inUse)
                {
                    return kFsErrInvalid;
                }
            }
            m_mounted = false;
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::allocateBlocks(std::uint32_t count, std::uint32_t hint,
                                                   std::uint32_t &start)
        {
            const std::int32_t ff = m_alloc.findFree(count, hint, start);
            if (ff != kFsOk)
            {
                return ff;
            }
            // Never hand out metadata ABNs even if the bitmap is wrong — that overwrites
            // catalog/extents and remounts as Corrupt.
            if (start < kAbnUserStart || start + count < start ||
                start + count > m_vh.totalBlocks)
            {
                return kFsErrCorrupt;
            }
            const std::int32_t sr = m_alloc.setRange(start, count);
            if (sr != kFsOk)
            {
                return sr;
            }

            if (m_vh.freeBlocks >= count)
            {
                m_vh.freeBlocks -= count;
            }
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::format()
        {
            if (m_dev == nullptr)
            {
                return kFsErrInvalid;
            }

            const std::uint32_t sectorCount = m_dev->sectorCount();
            const std::uint64_t volBytes = static_cast<std::uint64_t>(sectorCount) * kSectorSize;
            if (volBytes < kMinVolumeBytes)
            {
                return kFsErrInvalid;
            }

            std::uint32_t totalBlocks =
                static_cast<std::uint32_t>(volBytes / kDefaultBlockSize);
            // Bitmap is a fixed 8192-block static buffer; use a prefix of large cards.
            if (totalBlocks > kMaxBitmapBlocks)
            {
                totalBlocks = kMaxBitmapBlocks;
            }

            if (totalBlocks <= kAbnUserStart)
            {
                return kFsErrInvalid;
            }

            m_mounted = false;
            m_readOnly = false;
            for (auto &s : m_openFiles)
            {
                s = {};
            }

            m_vh = {};
            m_vh.signature = kSigHfsPlus;
            m_vh.version = kVersionHfsPlus;
            m_vh.attributes = kAttrJournaled;
            m_vh.lastMountedVersion = kMountVersionHfsJ;
            m_vh.journalInfoBlock = kAbnJournalInfo;
            m_vh.createDate = hfsNow();
            m_vh.modifyDate = m_vh.createDate;
            m_vh.blockSize = kDefaultBlockSize;
            m_vh.totalBlocks = totalBlocks;
            m_vh.freeBlocks = totalBlocks - kAbnUserStart;
            m_vh.nextAllocation = kAbnUserStart;
            m_vh.dataClumpSize = kDefaultBlockSize * 64u;  // 256 KiB grow clumps
            m_vh.rsrcClumpSize = kDefaultBlockSize * 64u;
            m_vh.nextCatalogId = kCnFirstUser;
            m_vh.folderCount = 1;
            m_vh.fileCount = 0;

            const std::uint32_t allocBlocks = 1;
            setSingleExtent(m_vh.allocationFile, kAbnAllocation, allocBlocks);

            const std::uint32_t extBlocks = kFormatExtentsNodes;
            setSingleExtent(m_vh.extentsFile, kAbnExtentsTree, extBlocks);

            const std::uint32_t catBlocks = kFormatCatalogNodes;
            setSingleExtent(m_vh.catalogFile, kAbnCatalogTree, catBlocks);

            m_alloc.bind(&m_io, &m_vh.allocationFile, totalBlocks);
            const std::int32_t clr = m_alloc.clearRange(0, totalBlocks);
            if (clr != kFsOk)
            {
                return clr;
            }

            const std::int32_t sr = m_alloc.setRange(0, kAbnUserStart);
            if (sr != kFsOk)
            {
                return sr;
            }

            const std::int32_t af = m_alloc.flush();
            if (af != kFsOk)
            {
                return af;
            }

            m_catalogTree.bind(&m_io, &m_vh.catalogFile, m_catalogNodeBuf.data());
            BtHeader ch{};
            ch.depth = 1;
            ch.root = 1;
            ch.firstLeaf = 1;
            ch.lastLeaf = 1;
            ch.nodeSize = kCatalogNodeSize;
            ch.maxKeyLength = 520;
            ch.totalNodes = 2;
            ch.keyCompareType = 0xCF;
            const std::int32_t whCat = m_catalogTree.writeHeader(ch);
            if (whCat != kFsOk)
            {
                return whCat;
            }

            std::memset(m_catalogNodeBuf.data(), 0, kCatalogNodeSize);
            m_catalogNodeBuf[8] = kNodeLeaf;
            m_catalogNodeBuf[9] = 1;  // leaf height
            storeBe16(m_catalogNodeBuf.data() + 10, 0);
            storeBe16(m_catalogNodeBuf.data() + kCatalogNodeSize - 2, kBtNodeDescSize);
            const std::int32_t wnCat = m_catalogTree.writeNode(1);
            if (wnCat != kFsOk)
            {
                return wnCat;
            }

            // Verify leaf stuck on media (zeros read back as index kind -> Corrupt on insert).
            {
                const std::int32_t vr = m_catalogTree.readNode(1);
                if (vr != kFsOk)
                {
                    return vr;
                }
                if (m_catalogNodeBuf[8] != kNodeLeaf)
                {
                    return kFsErrIo;
                }
            }

            m_extentsTree.bind(&m_io, &m_vh.extentsFile, m_extentsNodeBuf.data());
            BtHeader eh = ch;
            eh.root = 1;
            eh.firstLeaf = 1;
            eh.lastLeaf = 1;
            eh.totalNodes = 2;
            const std::int32_t whExt = m_extentsTree.writeHeader(eh);
            if (whExt != kFsOk)
            {
                return whExt;
            }

            std::memset(m_extentsNodeBuf.data(), 0, kCatalogNodeSize);
            m_extentsNodeBuf[8] = kNodeLeaf;
            m_extentsNodeBuf[9] = 1;
            storeBe16(m_extentsNodeBuf.data() + 10, 0);
            storeBe16(m_extentsNodeBuf.data() + kCatalogNodeSize - 2, kBtNodeDescSize);
            const std::int32_t wnExt = m_extentsTree.writeNode(1);
            if (wnExt != kFsOk)
            {
                return wnExt;
            }

            m_journal.bind(&m_io, kAbnJournalInfo, m_journalStaging.data(), kAbnJournalStart,
                           kFormatJournalBlocks);
            const std::int32_t jn = m_journal.createEmpty();
            if (jn != kFsOk)
            {
                return jn;
            }

            m_catalogTree.setJournal(&m_journal);
            m_extentsTree.setJournal(&m_journal);
            m_extentMap.bindOverflowTree(&m_extentsTree);

            m_catalog.bind(&m_catalogTree, false);

            CatalogFolderRecord rootFolder{};
            rootFolder.folderId = kCnRootFolder;
            rootFolder.valence = 0;
            rootFolder.createDate = hfsNow();

            std::array<std::uint8_t, 512> rec{};
            std::uint16_t recLen = 0;
            const std::int32_t er = Catalog::encodeFolderRecord(
                rootFolder, rec.data(), static_cast<std::uint16_t>(rec.size()), recLen);
            if (er != kFsOk)
            {
                return er;
            }

            std::array<std::uint16_t, 1> emptyName{};
            std::array<std::uint8_t, 520> key{};
            std::uint16_t keyLen = 0;
            // Root folder record key is (parent-of-root, empty name) — TN1150 / Linux.
            const std::int32_t ek = Catalog::encodeCatalogKey(
                kCnRootParent, emptyName.data(), 0, key.data(),
                static_cast<std::uint16_t>(key.size()), keyLen);
            if (ek != kFsOk)
            {
                return ek;
            }

            CatalogCompareCtx ctx{};
            ctx.caseSensitive = false;
            const std::int32_t ir = m_catalogTree.insert(
                key.data(), keyLen, rec.data(), recLen, Catalog::catalogKeyCompare, &ctx);
            if (ir != kFsOk)
            {
                return ir;
            }

            CatalogThreadRecord rootThread{};
            rootThread.parentId = kCnRootParent;
            rootThread.nameLen = 0;
            std::uint16_t tLen = 0;
            const std::int32_t et = Catalog::encodeThreadRecord(
                rootThread, rec.data(), static_cast<std::uint16_t>(rec.size()), tLen);
            if (et != kFsOk)
            {
                return et;
            }

            std::uint16_t threadKeyLen = 0;
            const std::int32_t etk = Catalog::encodeCatalogKey(
                kCnRootFolder, emptyName.data(), 0, key.data(),
                static_cast<std::uint16_t>(key.size()), threadKeyLen);
            if (etk != kFsOk)
            {
                return etk;
            }

            const std::int32_t it = m_catalogTree.insert(
                key.data(), threadKeyLen, rec.data(), tLen, Catalog::catalogKeyCompare, &ctx);
            if (it != kFsOk)
            {
                return it;
            }

            // Commit volume header only after catalog root is consistent (Linux create order).
            const std::int32_t wh = writeVolumeHeader();
            if (wh != kFsOk)
            {
                return wh;
            }

            const std::int32_t wah = writeAlternateVolumeHeader();
            if (wah != kFsOk)
            {
                return wah;
            }

            // Ensure journal is clean after any metadata writes; format must be mountable.
            const std::int32_t jclean = m_journal.createEmpty();
            if (jclean != kFsOk)
            {
                return jclean;
            }

            // Read-back verify (catches SDIO write-fail-as-success / wrong fork layout).
            {
                const std::int32_t vr = readVolumeHeader();
                if (vr != kFsOk)
                {
                    return vr;
                }
                if (m_vh.journalInfoBlock != kAbnJournalInfo ||
                    m_vh.catalogFile.extents[0].startBlock != kAbnCatalogTree ||
                    m_vh.catalogFile.extents[0].blockCount != catBlocks)
                {
                    return kFsErrCorrupt;
                }

                m_catalogTree.bind(&m_io, &m_vh.catalogFile, m_catalogNodeBuf.data());
                BtHeader verify{};
                const std::int32_t cr = m_catalogTree.readHeader(verify);
                if (cr != kFsOk)
                {
                    return cr;
                }
                if (verify.root == 0 || verify.nodeSize != kCatalogNodeSize ||
                    verify.totalNodes < 2)
                {
                    return kFsErrCorrupt;
                }
            }

            // Leave unmounted so callers (CLI / tests) always mount() through initModules.
            m_mounted = false;
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::parentAndName(const char *path, std::uint32_t &parent,
                                                  char *nameOut)
        {
            if (path == nullptr || path[0] != '/' || nameOut == nullptr)
            {
                return kFsErrInvalid;
            }

            const char *lastSlash = path;
            for (const char *c = path; *c != '\0'; ++c)
            {
                if (*c == '/')
                {
                    lastSlash = c;
                }
            }

            const char *name = lastSlash + 1;
            if (name[0] == '\0')
            {
                return kFsErrInvalid;
            }

            if (lastSlash == path)
            {
                parent = kCnRootFolder;
            }
            else
            {
                char parentPath[kMaxPathLen]{};
                const std::uint32_t plen = static_cast<std::uint32_t>(lastSlash - path);
                if (plen >= kMaxPathLen)
                {
                    return kFsErrInvalid;
                }
                std::memcpy(parentPath, path, plen);
                parentPath[plen] = '\0';
                const std::int32_t pr = m_catalog.resolvePath(parentPath, parent);
                if (pr != kFsOk)
                {
                    return pr;
                }
            }

            if (std::strlen(name) >= kMaxPathLen)
            {
                return kFsErrInvalid;
            }
            std::strcpy(nameOut, name);
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::findOpenSlot()
        {
            for (std::uint32_t i = 0; i < m_openFiles.size(); ++i)
            {
                if (!m_openFiles[i].inUse)
                {
                    return static_cast<std::int32_t>(i);
                }
            }
            return kFsErrNoHandle;
        }

        OpenSlot *HfsPlusVolume::slotForHandle(std::int32_t handle)
        {
            if (handle < 0 || static_cast<std::uint32_t>(handle) >= m_openFiles.size())
            {
                return nullptr;
            }

            if (!m_openFiles[static_cast<std::uint32_t>(handle)].inUse)
            {
                return nullptr;
            }
            return &m_openFiles[static_cast<std::uint32_t>(handle)];
        }

        std::int32_t HfsPlusVolume::open(const char *path, std::uint32_t flags)
        {
            if (!m_mounted)
            {
                return kFsErrNotMounted;
            }

            if (requireAbsolutePath(path) != kFsOk)
            {
                return kFsErrInvalid;
            }

            std::uint32_t cnid = 0;
            FileStat st{};
            const std::int32_t sr = m_catalog.statPath(path, st, cnid);
            if (sr != kFsOk)
            {
                if ((flags & kFsCreate) == 0)
                {
                    return sr;
                }

                std::uint32_t parent = 0;
                char name[kMaxPathLen]{};
                const std::int32_t pn = parentAndName(path, parent, name);
                if (pn != kFsOk)
                {
                    return pn;
                }

                const std::uint32_t fileId = m_vh.nextCatalogId++;
                ForkData emptyFork{};
                const std::int32_t jb = m_journal.begin();
                if (jb != kFsOk)
                {
                    return jb;
                }
                const std::int32_t cf = m_catalog.createFile(parent, name, fileId, emptyFork);
                if (cf != kFsOk)
                {
                    (void)m_journal.abort();
                    return cf;
                }
                ++m_vh.fileCount;
                const std::int32_t wh = writeVolumeHeader();
                if (wh != kFsOk)
                {
                    (void)m_journal.abort();
                    return wh;
                }
                const std::int32_t jc = m_journal.commit();
                if (jc != kFsOk)
                {
                    (void)m_journal.abort();
                    return jc;
                }
                cnid = fileId;
                st.size = 0;
                st.attributes = kAttrArchive;
            }

            if ((st.attributes & kAttrDirectory) != 0)
            {
                return kFsErrIsDir;
            }

            const std::int32_t slot = findOpenSlot();
            if (slot < 0)
            {
                return slot;
            }

            CatalogLookupResult lr{};
            std::uint32_t parent = kCnRootFolder;
            char name[kMaxPathLen]{};
            const std::int32_t pn2 = parentAndName(path, parent, name);
            if (pn2 != kFsOk)
            {
                return pn2;
            }
            const std::int32_t lk = m_catalog.lookup(parent, name, lr);
            if (lk != kFsOk)
            {
                return lk;
            }

            CatalogFileRecord fr{};
            const std::int32_t dr = Catalog::decodeFileRecord(lr.recordBuf, lr.recordLen, fr);
            if (dr != kFsOk)
            {
                return dr;
            }

            auto &s = m_openFiles[static_cast<std::uint32_t>(slot)];
            s.inUse = true;
            s.cnid = cnid;
            s.parentCnid = parent;
            s.name = {};
            const std::size_t nameLen = std::strlen(name);
            if (nameLen >= kMaxPathLen)
            {
                s.inUse = false;
                return kFsErrInvalid;
            }

            std::memcpy(s.name.data(), name, nameLen);
            s.fork = fr.dataFork;
            s.position = 0;
            s.flags = flags;
            s.dirty = false;
            if ((flags & kFsTrunc) != 0)
            {
                for (std::uint32_t i = 0; i < 8; ++i)
                {
                    if (s.fork.extents[i].blockCount != 0)
                    {
                        if (s.fork.extents[i].startBlock < kAbnUserStart)
                        {
                            s.inUse = false;
                            return kFsErrCorrupt;
                        }
                        const std::int32_t cr = m_alloc.clearRange(s.fork.extents[i].startBlock,
                                                                   s.fork.extents[i].blockCount);
                        if (cr != kFsOk)
                        {
                            s.inUse = false;
                            return cr;
                        }
                        m_vh.freeBlocks += s.fork.extents[i].blockCount;
                    }
                }
                s.fork = {};
                s.dirty = true;
            }

            if ((flags & kFsAppend) != 0)
            {
                s.position = s.fork.logicalSize;
            }
            return slot;
        }

        std::int32_t HfsPlusVolume::close(std::int32_t handle)
        {
            OpenSlot *s = slotForHandle(handle);
            if (s == nullptr)
            {
                return kFsErrNoHandle;
            }

            if (s->dirty && !m_readOnly)
            {
                const std::int32_t jb = m_journal.begin();
                if (jb != kFsOk)
                {
                    return jb;
                }
                const std::int32_t up =
                    m_catalog.updateFileFork(s->parentCnid, s->name.data(), s->fork);
                if (up != kFsOk)
                {
                    (void)m_journal.abort();
                    s->inUse = false;
                    return up;
                }
                const std::int32_t wh = writeVolumeHeader();
                if (wh != kFsOk)
                {
                    (void)m_journal.abort();
                    s->inUse = false;
                    return wh;
                }
                const std::int32_t af = m_alloc.flush();
                if (af != kFsOk)
                {
                    (void)m_journal.abort();
                    s->inUse = false;
                    return af;
                }
                const std::int32_t jc = m_journal.commit();
                if (jc != kFsOk)
                {
                    (void)m_journal.abort();
                    s->inUse = false;
                    return jc;
                }
            }

            s->inUse = false;
            s->dirty = false;
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::growFork(ForkData &fork, std::uint64_t newLogicalSize)
        {
            const std::uint32_t blockSize = m_io.blockSize();
            const std::uint32_t needBlocks =
                static_cast<std::uint32_t>((newLogicalSize + blockSize - 1) / blockSize);
            if (needBlocks <= fork.totalBlocks)
            {
                fork.logicalSize = newLogicalSize;
                return kFsOk;
            }

            const std::uint32_t extraNeeded = needBlocks - fork.totalBlocks;
            // Allocate in clumps so sequential writes do not burn all 8 extent slots
            // one block at a time (would cap files at 8 * blockSize).
            std::uint32_t clumpBlocks = m_vh.dataClumpSize / blockSize;
            if (clumpBlocks == 0)
            {
                clumpBlocks = 1;
            }
            std::uint32_t extra = extraNeeded;
            if (extra < clumpBlocks)
            {
                extra = clumpBlocks;
            }

            std::uint32_t start = 0;
            std::int32_t al = allocateBlocks(extra, m_vh.nextAllocation, start);
            if (al != kFsOk && extra != extraNeeded)
            {
                // Fall back to exact need if a full clump is unavailable.
                extra = extraNeeded;
                al = allocateBlocks(extra, m_vh.nextAllocation, start);
            }
            if (al != kFsOk)
            {
                return al;
            }
            m_vh.nextAllocation = start + extra;

            const std::int32_t ae = ExtentMap::appendExtent(fork, start, extra);
            if (ae != kFsOk)
            {
                return ae;
            }

            // freeBlocks already adjusted in allocateBlocks().
            fork.logicalSize = newLogicalSize;
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::read(std::int32_t handle, std::uint8_t *buf,
                                         std::uint32_t count)
        {
            OpenSlot *s = slotForHandle(handle);
            if (s == nullptr || buf == nullptr)
            {
                return kFsErrNoHandle;
            }

            if (s->position >= s->fork.logicalSize)
            {
                return 0;
            }

            const std::uint64_t remain = s->fork.logicalSize - s->position;
            const std::uint32_t toRead =
                static_cast<std::uint32_t>(std::min(static_cast<std::uint64_t>(count), remain));

            const std::int32_t rr = ExtentMap::readFork(m_io, s->fork, s->position, buf, toRead);
            if (rr != kFsOk)
            {
                return rr;
            }
            s->position += toRead;
            return static_cast<std::int32_t>(toRead);
        }

        std::int32_t HfsPlusVolume::write(std::int32_t handle, const std::uint8_t *buf,
                                          std::uint32_t count)
        {
            if (m_readOnly)
            {
                return kFsErrReadOnly;
            }
            OpenSlot *s = slotForHandle(handle);
            if (s == nullptr || buf == nullptr)
            {
                return kFsErrNoHandle;
            }

            const std::uint64_t end = s->position + count;
            const std::int32_t gr = growFork(s->fork, end);
            if (gr != kFsOk)
            {
                return gr;
            }

            const std::int32_t wr = ExtentMap::writeFork(m_io, s->fork, s->position, buf, count);
            if (wr != kFsOk)
            {
                return wr;
            }
            s->position += count;
            s->dirty = true;
            return static_cast<std::int32_t>(count);
        }

        std::int32_t HfsPlusVolume::seek(std::int32_t handle, std::int32_t offset,
                                         std::uint32_t whence)
        {
            OpenSlot *s = slotForHandle(handle);
            if (s == nullptr)
            {
                return kFsErrNoHandle;
            }

            std::int64_t pos = static_cast<std::int64_t>(s->position);
            switch (whence)
            {
            case kSeekSet:
                pos = offset;
                break;
            case kSeekCur:
                pos += offset;
                break;
            case kSeekEnd:
                pos = static_cast<std::int64_t>(s->fork.logicalSize) + offset;
                break;
            default:
                return kFsErrInvalid;
            }

            if (pos < 0)
            {
                return kFsErrInvalid;
            }
            s->position = static_cast<std::uint64_t>(pos);
            return static_cast<std::int32_t>(s->position);
        }

        std::int32_t HfsPlusVolume::stat(const char *path, FileStat &out)
        {
            if (!m_mounted)
            {
                return kFsErrNotMounted;
            }
            std::uint32_t cnid = 0;
            return m_catalog.statPath(path, out, cnid);
        }

        std::int32_t HfsPlusVolume::mkdir(const char *path)
        {
            if (!m_mounted || m_readOnly)
            {
                return m_readOnly ? kFsErrReadOnly : kFsErrNotMounted;
            }

            if (requireAbsolutePath(path) != kFsOk)
            {
                return kFsErrInvalid;
            }

            std::uint32_t parent = 0;
            char name[kMaxPathLen]{};
            const std::int32_t pn = parentAndName(path, parent, name);
            if (pn != kFsOk)
            {
                return pn;
            }

            const std::uint32_t folderId = m_vh.nextCatalogId++;
            const std::int32_t jb = m_journal.begin();
            if (jb != kFsOk)
            {
                return jb;
            }
            const std::int32_t mk = m_catalog.mkdir(parent, name, folderId);
            if (mk != kFsOk)
            {
                (void)m_journal.abort();
                return mk;
            }
            ++m_vh.folderCount;
            const std::int32_t wh = writeVolumeHeader();
            if (wh != kFsOk)
            {
                (void)m_journal.abort();
                return wh;
            }
            return m_journal.commit();
        }

        std::int32_t HfsPlusVolume::remove(const char *path)
        {
            if (!m_mounted || m_readOnly)
            {
                return m_readOnly ? kFsErrReadOnly : kFsErrNotMounted;
            }

            std::uint32_t parent = 0;
            char name[kMaxPathLen]{};
            const std::int32_t pn = parentAndName(path, parent, name);
            if (pn != kFsOk)
            {
                return pn;
            }

            for (const auto &s : m_openFiles)
            {
                if (s.inUse)
                {
                    return kFsErrInvalid;
                }
            }

            const std::int32_t jb = m_journal.begin();
            if (jb != kFsOk)
            {
                return jb;
            }
            CatalogLookupResult lr{};
            const std::int32_t rm = m_catalog.remove(parent, name, &lr);
            if (rm != kFsOk)
            {
                (void)m_journal.abort();
                return rm;
            }

            if (lr.recordType == kCatalogFileRecord)
            {
                CatalogFileRecord fr{};
                const std::int32_t dr = Catalog::decodeFileRecord(lr.recordBuf, lr.recordLen, fr);
                if (dr != kFsOk)
                {
                    (void)m_journal.abort();
                    return dr;
                }

                for (std::uint32_t i = 0; i < 8; ++i)
                {
                    if (fr.dataFork.extents[i].blockCount != 0)
                    {
                        if (fr.dataFork.extents[i].startBlock < kAbnUserStart)
                        {
                            (void)m_journal.abort();
                            return kFsErrCorrupt;
                        }
                        const std::int32_t cr = m_alloc.clearRange(
                            fr.dataFork.extents[i].startBlock, fr.dataFork.extents[i].blockCount);
                        if (cr != kFsOk)
                        {
                            (void)m_journal.abort();
                            return cr;
                        }
                        m_vh.freeBlocks += fr.dataFork.extents[i].blockCount;
                    }
                }

                if (m_vh.fileCount > 0)
                {
                    --m_vh.fileCount;
                }
            }
            else if (lr.recordType == kCatalogFolderRecord)
            {
                if (m_vh.folderCount > 0)
                {
                    --m_vh.folderCount;
                }
            }

            const std::int32_t af = m_alloc.flush();
            if (af != kFsOk)
            {
                (void)m_journal.abort();
                return af;
            }
            const std::int32_t wh = writeVolumeHeader();
            if (wh != kFsOk)
            {
                (void)m_journal.abort();
                return wh;
            }
            return m_journal.commit();
        }

        std::int32_t HfsPlusVolume::rename(const char *oldPath, const char *newPath)
        {
            if (!m_mounted || m_readOnly)
            {
                return m_readOnly ? kFsErrReadOnly : kFsErrNotMounted;
            }

            std::uint32_t oldParent = 0;
            char oldName[kMaxPathLen]{};
            std::uint32_t newParent = 0;
            char newName[kMaxPathLen]{};
            const std::int32_t op = parentAndName(oldPath, oldParent, oldName);
            const std::int32_t np = parentAndName(newPath, newParent, newName);
            if (op != kFsOk || np != kFsOk)
            {
                return kFsErrInvalid;
            }

            const std::int32_t jb = m_journal.begin();
            if (jb != kFsOk)
            {
                return jb;
            }
            const std::int32_t rn = m_catalog.rename(oldParent, oldName, newParent, newName);
            if (rn != kFsOk)
            {
                (void)m_journal.abort();
                return rn;
            }
            return m_journal.commit();
        }

        std::int32_t HfsPlusVolume::freeSpace(std::uint32_t &freeBytes)
        {
            if (!m_mounted)
            {
                return kFsErrNotMounted;
            }
            freeBytes = m_alloc.freeCount() * m_io.blockSize();
            return kFsOk;
        }

    }  // namespace hfsplus
}  // namespace fs
