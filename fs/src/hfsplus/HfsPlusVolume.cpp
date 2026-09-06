#include "fs/hfsplus/HfsPlusVolume.h"

#include "fs/hfsplus/Endian.h"
#include "fs/hfsplus/MacTime.h"

#include <algorithm>
#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        namespace
        {
            static constexpr std::uint32_t kAbnAllocation = 1;

            void setSingleExtent(ForkData &fork, std::uint32_t startAbn, std::uint32_t blockCount)
            {
                fork = {};
                fork.extents[0].startBlock = startAbn;
                fork.extents[0].blockCount = blockCount;
                fork.totalBlocks = blockCount;
                fork.logicalSize = static_cast<std::uint64_t>(blockCount) * kDefaultBlockSize;
                fork.clumpSize = kDefaultBlockSize;
            }

            std::uint32_t forkEndAbn(const ForkData &fork)
            {
                std::uint32_t end = 0;
                for (std::uint32_t i = 0; i < 8; ++i)
                {
                    if (fork.extents[i].blockCount == 0)
                    {
                        break;
                    }
                    const std::uint32_t e =
                        fork.extents[i].startBlock + fork.extents[i].blockCount;
                    if (e > end)
                    {
                        end = e;
                    }
                }
                return end;
            }
        }  // namespace

        std::uint32_t HfsPlusVolume::firstUserAbn() const
        {
            std::uint32_t end = 1;
            const std::uint32_t a = forkEndAbn(m_vh.allocationFile);
            const std::uint32_t e = forkEndAbn(m_vh.extentsFile);
            const std::uint32_t c = forkEndAbn(m_vh.catalogFile);
            const std::uint32_t s = forkEndAbn(m_vh.startupFile);
            const std::uint32_t t = forkEndAbn(m_vh.attributesFile);
            if (a > end)
            {
                end = a;
            }
            if (e > end)
            {
                end = e;
            }
            if (c > end)
            {
                end = c;
            }
            if (s > end)
            {
                end = s;
            }
            if (t > end)
            {
                end = t;
            }
            return end;
        }

        std::int32_t HfsPlusVolume::freeInlineForkExtents(const ForkData &fork)
        {
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                if (fork.extents[i].blockCount == 0)
                {
                    continue;
                }
                if (fork.extents[i].startBlock < firstUserAbn())
                {
                    return kFsErrCorrupt;
                }
                const std::int32_t cr =
                    m_alloc.clearRange(fork.extents[i].startBlock, fork.extents[i].blockCount);
                if (cr != kFsOk)
                {
                    return cr;
                }
                m_vh.freeBlocks += fork.extents[i].blockCount;
            }
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::freeForkExtents(std::uint32_t cnid, std::uint8_t forkType,
                                                    const ForkData &fork)
        {
            const std::int32_t fi = freeInlineForkExtents(fork);
            if (fi != kFsOk)
            {
                return fi;
            }

            struct Ctx
            {
                HfsPlusVolume *vol;
                std::int32_t rc;
            } ctx{this, kFsOk};

            const auto visit = [](std::uint32_t startAbn, std::uint32_t blockCount,
                                  void *vctx) -> bool {
                auto *c = static_cast<Ctx *>(vctx);
                if (startAbn < c->vol->firstUserAbn())
                {
                    c->rc = kFsErrCorrupt;
                    return false;
                }
                const std::int32_t cr = c->vol->m_alloc.clearRange(startAbn, blockCount);
                if (cr != kFsOk)
                {
                    c->rc = cr;
                    return false;
                }
                c->vol->m_vh.freeBlocks += blockCount;
                return true;
            };

            const std::int32_t fo =
                m_extentMap.forEachOverflowExtent(cnid, forkType, visit, &ctx);
            if (ctx.rc != kFsOk)
            {
                return ctx.rc;
            }
            if (fo != kFsOk)
            {
                return fo;
            }
            return m_extentMap.removeOverflowForFile(cnid, forkType);
        }

        bool HfsPlusVolume::isFileOpen(std::uint32_t cnid, std::uint32_t parentCnid,
                                       const char *name) const
        {
            for (const auto &s : m_openFiles)
            {
                if (!s.inUse)
                {
                    continue;
                }
                if (cnid != 0 && s.cnid == cnid)
                {
                    return true;
                }
                if (name != nullptr && s.parentCnid == parentCnid &&
                    std::strcmp(s.name.data(), name) == 0)
                {
                    return true;
                }
            }
            return false;
        }

        std::int32_t HfsPlusVolume::renameWouldCycle(std::uint32_t movingCnid,
                                                     std::uint32_t newParent)
        {
            if (movingCnid == 0)
            {
                return kFsOk;
            }
            if (newParent == movingCnid)
            {
                return kFsErrInvalid;
            }

            std::uint32_t cur = newParent;
            for (std::uint32_t steps = 0; steps < m_vh.nextCatalogId + 8u; ++steps)
            {
                if (cur == 0 || cur == kCnRootFolder)
                {
                    return kFsOk;
                }
                if (cur == movingCnid)
                {
                    return kFsErrInvalid;
                }
                CatalogThreadRecord tr{};
                const std::int32_t lt = m_catalog.lookupThread(cur, tr);
                if (lt != kFsOk)
                {
                    return lt;
                }
                cur = tr.parentId;
            }
            return kFsErrCorrupt;
        }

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
            m_vh.modifyDate = MacTime::now();
            encodeVolumeHeader(m_blockScratch.data(), m_vh);
            return m_io.writeBytes(kVolumeHeaderOffset, m_blockScratch.data(), kVolumeHeaderSize);
        }

        std::int32_t HfsPlusVolume::writeAlternateVolumeHeader()
        {
            // TN1150: the alternate volume header starts 1024 bytes before the end
            // of the volume, leaving the final 512 bytes reserved.
            const std::uint64_t volBytes =
                static_cast<std::uint64_t>(m_vh.totalBlocks) * m_vh.blockSize;
            if (volBytes < kVolumeHeaderOffset + kVolumeHeaderSize)
            {
                return kFsErrInvalid;
            }
            const std::uint64_t altOff = volBytes - kAlternateVolumeHeaderOffset;
            encodeVolumeHeader(m_blockScratch.data(), m_vh);
            return m_io.writeBytes(altOff, m_blockScratch.data(), kVolumeHeaderSize);
        }

        std::int32_t HfsPlusVolume::bindJournal()
        {
            // The ms-os journal lives in the startup file so its blocks are accounted
            // for by fsck_hfs while the volume itself stays unjournaled for macOS.
            const std::uint32_t infoAbn = m_vh.startupFile.extents[0].startBlock;
            const std::uint32_t blocks = m_vh.startupFile.extents[0].blockCount;
            if (infoAbn == 0 || blocks < 2 || infoAbn + blocks > m_vh.totalBlocks)
            {
                // Foreign volume: no ms-os journal area, transactions become no-ops.
                m_journal.bind(&m_io, 0, m_journalStaging.data(), 0, 0);
                return kFsOk;
            }

            m_journal.bind(&m_io, infoAbn, m_journalStaging.data(), infoAbn + 1, blocks - 1);
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::checkForeignJournal()
        {
            if ((m_vh.attributes & kAttrJournaled) == 0)
            {
                return kFsOk;
            }

            if (m_vh.journalInfoBlock == 0 || m_vh.journalInfoBlock >= m_vh.totalBlocks)
            {
                return kFsErrCorrupt;
            }

            bool clean = false;
            const std::int32_t pr = Journal::probeAppleJournal(m_io, m_vh.journalInfoBlock,
                                                               m_blockScratch.data(), clean);
            if (pr != kFsOk)
            {
                return pr;
            }

            // A clean Apple journal has nothing to replay, so plain HFS+ access is
            // safe. A dirty one needs Apple replay semantics ms-os does not implement.
            if (!clean)
            {
                m_readOnly = true;
            }
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::setCleanFlag(bool clean)
        {
            if (m_readOnly)
            {
                return kFsOk;
            }

            const std::uint32_t before = m_vh.attributes;
            if (clean)
            {
                m_vh.attributes |= kAttrUnmounted;
            }
            else
            {
                m_vh.attributes &= ~kAttrUnmounted;
            }

            if (m_vh.attributes == before)
            {
                return kFsOk;
            }

            const std::int32_t wh = writeVolumeHeader();
            if (wh != kFsOk)
            {
                return wh;
            }
            return writeAlternateVolumeHeader();
        }

        std::int32_t HfsPlusVolume::initModules()
        {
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

            BtHeader eh{};
            const std::int32_t er = m_extentsTree.readHeader(eh);
            if (er != kFsOk)
            {
                return er;
            }

            const bool caseSensitive = (m_vh.signature == kSigHfsX);
            m_catalog.bind(&m_catalogTree, caseSensitive);

            const std::int32_t jr = bindJournal();
            if (jr != kFsOk)
            {
                return jr;
            }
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

            if (m_vh.blockSize == 0 || m_vh.blockSize > kMaxAllocationBlockSize ||
                (m_vh.blockSize & (m_vh.blockSize - 1)) != 0)
            {
                return kFsErrCorrupt;
            }
            m_io.bind(m_dev, m_vh.blockSize);

            m_readOnly = (m_vh.attributes & kAttrSoftwareLock) != 0;
            const std::int32_t fj = checkForeignJournal();
            if (fj != kFsOk)
            {
                return fj;
            }

            const std::int32_t im = initModules();
            if (im != kFsOk)
            {
                return im;
            }

            for (auto &s : m_openFiles)
            {
                s = {};
            }

            // Clear the unmounted bit so a power cut is visible to the next mounter
            // (macOS treats a set bit as "cleanly unmounted, safe to write").
            const std::int32_t cf = setCleanFlag(false);
            if (cf != kFsOk)
            {
                return cf;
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

            for (auto &d : m_openDirs)
            {
                d = {};
            }

            const std::int32_t cf = setCleanFlag(true);
            if (cf != kFsOk)
            {
                return cf;
            }

            m_mounted = false;
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::volumeName(char *out, std::uint32_t outMax)
        {
            if (out == nullptr || outMax == 0 || !m_mounted)
            {
                return kFsErrInvalid;
            }

            CatalogThreadRecord tr{};
            const std::int32_t lk = m_catalog.lookupThread(kCnRootFolder, tr);
            if (lk != kFsOk)
            {
                return lk;
            }

            return UnicodeConverter::utf16BeToUtf8(tr.nameBe.data(), tr.nameLen, out, outMax);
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
            if (start < firstUserAbn() || start + count < start || start + count > m_vh.totalBlocks)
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

            std::uint32_t totalBlocks = static_cast<std::uint32_t>(volBytes / kDefaultBlockSize);
            if (totalBlocks <= 1)
            {
                return kFsErrInvalid;
            }

            // Allocation-file size tracks the full bitmap (windowed cache on mount).
            const std::uint32_t bitmapBytes = (totalBlocks + 7u) / 8u;
            const std::uint32_t allocBlocks =
                (bitmapBytes + kDefaultBlockSize - 1u) / kDefaultBlockSize;
            const std::uint32_t abnExtents = kAbnAllocation + allocBlocks;
            const std::uint32_t abnCatalog = abnExtents + kFormatExtentsNodes;
            const std::uint32_t abnJournalInfo = abnCatalog + kFormatCatalogNodes;
            const std::uint32_t abnJournalStart = abnJournalInfo + 1;
            const std::uint32_t abnUserStart = abnJournalStart + kFormatJournalBlocks;

            if (totalBlocks <= abnUserStart)
            {
                return kFsErrInvalid;
            }

            m_mounted = false;
            m_readOnly = false;
            for (auto &s : m_openFiles)
            {
                s = {};
            }
            for (auto &d : m_openDirs)
            {
                d = {};
            }

            m_vh = {};
            m_vh.signature = kSigHfsPlus;
            m_vh.version = kVersionHfsPlus;
            // Journaled bit stays clear and journalInfoBlock stays zero so macOS
            // mounts this as plain HFS+ instead of trying to replay a foreign
            // journal. kAttrUnmounted marks the volume cleanly closed.
            m_vh.attributes = kAttrUnmounted;
            m_vh.lastMountedVersion = kMountVersionHfsPlus;
            m_vh.journalInfoBlock = 0;
            m_vh.createDate = MacTime::now();
            m_vh.modifyDate = m_vh.createDate;
            m_vh.blockSize = kDefaultBlockSize;
            m_vh.totalBlocks = totalBlocks;
            // The final allocation block holds the alternate volume header, so it is
            // never available to files.
            m_vh.freeBlocks = totalBlocks - abnUserStart - 1;
            m_vh.nextAllocation = abnUserStart;
            m_vh.dataClumpSize = kDefaultBlockSize * 64u;  // 256 KiB grow clumps
            m_vh.rsrcClumpSize = kDefaultBlockSize * 64u;
            m_vh.nextCatalogId = kCnFirstUser;
            // TN1150: folderCount excludes the root folder.
            m_vh.folderCount = 0;
            m_vh.fileCount = 0;

            setSingleExtent(m_vh.allocationFile, kAbnAllocation, allocBlocks);

            const std::uint32_t extBlocks = kFormatExtentsNodes;
            setSingleExtent(m_vh.extentsFile, abnExtents, extBlocks);

            const std::uint32_t catBlocks = kFormatCatalogNodes;
            setSingleExtent(m_vh.catalogFile, abnCatalog, catBlocks);

            // The ms-os journal info block plus its data area become the startup
            // file, so those blocks are reachable from the volume header and
            // fsck_hfs does not see them as orphaned bitmap bits.
            setSingleExtent(m_vh.startupFile, abnJournalInfo, 1 + kFormatJournalBlocks);

            m_alloc.bind(&m_io, &m_vh.allocationFile, totalBlocks);
            const std::int32_t zr = m_alloc.zeroAll();
            if (zr != kFsOk)
            {
                return zr;
            }

            const std::int32_t sr = m_alloc.setRange(0, abnUserStart);
            if (sr != kFsOk)
            {
                return sr;
            }

            // TN1150 requires the blocks holding the volume header and the
            // alternate volume header to be permanently allocated.
            const std::int32_t sa = m_alloc.setRange(totalBlocks - 1, 1);
            if (sa != kFsOk)
            {
                return sa;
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
            ch.maxKeyLength = kCatalogKeyMaxLength;
            // totalNodes covers the whole fork; node 0 (header) and node 1 (root
            // leaf) are in use and the rest are free.
            ch.totalNodes = catBlocks;
            ch.freeNodes = catBlocks - 2;
            ch.clumpSize = kCatalogNodeSize;
            ch.btreeType = kBtreeTypeHfs;
            ch.keyCompareType = static_cast<std::uint8_t>(kHfsPlusHashKey);
            ch.attributes = kBtBigKeysMask | kBtVariableIndexKeysMask;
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

            // Extents overflow tree starts empty: header node only, no root, and
            // fixed-length keys. This is what newfs_hfs writes.
            m_extentsTree.bind(&m_io, &m_vh.extentsFile, m_extentsNodeBuf.data());
            BtHeader eh{};
            eh.depth = 0;
            eh.root = 0;
            eh.firstLeaf = 0;
            eh.lastLeaf = 0;
            eh.nodeSize = kCatalogNodeSize;
            eh.maxKeyLength = kExtentKeyMaxLength;
            eh.totalNodes = extBlocks;
            eh.freeNodes = extBlocks - 1;
            eh.clumpSize = kCatalogNodeSize;
            eh.btreeType = kBtreeTypeHfs;
            eh.keyCompareType = 0;
            eh.attributes = kBtBigKeysMask;
            const std::int32_t whExt = m_extentsTree.writeHeader(eh);
            if (whExt != kFsOk)
            {
                return whExt;
            }

            const std::int32_t bj = bindJournal();
            if (bj != kFsOk)
            {
                return bj;
            }
            const std::int32_t jn = m_journal.createEmpty();
            if (jn != kFsOk)
            {
                return jn;
            }

            m_catalogTree.setJournal(&m_journal);
            m_extentsTree.setJournal(&m_journal);
            m_extentMap.bindOverflowTree(&m_extentsTree);

            m_catalog.bind(&m_catalogTree, false);

            // TN1150: the root folder record key is (kHFSRootParentID, volume name)
            // and the root thread carries the same name. macOS reads the volume name
            // from these records, so an empty name makes the volume unnamed.
            std::array<std::uint16_t, kMaxUtf16Name> volName{};
            const std::uint16_t volNameLen = UnicodeConverter::utf8ToUtf16Be(
                kDefaultVolumeName, volName.data(), static_cast<std::uint16_t>(volName.size()));
            if (volNameLen == 0)
            {
                return kFsErrInvalid;
            }

            CatalogFolderRecord rootFolder{};
            rootFolder.folderId = kCnRootFolder;
            rootFolder.valence = 0;
            rootFolder.createDate = MacTime::now();
            rootFolder.contentModDate = rootFolder.createDate;
            rootFolder.attributeModDate = rootFolder.createDate;
            rootFolder.accessDate = rootFolder.createDate;
            rootFolder.textEncoding = kTextEncodingMacUnicode;

            std::array<std::uint8_t, kCatalogRecordMax> rec{};
            std::uint16_t recLen = 0;
            const std::int32_t er = Catalog::encodeFolderRecord(
                rootFolder, rec.data(), static_cast<std::uint16_t>(rec.size()), recLen);
            if (er != kFsOk)
            {
                return er;
            }

            std::array<std::uint8_t, kCatalogKeyMaxLength> key{};
            std::uint16_t keyLen = 0;
            const std::int32_t ek =
                Catalog::encodeCatalogKey(kCnRootParent, volName.data(), volNameLen, key.data(),
                                          static_cast<std::uint16_t>(key.size()), keyLen);
            if (ek != kFsOk)
            {
                return ek;
            }

            CatalogCompareCtx ctx{};
            ctx.caseSensitive = false;
            const std::int32_t ir = m_catalogTree.insert(key.data(), keyLen, rec.data(), recLen,
                                                         Catalog::catalogKeyCompare, &ctx);
            if (ir != kFsOk)
            {
                return ir;
            }

            CatalogThreadRecord rootThread{};
            rootThread.recordType = kCatalogFolderThreadRecord;
            rootThread.parentId = kCnRootParent;
            rootThread.nameLen = volNameLen;
            for (std::uint16_t i = 0; i < volNameLen; ++i)
            {
                rootThread.nameBe[i] = volName[i];
            }
            std::uint16_t tLen = 0;
            const std::int32_t et = Catalog::encodeThreadRecord(
                rootThread, rec.data(), static_cast<std::uint16_t>(rec.size()), tLen);
            if (et != kFsOk)
            {
                return et;
            }

            std::uint16_t threadKeyLen = 0;
            const std::int32_t etk =
                Catalog::encodeCatalogKey(kCnRootFolder, nullptr, 0, key.data(),
                                          static_cast<std::uint16_t>(key.size()), threadKeyLen);
            if (etk != kFsOk)
            {
                return etk;
            }

            const std::int32_t it = m_catalogTree.insert(key.data(), threadKeyLen, rec.data(), tLen,
                                                         Catalog::catalogKeyCompare, &ctx);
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
                if (m_vh.startupFile.extents[0].startBlock != abnJournalInfo ||
                    m_vh.catalogFile.extents[0].startBlock != abnCatalog ||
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
                    verify.totalNodes != catBlocks || verify.leafRecords != 2)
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
                const std::int32_t pr = m_catalog.resolveDirPath(parentPath, parent);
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

            if ((flags & (kFsRead | kFsWrite)) == 0)
            {
                return kFsErrInvalid;
            }

            const bool mutating =
                (flags & (kFsWrite | kFsCreate | kFsTrunc | kFsAppend)) != 0;
            if (m_readOnly && mutating)
            {
                return kFsErrReadOnly;
            }

            std::uint32_t cnid = 0;
            FileStat st{};
            const std::int32_t sr = m_catalog.statPath(path, st, cnid);
            if (sr != kFsOk)
            {
                if ((flags & kFsCreate) == 0 || sr != kFsErrNotFound)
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
                const std::int32_t ff = freeForkExtents(cnid, kForkTypeData, s.fork);
                if (ff != kFsOk)
                {
                    s.inUse = false;
                    return ff;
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

        std::int32_t HfsPlusVolume::growFork(ForkData &fork, std::uint32_t cnid,
                                             std::uint64_t newLogicalSize)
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
            std::uint32_t clumpBlocks = m_vh.dataClumpSize / blockSize;
            if (clumpBlocks == 0)
            {
                clumpBlocks = 1;
            }

            // Grow by whole clumps only once the fork is already clump-sized. Small
            // files then grow exactly, which matters on the 1 MiB class of media
            // where a 256 KiB clump per file exhausts the volume after a handful of
            // creates. Sequential growth is contiguous, so appendExtent coalesces it
            // into a single extent either way.
            std::uint32_t extra = extraNeeded;
            if (fork.totalBlocks >= clumpBlocks && extra < clumpBlocks)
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

            const std::int32_t ae =
                m_extentMap.appendExtentForFile(fork, cnid, kForkTypeData, start, extra);
            if (ae != kFsOk)
            {
                (void)m_alloc.clearRange(start, extra);
                m_vh.freeBlocks += extra;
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

            if ((s->flags & kFsRead) == 0)
            {
                return kFsErrInvalid;
            }

            if (s->position >= s->fork.logicalSize)
            {
                return 0;
            }

            const std::uint64_t remain = s->fork.logicalSize - s->position;
            const std::uint32_t toRead =
                static_cast<std::uint32_t>(std::min(static_cast<std::uint64_t>(count), remain));

            const std::int32_t rr =
                m_extentMap.readForkData(m_io, s->fork, s->cnid, kForkTypeData, s->position, buf,
                                         toRead);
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

            if ((s->flags & kFsWrite) == 0)
            {
                return kFsErrInvalid;
            }

            const std::uint64_t end = s->position + count;
            const std::int32_t gr = growFork(s->fork, s->cnid, end);
            if (gr != kFsOk)
            {
                return gr;
            }

            const std::int32_t wr =
                m_extentMap.writeForkData(m_io, s->fork, s->cnid, kForkTypeData, s->position, buf,
                                          count);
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

            CatalogLookupResult existing{};
            const std::int32_t lk = m_catalog.lookup(parent, name, existing);
            if (lk != kFsOk)
            {
                return lk;
            }
            if (isFileOpen(existing.cnid, parent, name))
            {
                return kFsErrBusy;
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

                const std::int32_t fd = freeForkExtents(fr.fileId, kForkTypeData, fr.dataFork);
                if (fd != kFsOk)
                {
                    (void)m_journal.abort();
                    return fd;
                }
                const std::int32_t frc =
                    freeForkExtents(fr.fileId, kForkTypeResource, fr.resourceFork);
                if (frc != kFsOk)
                {
                    (void)m_journal.abort();
                    return frc;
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

            CatalogLookupResult src{};
            const std::int32_t lk = m_catalog.lookup(oldParent, oldName, src);
            if (lk != kFsOk)
            {
                return lk;
            }

            if (src.recordType == kCatalogFolderRecord)
            {
                const std::int32_t cy = renameWouldCycle(src.cnid, newParent);
                if (cy != kFsOk)
                {
                    return cy;
                }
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

            // Keep open handles pointing at the renamed entry.
            for (auto &s : m_openFiles)
            {
                if (!s.inUse)
                {
                    continue;
                }
                const bool matchCnid = (src.cnid != 0 && s.cnid == src.cnid);
                const bool matchName =
                    (s.parentCnid == oldParent && std::strcmp(s.name.data(), oldName) == 0);
                if (!matchCnid && !matchName)
                {
                    continue;
                }
                s.parentCnid = newParent;
                s.name = {};
                const std::size_t nlen = std::strlen(newName);
                if (nlen >= kMaxPathLen)
                {
                    (void)m_journal.abort();
                    return kFsErrInvalid;
                }
                std::memcpy(s.name.data(), newName, nlen);
            }

            return m_journal.commit();
        }

        std::int32_t HfsPlusVolume::freeSpace(std::uint32_t &freeBytes)
        {
            if (!m_mounted)
            {
                return kFsErrNotMounted;
            }
            // Prefer the volume-header counter (O(1)); uint32 saturates above 4 GiB.
            const std::uint64_t bytes =
                static_cast<std::uint64_t>(m_vh.freeBlocks) * m_io.blockSize();
            freeBytes = bytes > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<std::uint32_t>(bytes);
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::opendir(const char *path)
        {
            if (!m_mounted)
            {
                return kFsErrNotMounted;
            }
            const std::int32_t ap = requireAbsolutePath(path);
            if (ap != kFsOk)
            {
                return ap;
            }

            std::uint32_t dirCnid = 0;
            const std::int32_t rd = m_catalog.resolveDirPath(path, dirCnid);
            if (rd != kFsOk)
            {
                return rd;
            }

            std::int32_t slot = -1;
            for (std::uint32_t i = 0; i < m_openDirs.size(); ++i)
            {
                if (!m_openDirs[i].inUse)
                {
                    slot = static_cast<std::int32_t>(i);
                    break;
                }
            }
            if (slot < 0)
            {
                return kFsErrNoHandle;
            }

            auto &d = m_openDirs[static_cast<std::uint32_t>(slot)];
            const std::int32_t od = m_catalog.openDir(dirCnid, d.cursor);
            if (od != kFsOk)
            {
                return od;
            }
            d.inUse = true;
            return slot;
        }

        std::int32_t HfsPlusVolume::readdir(std::int32_t dirHandle, DirEnt &out)
        {
            if (!m_mounted)
            {
                return kFsErrNotMounted;
            }
            if (dirHandle < 0 || static_cast<std::uint32_t>(dirHandle) >= m_openDirs.size())
            {
                return kFsErrNoHandle;
            }
            auto &d = m_openDirs[static_cast<std::uint32_t>(dirHandle)];
            if (!d.inUse)
            {
                return kFsErrNoHandle;
            }
            return m_catalog.readDir(d.cursor, out);
        }

        std::int32_t HfsPlusVolume::closedir(std::int32_t dirHandle)
        {
            if (dirHandle < 0 || static_cast<std::uint32_t>(dirHandle) >= m_openDirs.size())
            {
                return kFsErrNoHandle;
            }
            auto &d = m_openDirs[static_cast<std::uint32_t>(dirHandle)];
            if (!d.inUse)
            {
                return kFsErrNoHandle;
            }
            m_catalog.closeDir(d.cursor);
            d = {};
            return kFsOk;
        }

    }  // namespace hfsplus
}  // namespace fs
