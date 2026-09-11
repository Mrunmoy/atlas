#include "fs/hfsplus/HfsPlusVolume.h"

#include "fs/hfsplus/Endian.h"
#include "fs/hfsplus/FsCcmScratch.h"
#include "fs/hfsplus/HotFiles.h"
#include "fs/hfsplus/MacTime.h"

#include <algorithm>
#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        namespace
        {
            // CCM on STM32F4 (.fatfs_buf); plain BSS on host.
            alignas(4) std::array<std::uint8_t, kDecmpfsMaxUncompressed> g_decmpfsCache
                __attribute__((section(".fatfs_buf"), used));
            alignas(4) std::array<std::uint8_t, kCatalogNodeSize> g_hotFilesNodeBuf
                __attribute__((section(".fatfs_buf"), used));

            static constexpr std::uint32_t kAbnAllocation = 1;
            static constexpr std::uint64_t kHundredGb = 100ull * 1024ull * 1024ull * 1024ull;
            static constexpr std::uint64_t kMiB = 1024ull * 1024ull;
            static constexpr std::uint64_t kGiB = 1024ull * kMiB;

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
                    const std::uint32_t start = fork.extents[i].startBlock;
                    const std::uint32_t count = fork.extents[i].blockCount;
                    const std::uint32_t e = start + count;
                    if (e < start)
                    {
                        // A corrupted/crafted extent whose startBlock+blockCount
                        // wraps past UINT32_MAX must not be reported as a small,
                        // in-range end -- that would let a totalBlocks bound
                        // check downstream pass on wildly out-of-range input.
                        return 0xFFFFFFFFu;
                    }
                    if (e > end)
                    {
                        end = e;
                    }
                }
                return end;
            }

            // TN1150 metadata-zone contribution sum (bytes), excluding allocation bitmap
            // (caller adds the physical allocation-file size).
            std::uint64_t metadataZoneExtraBytes(std::uint64_t volBytes)
            {
                const std::uint64_t units = (volBytes / kHundredGb) + 1ull;

                std::uint64_t extentsBytes = 4ull * kMiB * units;
                if (extentsBytes > 128ull * kMiB)
                {
                    extentsBytes = 128ull * kMiB;
                }

                std::uint64_t journalBytes = 8ull * kMiB * units;
                if (journalBytes > 512ull * kMiB)
                {
                    journalBytes = 512ull * kMiB;
                }

                std::uint64_t catalogBytes = (volBytes / 1024ull) * 10ull;
                if (catalogBytes < kGiB)
                {
                    catalogBytes = kGiB;
                }

                std::uint64_t hotBytes = (volBytes / 1024ull) * 5ull;
                if (hotBytes < 10ull * kMiB)
                {
                    hotBytes = 10ull * kMiB;
                }
                if (hotBytes > 512ull * kMiB)
                {
                    hotBytes = 512ull * kMiB;
                }

                return extentsBytes + journalBytes + catalogBytes + hotBytes;
            }

            // Resolve symlink target against the link path's directory (one hop).
            // Rejects ".." components to keep path walking bounded on embedded.
            std::int32_t resolveSymlinkTargetAbs(const char *linkPath, const char *target,
                                                 char *out, std::uint32_t outMax)
            {
                if (linkPath == nullptr || target == nullptr || out == nullptr || outMax == 0)
                {
                    return kFsErrInvalid;
                }
                if (target[0] == '\0' || std::strlen(target) >= outMax)
                {
                    return kFsErrInvalid;
                }
                if (target[0] == '/')
                {
                    std::memcpy(out, target, std::strlen(target) + 1);
                    return kFsOk;
                }
                if (std::strstr(target, "..") != nullptr)
                {
                    return kFsErrInvalid;
                }

                const char *lastSlash = std::strrchr(linkPath, '/');
                if (lastSlash == nullptr)
                {
                    return kFsErrInvalid;
                }
                const std::size_t dirLen =
                    (lastSlash == linkPath) ? 1u : static_cast<std::size_t>(lastSlash - linkPath);
                const std::size_t tLen = std::strlen(target);
                if (dirLen + 1u + tLen >= outMax)
                {
                    return kFsErrInvalid;
                }
                std::memcpy(out, linkPath, dirLen);
                if (dirLen == 1)
                {
                    std::memcpy(out + 1, target, tLen + 1);
                }
                else
                {
                    out[dirLen] = '/';
                    std::memcpy(out + dirLen + 1, target, tLen + 1);
                }
                return kFsOk;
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
            // Contiguous Apple journal layout: JIB at journalInfoBlock, then
            // kFormatJournalBlocks of JNLx buffer (reserved in the bitmap).
            if (m_vh.journalInfoBlock != 0)
            {
                const std::uint32_t jEnd = m_vh.journalInfoBlock + 1 + kFormatJournalBlocks;
                if (jEnd > end)
                {
                    end = jEnd;
                }
            }
            return end;
        }

        void HfsPlusVolume::refreshMetadataZoneEnd()
        {
            const std::uint32_t metaEnd = firstUserAbn();
            const std::uint64_t volBytes =
                static_cast<std::uint64_t>(m_vh.totalBlocks) * m_vh.blockSize;
            const std::uint64_t allocBytes =
                static_cast<std::uint64_t>(m_vh.allocationFile.totalBlocks) * m_vh.blockSize;
            const std::uint64_t zoneBytes = allocBytes + metadataZoneExtraBytes(volBytes);
            std::uint32_t zoneBlocks =
                static_cast<std::uint32_t>((zoneBytes + m_vh.blockSize - 1) / m_vh.blockSize);

            // Clamp so small host-test volumes still keep user space; zone always
            // covers the packed metadata forks.
            const std::uint32_t maxZone =
                (m_vh.totalBlocks > 4) ? (m_vh.totalBlocks / 2u) : metaEnd;
            if (zoneBlocks > maxZone)
            {
                zoneBlocks = maxZone;
            }
            if (zoneBlocks < metaEnd)
            {
                zoneBlocks = metaEnd;
            }
            // Leave the final ABN for the alternate VH.
            if (zoneBlocks >= m_vh.totalBlocks)
            {
                zoneBlocks = (m_vh.totalBlocks > 1) ? (m_vh.totalBlocks - 1) : metaEnd;
            }
            m_metadataZoneEnd = zoneBlocks;
        }

        std::int32_t HfsPlusVolume::allocateCatalogId(std::uint32_t &outId)
        {
            // TN1150: wrap sets kAttrCatalogNodeIdsReused; when set, skip in-use CNIDs.
            constexpr std::uint32_t kMaxAttempts = 1024u * 1024u;
            for (std::uint32_t attempt = 0; attempt < kMaxAttempts; ++attempt)
            {
                if (m_vh.nextCatalogId < kCnFirstUser)
                {
                    m_vh.attributes |= kAttrCatalogNodeIdsReused;
                    m_vh.nextCatalogId = kCnFirstUser;
                }

                const std::uint32_t candidate = m_vh.nextCatalogId;
                if (m_vh.nextCatalogId == 0xFFFFFFFFu)
                {
                    m_vh.nextCatalogId = 0;
                }
                else
                {
                    ++m_vh.nextCatalogId;
                }
                if (m_vh.nextCatalogId < kCnFirstUser)
                {
                    m_vh.attributes |= kAttrCatalogNodeIdsReused;
                    m_vh.nextCatalogId = kCnFirstUser;
                }

                if ((m_vh.attributes & kAttrCatalogNodeIdsReused) == 0)
                {
                    outId = candidate;
                    return kFsOk;
                }

                CatalogThreadRecord tr{};
                const std::int32_t lt = m_catalog.lookupThread(candidate, tr);
                if (lt == kFsErrNotFound)
                {
                    outId = candidate;
                    return kFsOk;
                }
                if (lt != kFsOk)
                {
                    return lt;
                }
            }
            return kFsErrNoSpace;
        }

        std::int32_t HfsPlusVolume::spareBlock(std::uint32_t abn)
        {
            if (!m_mounted || m_readOnly)
            {
                return m_readOnly ? kFsErrReadOnly : kFsErrNotMounted;
            }
            if (abn == 0 || abn >= m_vh.totalBlocks - 1 || abn < firstUserAbn())
            {
                return kFsErrInvalid;
            }
            if (m_alloc.isUsed(abn))
            {
                return kFsErrInvalid;
            }

            const std::int32_t jb = m_journal.begin();
            if (jb != kFsOk)
            {
                return jb;
            }

            const std::int32_t sr = m_alloc.setRange(abn, 1);
            if (sr != kFsOk)
            {
                (void)m_journal.abort();
                return sr;
            }
            if (m_vh.freeBlocks > 0)
            {
                --m_vh.freeBlocks;
            }

            const std::int32_t be = m_extentMap.addBadBlockExtent(abn, 1);
            if (be != kFsOk)
            {
                (void)m_journal.abort();
                return be;
            }

            m_vh.attributes |= kAttrSparedBlocks;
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
            const std::int32_t wah = writeAlternateVolumeHeader();
            if (wah != kFsOk)
            {
                (void)m_journal.abort();
                return wah;
            }
            return m_journal.commit();
        }

        std::int32_t HfsPlusVolume::detectAndUnwrapHfsWrapper()
        {
            // Probe absolute disk offset 1024 (ignore any prior unwrap offset).
            m_io.bind(m_dev, kDefaultBlockSize, 0);

            std::array<std::uint8_t, kSectorSize> probe{};
            const std::int32_t rr = m_io.readBytes(kVolumeHeaderOffset, probe.data(), kSectorSize);
            if (rr != kFsOk)
            {
                return rr;
            }

            const std::uint16_t sig = loadBe16(probe.data() + kMdbSigOffset);
            if (sig == kSigHfsPlus || sig == kSigHfsX)
            {
                // Native HFS+/HFSX volume header at the usual offset.
                return kFsOk;
            }
            if (sig != kSigHfsMdb)
            {
                return kFsErrCorrupt;
            }

            const std::uint16_t embedSig = loadBe16(probe.data() + kMdbEmbedSigOffset);
            if (embedSig != kSigHfsPlus && embedSig != kSigHfsX)
            {
                return kFsErrCorrupt;
            }

            const std::uint32_t alBlkSiz = loadBe32(probe.data() + kMdbAlBlkSizOffset);
            const std::uint16_t alBlSt = loadBe16(probe.data() + kMdbAlBlStOffset);
            const std::uint16_t embedStart = loadBe16(probe.data() + kMdbEmbedExtentOffset);
            if (alBlkSiz == 0 || (alBlkSiz % kSectorSize) != 0)
            {
                return kFsErrCorrupt;
            }

            const std::uint64_t embedByteOffset = static_cast<std::uint64_t>(alBlSt) * kSectorSize +
                                                  static_cast<std::uint64_t>(embedStart) * alBlkSiz;
            m_io.bind(m_dev, kDefaultBlockSize, embedByteOffset);
            return kFsOk;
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
                                  void *vctx) -> bool
            {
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

            const std::int32_t fo = m_extentMap.forEachOverflowExtent(cnid, forkType, visit, &ctx);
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

            // Bound by the volume's actual folder count, not nextCatalogId: that
            // counter only ever grows (it never resets, even across deletions),
            // so on a long-lived or heavily soak-tested volume it can reach
            // into the millions while the real ancestor chain a valid tree can
            // ever produce is at most one hop per existing folder.
            std::uint32_t cur = newParent;
            for (std::uint32_t steps = 0; steps < m_vh.folderCount + 8u; ++steps)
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
            m_io.bind(dev, kDefaultBlockSize, 0);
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

        std::int32_t HfsPlusVolume::persistVolumeHeaderAt(std::uint64_t byteOffset)
        {
            if (m_journal.enabled() && m_journal.inTransaction())
            {
                const std::uint32_t bs = m_io.blockSize();
                if (bs == 0 || bs > kMaxAllocationBlockSize)
                {
                    return kFsErrCorrupt;
                }
                const std::uint32_t abn = static_cast<std::uint32_t>(byteOffset / bs);
                const std::uint32_t offInBlock = static_cast<std::uint32_t>(byteOffset % bs);
                if (offInBlock + kVolumeHeaderSize > bs)
                {
                    return kFsErrCorrupt;
                }

                const std::int32_t rr = m_io.readBlock(abn, m_blockScratch.data(), bs);
                if (rr != kFsOk)
                {
                    return rr;
                }
                encodeVolumeHeader(m_blockScratch.data() + offInBlock, m_vh);
                const std::int32_t lr = m_journal.logBlock(abn, m_blockScratch.data(), bs);
                if (lr != kFsOk)
                {
                    return lr;
                }
                // Home write deferred until Journal::commit() applies logged blocks.
                return kFsOk;
            }

            encodeVolumeHeader(m_blockScratch.data(), m_vh);
            return m_io.writeBytes(byteOffset, m_blockScratch.data(), kVolumeHeaderSize);
        }

        std::int32_t HfsPlusVolume::writeVolumeHeader()
        {
            m_vh.modifyDate = MacTime::now();
            return persistVolumeHeaderAt(kVolumeHeaderOffset);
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
            return persistVolumeHeaderAt(altOff);
        }

        std::int32_t HfsPlusVolume::bindJournal()
        {
            // Prefer Apple journal when the volume header says journaled.
            if ((m_vh.attributes & kAttrJournaled) != 0)
            {
                if (m_vh.journalInfoBlock == 0 || m_vh.journalInfoBlock >= m_vh.totalBlocks)
                {
                    return kFsErrCorrupt;
                }

                const std::int32_t ri =
                    m_io.readBlock(m_vh.journalInfoBlock, m_blockScratch.data(), m_io.blockSize());
                if (ri != kFsOk)
                {
                    return ri;
                }

                const std::uint32_t flags = loadBe32(m_blockScratch.data() + kJibFlagsOffset);
                if ((flags & kJiJournalInFsMask) == 0)
                {
                    // External journal: cannot bind; leave disabled (mount may go RO).
                    m_journal.bind(&m_io, 0, m_journalStaging.data(), 0, 0);
                    return kFsOk;
                }

                const std::uint64_t offset = loadBe64(m_blockScratch.data() + kJibOffsetOffset);
                const std::uint64_t size = loadBe64(m_blockScratch.data() + kJibSizeOffset);
                const std::uint64_t volBytes =
                    static_cast<std::uint64_t>(m_vh.totalBlocks) * m_vh.blockSize;
                // Hostile JIBs can claim an offset/size that wraps past the
                // volume end (or wraps uint64 entirely). Binding that would let
                // journal I/O land on the volume header / catalog via wrap.
                if (size < (kAppleJnlHdrSize + kAppleBlhdrSize + kSectorSize) ||
                    offset > volBytes || size > volBytes - offset)
                {
                    return kFsErrCorrupt;
                }
                m_journal.bindApple(&m_io, m_vh.journalInfoBlock, m_journalStaging.data(), offset,
                                    size);
                return kFsOk;
            }

            // Legacy ms-os JNL2 in startupFile (pre-M14 formats). Disabled when the
            // Apple journal is present or the startup fork has no JNL2 magic.
            const std::uint32_t infoAbn = m_vh.startupFile.extents[0].startBlock;
            const std::uint32_t blocks = m_vh.startupFile.extents[0].blockCount;
            // `infoAbn + blocks` would overflow in uint32_t arithmetic for a
            // corrupted/crafted infoAbn near UINT32_MAX, wrapping past the
            // totalBlocks check and binding the journal to a wildly
            // out-of-range block. Compare via subtraction instead.
            if (infoAbn == 0 || blocks < 2 || blocks > m_vh.totalBlocks ||
                infoAbn > m_vh.totalBlocks - blocks)
            {
                m_journal.bind(&m_io, 0, m_journalStaging.data(), 0, 0);
                return kFsOk;
            }

            m_journal.bind(&m_io, infoAbn, m_journalStaging.data(), infoAbn + 1, blocks - 1);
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
            m_attributes.bind(nullptr);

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

            if (m_vh.attributesFile.totalBlocks > 0)
            {
                m_attributesTree.bind(&m_io, &m_vh.attributesFile, m_attributesNodeBuf.data());
                BtHeader ah{};
                const std::int32_t atr = m_attributesTree.readHeader(ah);
                if (atr != kFsOk)
                {
                    return atr;
                }
                m_attributes.bind(&m_attributesTree);
            }

            // Honor on-disk compare type even if signature is still H+ (Mac quirks).
            const bool caseSensitive =
                (m_vh.signature == kSigHfsX) ||
                (ch.keyCompareType == static_cast<std::uint8_t>(kHfsPlusBinaryKey));
            m_catalog.bind(&m_catalogTree, caseSensitive);

            const std::int32_t jr = bindJournal();
            if (jr != kFsOk)
            {
                return jr;
            }
            m_catalogTree.setJournal(&m_journal);
            m_extentsTree.setJournal(&m_journal);
            m_attributesTree.setJournal(&m_journal);
            m_alloc.setJournal(&m_journal);
            m_catalogTree.setExtendHandler(&HfsPlusVolume::extendCatalogHandler, this);
            m_extentsTree.setExtendHandler(&HfsPlusVolume::extendExtentsHandler, this);
            m_attributesTree.setExtendHandler(&HfsPlusVolume::extendAttributesHandler, this);

            const std::int32_t ar = m_alloc.load();
            if (ar != kFsOk)
            {
                return ar;
            }

            const std::int32_t jr2 = m_journal.replay();
            if (jr2 != kFsOk)
            {
                // Dirty Apple journal we cannot replay: mount read-only rather than
                // refuse the volume. JNL2 replay failures remain hard errors.
                if (m_journal.mode() == JournalMode::Apple)
                {
                    m_readOnly = true;
                    return kFsOk;
                }
                return jr2;
            }
            return kFsOk;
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

            const std::int32_t ur = detectAndUnwrapHfsWrapper();
            if (ur != kFsOk)
            {
                return ur;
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
            m_io.bind(m_dev, m_vh.blockSize, m_io.volumeByteOffset());
            // Every subsequent read/write (B-tree nodes, extents, journal replay,
            // fork data) now trusts this bound instead of letting a corrupted
            // extent/journal entry resolve to an arbitrary out-of-range block.
            m_io.setTotalBlocks(m_vh.totalBlocks);

            // Validate the four core forks' own (untrusted, on-disk) extents
            // against totalBlocks before initModules() ever reads through them --
            // matches the range check bindJournal() already applies to
            // journalInfoBlock. A crafted/corrupted header with e.g.
            // catalogFile.extents[0].startBlock set far out of range otherwise
            // reaches the block-device layer with no defense from this layer.
            if (forkEndAbn(m_vh.catalogFile) > m_vh.totalBlocks ||
                forkEndAbn(m_vh.extentsFile) > m_vh.totalBlocks ||
                forkEndAbn(m_vh.attributesFile) > m_vh.totalBlocks ||
                forkEndAbn(m_vh.allocationFile) > m_vh.totalBlocks)
            {
                return kFsErrCorrupt;
            }

            m_readOnly = (m_vh.attributes & kAttrSoftwareLock) != 0;

            const std::int32_t im = initModules();
            if (im != kFsOk)
            {
                return im;
            }

            for (auto &s : m_openFiles)
            {
                s = {};
            }

            refreshMetadataZoneEnd();
            if (m_vh.nextAllocation < m_metadataZoneEnd)
            {
                m_vh.nextAllocation = m_metadataZoneEnd;
            }

            m_hotFilesFork = {};
            m_hotFilesCnid = 0;
            m_hotFilesBound = false;
            {
                CatalogLookupResult hotLr{};
                if (m_catalog.lookup(kCnRootFolder, kHotFilesFileName, hotLr) == kFsOk &&
                    hotLr.recordType == kCatalogFileRecord)
                {
                    CatalogFileRecord hotFr{};
                    if (Catalog::decodeFileRecord(hotLr.recordBuf, hotLr.recordLen, hotFr) == kFsOk)
                    {
                        m_hotFilesFork = hotFr.dataFork;
                        m_hotFilesCnid = hotFr.fileId;
                        m_hotFilesBound = true;

                        // Age HotFilesInfo.timeleft on each R/W mount (TN1150 recording window).
                        if (!m_readOnly)
                        {
                            BTree hotTree{};
                            hotTree.bind(&m_io, &m_hotFilesFork, g_hotFilesNodeBuf.data());
                            BtHeader hh{};
                            if (hotTree.readHeader(hh) == kFsOk && hotTree.readNode(0) == kFsOk)
                            {
                                HotFilesInfo info{};
                                decodeHotFilesInfo(g_hotFilesNodeBuf.data() + kBtHeaderDataOffset,
                                                   info);
                                if (info.magic == kHotFilesInfoMagic)
                                {
                                    if (info.timeleft > 0)
                                    {
                                        --info.timeleft;
                                    }
                                    else
                                    {
                                        info.timeleft = info.duration != 0
                                                            ? info.duration
                                                            : kHotFileDefaultDuration;
                                    }
                                    encodeHotFilesInfo(info, g_hotFilesNodeBuf.data() +
                                                                 kBtHeaderDataOffset);
                                    (void)hotTree.writeNode(0);
                                }
                            }
                        }
                    }
                }
            }

            // Hot-file recording window (VH finderInfo[5]/6]).
            if (!m_readOnly)
            {
                const std::uint32_t now = MacTime::now();
                if (m_vh.finderInfo[kFinderInfoHotFileStart] == 0)
                {
                    m_vh.finderInfo[kFinderInfoHotFileStart] = now;
                }
                m_vh.finderInfo[kFinderInfoHotFileEnd] = now;
            }

            // Clear the unmounted bit so a power cut is visible to the next mounter
            // (macOS treats a set bit as "cleanly unmounted, safe to write").
            const std::int32_t cf = setCleanFlag(false);
            if (cf != kFsOk)
            {
                return cf;
            }
            // Persist hot-file finderInfo even when the clean flag was already clear.
            if (!m_readOnly)
            {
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

            if (!m_readOnly)
            {
                m_vh.finderInfo[kFinderInfoHotFileEnd] = MacTime::now();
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

        std::int32_t HfsPlusVolume::format(bool caseSensitive, bool journaled,
                                           std::uint64_t embedByteOffset)
        {
            if (m_dev == nullptr)
            {
                return kFsErrInvalid;
            }

            const std::uint32_t sectorCount = m_dev->sectorCount();
            const std::uint64_t diskBytes = static_cast<std::uint64_t>(sectorCount) * kSectorSize;
            if (embedByteOffset >= diskBytes || (embedByteOffset % kSectorSize) != 0)
            {
                return kFsErrInvalid;
            }

            const std::uint64_t volBytes = diskBytes - embedByteOffset;
            if (volBytes < kMinVolumeBytes)
            {
                return kFsErrInvalid;
            }

            m_io.bind(m_dev, kDefaultBlockSize, embedByteOffset);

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
            const std::uint32_t abnAttributes = abnCatalog + kFormatCatalogNodes;
            const std::uint32_t abnJournalInfo = abnAttributes + kFormatAttributesNodes;
            const std::uint32_t abnJournalStart = abnJournalInfo + 1;
            const std::uint32_t abnHotFiles = abnJournalStart + kFormatJournalBlocks;
            const std::uint32_t abnUserStart = abnHotFiles + kFormatHotFilesNodes;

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
            m_vh.signature = caseSensitive ? kSigHfsX : kSigHfsPlus;
            m_vh.version = caseSensitive ? kVersionHfsX : kVersionHfsPlus;
            // kAttrUnmounted marks the volume cleanly closed. When journaled, also
            // set kAttrJournaled and point journalInfoBlock at the Apple JIB.
            m_vh.attributes = kAttrUnmounted;
            if (journaled)
            {
                m_vh.attributes |= kAttrJournaled;
                m_vh.journalInfoBlock = abnJournalInfo;
            }
            else
            {
                m_vh.journalInfoBlock = 0;
            }
            m_vh.lastMountedVersion = kMountVersionHfsPlus;
            m_vh.createDate = MacTime::now();
            m_vh.modifyDate = m_vh.createDate;
            m_vh.blockSize = kDefaultBlockSize;
            m_vh.totalBlocks = totalBlocks;
            m_io.setTotalBlocks(totalBlocks);
            // The final allocation block holds the alternate volume header, so it is
            // never available to files.
            m_vh.freeBlocks = totalBlocks - abnUserStart - 1;
            m_vh.dataClumpSize = kDefaultBlockSize * 64u;  // 256 KiB grow clumps
            m_vh.rsrcClumpSize = kDefaultBlockSize * 64u;
            m_vh.nextCatalogId = kCnFirstUser;
            // TN1150: folderCount excludes the root folder.
            m_vh.folderCount = 0;
            m_vh.fileCount = 0;
            // Catalog names are UTF-16 with textEncoding MacUnicode; bit 0 marks that
            // at least the MacRoman-compatible encoding slot has been used (TN1150).
            m_vh.encodingsBitmap = 1ull;
            // Hot-file recording times (finderInfo[5]/6]) start unset; mount stamps them.
            m_vh.finderInfo[kFinderInfoHotFileStart] = 0;
            m_vh.finderInfo[kFinderInfoHotFileEnd] = 0;

            setSingleExtent(m_vh.allocationFile, kAbnAllocation, allocBlocks);

            const std::uint32_t extBlocks = kFormatExtentsNodes;
            setSingleExtent(m_vh.extentsFile, abnExtents, extBlocks);

            const std::uint32_t catBlocks = kFormatCatalogNodes;
            setSingleExtent(m_vh.catalogFile, abnCatalog, catBlocks);

            const std::uint32_t attrBlocks = kFormatAttributesNodes;
            setSingleExtent(m_vh.attributesFile, abnAttributes, attrBlocks);

            // Startup file stays empty for Apple-journaled formats (blessed boot
            // content may be placed later). Unjournaled legacy keeps JNL2 in startupFile.
            if (!journaled)
            {
                setSingleExtent(m_vh.startupFile, abnJournalInfo, 1 + kFormatJournalBlocks);
            }

            // Metadata zone: pack forks at low ABNs; nextAllocation past the zone so
            // user data prefers high ABNs while metadata can still grow into free zone.
            refreshMetadataZoneEnd();
            m_vh.nextAllocation = m_metadataZoneEnd;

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
            ch.keyCompareType = caseSensitive ? static_cast<std::uint8_t>(kHfsPlusBinaryKey)
                                              : static_cast<std::uint8_t>(kHfsPlusHashKey);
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

            // Attributes tree: empty header only (variable keys, like catalog).
            m_attributesTree.bind(&m_io, &m_vh.attributesFile, m_attributesNodeBuf.data());
            BtHeader ah{};
            ah.depth = 0;
            ah.root = 0;
            ah.firstLeaf = 0;
            ah.lastLeaf = 0;
            ah.nodeSize = kCatalogNodeSize;
            ah.maxKeyLength = kAttrKeyMaxLength;
            ah.totalNodes = attrBlocks;
            ah.freeNodes = attrBlocks - 1;
            ah.clumpSize = kCatalogNodeSize;
            ah.btreeType = kBtreeTypeHfs;
            ah.keyCompareType = static_cast<std::uint8_t>(kHfsPlusBinaryKey);
            ah.attributes = kBtBigKeysMask | kBtVariableIndexKeysMask;
            const std::int32_t whAttr = m_attributesTree.writeHeader(ah);
            if (whAttr != kFsOk)
            {
                return whAttr;
            }

            if (journaled)
            {
                const std::uint64_t jOff =
                    static_cast<std::uint64_t>(abnJournalStart) * kDefaultBlockSize;
                const std::uint64_t jSize =
                    static_cast<std::uint64_t>(kFormatJournalBlocks) * kDefaultBlockSize;
                m_journal.bindApple(&m_io, abnJournalInfo, m_journalStaging.data(), jOff, jSize);
            }
            else
            {
                const std::int32_t bj = bindJournal();
                if (bj != kFsOk)
                {
                    return bj;
                }
            }
            const std::int32_t jn = m_journal.createEmpty();
            if (jn != kFsOk)
            {
                return jn;
            }

            m_catalogTree.setJournal(&m_journal);
            m_extentsTree.setJournal(&m_journal);
            m_attributesTree.setJournal(&m_journal);
            m_alloc.setJournal(&m_journal);
            m_catalogTree.setExtendHandler(&HfsPlusVolume::extendCatalogHandler, this);
            m_extentsTree.setExtendHandler(&HfsPlusVolume::extendExtentsHandler, this);
            m_attributesTree.setExtendHandler(&HfsPlusVolume::extendAttributesHandler, this);
            m_extentMap.bindOverflowTree(&m_extentsTree);
            m_attributes.bind(&m_attributesTree);

            m_catalog.bind(&m_catalogTree, caseSensitive);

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
            ctx.caseSensitive = caseSensitive;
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

            // TN1150 Hot Files File: empty B-tree living as ".hotfiles.btree" in root.
            // Blocks are reserved in the format bitmap (abnHotFiles..); do not allocate
            // from the user pool or the extents collide after a remount reload.
            {
                std::uint32_t hotId = 0;
                const std::int32_t aid = allocateCatalogId(hotId);
                if (aid != kFsOk)
                {
                    return aid;
                }
                ForkData hotFork{};
                setSingleExtent(hotFork, abnHotFiles, kFormatHotFilesNodes);
                hotFork.logicalSize = kCatalogNodeSize * kFormatHotFilesNodes;

                BTree hotTree{};
                hotTree.bind(&m_io, &hotFork, m_attributesNodeBuf.data());
                BtHeader hh{};
                hh.depth = 0;
                hh.root = 0;
                hh.nodeSize = kCatalogNodeSize;
                hh.maxKeyLength = kHotFileKeyLength;
                hh.totalNodes = kFormatHotFilesNodes;
                hh.freeNodes = kFormatHotFilesNodes - 1;
                hh.clumpSize = kCatalogNodeSize;
                hh.btreeType = kBtreeTypeHfs;
                hh.keyCompareType = static_cast<std::uint8_t>(kHfsPlusBinaryKey);
                hh.attributes = kBtBigKeysMask;
                const std::int32_t whHot = hotTree.writeHeader(hh);
                if (whHot != kFsOk)
                {
                    return whHot;
                }
                // Stamp HotFilesInfo into the header user-data record (TN1150 / Apple).
                {
                    const std::int32_t rn = hotTree.readNode(0);
                    if (rn != kFsOk)
                    {
                        return rn;
                    }
                    HotFilesInfo info{};
                    info.magic = kHotFilesInfoMagic;
                    info.version = 1;
                    info.duration = kHotFileDefaultDuration;
                    info.timebase = MacTime::now();
                    info.timeleft = kHotFileDefaultDuration;
                    info.threshold = kHotFileDefaultThreshold;
                    info.maxFileCount = kHotFileDefaultMaxFileCount;
                    encodeHotFilesInfo(info, m_attributesNodeBuf.data() + kBtHeaderDataOffset);
                    const std::int32_t wn = hotTree.writeNode(0);
                    if (wn != kFsOk)
                    {
                        return wn;
                    }
                }
                const std::int32_t cf =
                    m_catalog.createFile(kCnRootFolder, kHotFilesFileName, hotId, hotFork);
                if (cf != kFsOk)
                {
                    return cf;
                }
                ++m_vh.fileCount;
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
                if (journaled)
                {
                    if (m_vh.journalInfoBlock != abnJournalInfo ||
                        (m_vh.attributes & kAttrJournaled) == 0)
                    {
                        return kFsErrCorrupt;
                    }
                }
                else if (m_vh.startupFile.extents[0].startBlock != abnJournalInfo ||
                         m_vh.catalogFile.extents[0].startBlock != abnCatalog ||
                         m_vh.catalogFile.extents[0].blockCount != catBlocks)
                {
                    return kFsErrCorrupt;
                }

                if (m_vh.catalogFile.extents[0].startBlock != abnCatalog ||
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
                    verify.totalNodes != catBlocks || verify.leafRecords < 2)
                {
                    return kFsErrCorrupt;
                }
            }

            // Leave unmounted so callers (CLI / tests) always mount() through initModules.
            m_mounted = false;
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::formatWrapped(bool caseSensitive, bool journaled)
        {
            constexpr std::uint64_t kEmbedOff = 4096;
            constexpr std::uint32_t kWrapperAlBlkSiz = 4096;
            constexpr std::uint16_t kEmbedStartAbn = 1;

            const std::int32_t fr = format(caseSensitive, journaled, kEmbedOff);
            if (fr != kFsOk)
            {
                return fr;
            }

            // Classic HFS MDB at absolute byte 1024 describing the embedded HFS+.
            BlockIo absIo{};
            absIo.bind(m_dev, kDefaultBlockSize, 0);
            std::array<std::uint8_t, kSectorSize> mdb{};
            storeBe16(mdb.data() + kMdbSigOffset, kSigHfsMdb);
            storeBe32(mdb.data() + kMdbAlBlkSizOffset, kWrapperAlBlkSiz);
            storeBe16(mdb.data() + kMdbAlBlStOffset, 0);
            storeBe16(mdb.data() + kMdbEmbedSigOffset, caseSensitive ? kSigHfsX : kSigHfsPlus);
            storeBe16(mdb.data() + kMdbEmbedExtentOffset, kEmbedStartAbn);
            storeBe16(mdb.data() + kMdbEmbedExtentOffset + 2, 100);
            const std::int32_t wr = absIo.writeBytes(kVolumeHeaderOffset, mdb.data(), kSectorSize);
            if (wr != kFsOk)
            {
                return wr;
            }

            // Keep BlockIo aimed at the embedded volume for a subsequent mount().
            m_io.bind(m_dev, kDefaultBlockSize, kEmbedOff);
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

            const bool mutating = (flags & (kFsWrite | kFsCreate | kFsTrunc | kFsAppend)) != 0;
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

                std::uint32_t fileId = 0;
                const std::int32_t aid = allocateCatalogId(fileId);
                if (aid != kFsOk)
                {
                    return aid;
                }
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

            char openName[kMaxPathLen]{};
            std::uint32_t openParent = parent;
            std::memcpy(openName, name, std::strlen(name) + 1);
            bool hardLink = false;
            std::uint32_t dataParent = parent;
            char dataName[kMaxPathLen]{};
            std::memcpy(dataName, name, std::strlen(name) + 1);
            CatalogFileRecord dataFr = fr;

            // Symlink: follow one same-volume hop (absolute or relative to link dir).
            if (isSymLinkMode(fr.permissions.fileMode))
            {
                if (fr.dataFork.logicalSize == 0 || fr.dataFork.logicalSize >= kMaxPathLen)
                {
                    return kFsErrInvalid;
                }
                char target[kMaxPathLen]{};
                const std::uint32_t tlen = static_cast<std::uint32_t>(fr.dataFork.logicalSize);
                const std::int32_t rr =
                    m_extentMap.readForkData(m_io, fr.dataFork, fr.fileId, kForkTypeData, 0,
                                             reinterpret_cast<std::uint8_t *>(target), tlen);
                if (rr != kFsOk)
                {
                    return rr;
                }
                target[tlen] = '\0';

                char absTarget[kMaxPathLen]{};
                const std::int32_t rj =
                    resolveSymlinkTargetAbs(path, target, absTarget, kMaxPathLen);
                if (rj != kFsOk)
                {
                    return rj;
                }

                std::uint32_t tParent = 0;
                char tName[kMaxPathLen]{};
                CatalogFileRecord tFr{};
                const std::int32_t lf = loadFileAtPath(absTarget, tParent, tName, tFr);
                if (lf != kFsOk)
                {
                    return lf;
                }
                // Do not follow a second symlink; open the resolved catalog entry as-is.
                openParent = tParent;
                std::memcpy(openName, tName, std::strlen(tName) + 1);
                dataFr = tFr;
                cnid = tFr.fileId;
                parent = tParent;
                std::memcpy(name, tName, std::strlen(tName) + 1);
                fr = tFr;
            }

            if (isHardLinkFile(dataFr.userInfo))
            {
                CatalogFileRecord inodeFr{};
                std::uint32_t inodeParent = 0;
                char inodeName[kMaxPathLen]{};
                const std::int32_t rh =
                    resolveHardLinkTarget(dataFr, inodeFr, inodeParent, inodeName);
                if (rh != kFsOk)
                {
                    return rh;
                }
                hardLink = true;
                dataParent = inodeParent;
                std::memcpy(dataName, inodeName, std::strlen(inodeName) + 1);
                dataFr = inodeFr;
                cnid = inodeFr.fileId;
            }

            const bool wantRsrc = (flags & kFsRsrcFork) != 0;
            const std::uint8_t forkType = wantRsrc ? kForkTypeResource : kForkTypeData;

            auto &s = m_openFiles[static_cast<std::uint32_t>(slot)];
            s.inUse = true;
            s.cnid = cnid;
            s.parentCnid = openParent;
            s.name = {};
            const std::size_t nameLen = std::strlen(openName);
            if (nameLen >= kMaxPathLen)
            {
                s.inUse = false;
                return kFsErrInvalid;
            }

            std::memcpy(s.name.data(), openName, nameLen);
            s.hardLink = hardLink;
            s.dataParentCnid = dataParent;
            s.dataName = {};
            const std::size_t dlen = std::strlen(dataName);
            if (dlen >= kMaxPathLen)
            {
                s.inUse = false;
                return kFsErrInvalid;
            }
            std::memcpy(s.dataName.data(), dataName, dlen);
            s.resourceFork = wantRsrc;
            if (wantRsrc)
            {
                s.fork = dataFr.resourceFork;
                s.companionFork = dataFr.dataFork;
            }
            else
            {
                s.fork = dataFr.dataFork;
                s.companionFork = dataFr.resourceFork;
            }
            s.position = 0;
            s.flags = flags;
            s.dirty = false;
            s.compressed = false;
            s.compressedSize = 0;
            if ((flags & kFsTrunc) != 0)
            {
                // freeForkExtents() can delete records from the extents-overflow
                // B-tree, exactly like remove()'s identical call -- wrap it in
                // the same journal protection remove() uses, instead of leaving
                // it as the one un-journaled caller of this function.
                const std::int32_t jb = m_journal.begin();
                if (jb != kFsOk)
                {
                    s.inUse = false;
                    return jb;
                }
                const std::int32_t ff = freeForkExtents(cnid, forkType, s.fork);
                if (ff != kFsOk)
                {
                    (void)m_journal.abort();
                    s.inUse = false;
                    return ff;
                }
                // freeForkExtents() only dirties the allocation window; without
                // flush()+VH the commit would apply extents-overflow deletes
                // while leaving freed ABNs marked used (and nextCatalogId /
                // freeBlocks stale) until a later close(). Match remove().
                const std::int32_t af = m_alloc.flush();
                if (af != kFsOk)
                {
                    (void)m_journal.abort();
                    s.inUse = false;
                    return af;
                }
                const std::int32_t wh = writeVolumeHeader();
                if (wh != kFsOk)
                {
                    (void)m_journal.abort();
                    s.inUse = false;
                    return wh;
                }
                const std::int32_t jc = m_journal.commit();
                if (jc != kFsOk)
                {
                    s.inUse = false;
                    return jc;
                }
                s.fork = {};
                s.dirty = true;
            }

            if (!wantRsrc && (flags & kFsTrunc) == 0)
            {
                const std::int32_t dc = loadDecmpfsIntoSlot(s);
                if (dc != kFsOk && dc != kFsErrNotFound)
                {
                    s.inUse = false;
                    return dc;
                }
                if (dc == kFsOk)
                {
                    m_decmpfsOwner = slot;
                }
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
                std::int32_t up = kFsOk;
                const std::uint32_t updParent = s->hardLink ? s->dataParentCnid : s->parentCnid;
                const char *updName = s->hardLink ? s->dataName.data() : s->name.data();
                if (s->resourceFork)
                {
                    up = m_catalog.updateFileForks(updParent, updName, s->companionFork, &s->fork);
                }
                else
                {
                    up = m_catalog.updateFileFork(updParent, updName, s->fork);
                }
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
            else if (s->accessed && !m_readOnly)
            {
                // Refresh accessDate without rewriting forks.
                const std::uint32_t updParent = s->hardLink ? s->dataParentCnid : s->parentCnid;
                const char *updName = s->hardLink ? s->dataName.data() : s->name.data();
                CatalogLookupResult lr{};
                if (m_catalog.lookup(updParent, updName, lr) == kFsOk &&
                    lr.recordType == kCatalogFileRecord)
                {
                    CatalogFileRecord fr{};
                    if (Catalog::decodeFileRecord(lr.recordBuf, lr.recordLen, fr) == kFsOk)
                    {
                        const std::int32_t jb = m_journal.begin();
                        if (jb == kFsOk)
                        {
                            fr.accessDate = MacTime::now();
                            if (m_catalog.updateFileRecord(updParent, updName, fr) == kFsOk)
                            {
                                (void)m_journal.commit();
                            }
                            else
                            {
                                (void)m_journal.abort();
                            }
                        }
                    }
                }
            }

            s->inUse = false;
            s->dirty = false;
            s->accessed = false;
            s->compressed = false;
            s->compressedSize = 0;
            if (m_decmpfsOwner == handle)
            {
                m_decmpfsOwner = -1;
            }
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::growFork(ForkData &fork, std::uint32_t cnid,
                                             std::uint8_t forkType, std::uint64_t newLogicalSize)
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
            const std::uint32_t clumpBytes =
                (forkType == kForkTypeResource) ? m_vh.rsrcClumpSize : m_vh.dataClumpSize;
            std::uint32_t clumpBlocks = clumpBytes / blockSize;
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
            const bool metadataCnid = cnid == kCnExtentsFile || cnid == kCnCatalogFile ||
                                      cnid == kCnAllocationFile || cnid == kCnStartupFile ||
                                      cnid == kCnAttributesFile || cnid == kCnBadBlockFile;
            const std::uint32_t hint = metadataCnid ? firstUserAbn() : m_vh.nextAllocation;
            std::int32_t al = allocateBlocks(extra, hint, start);
            if (al != kFsOk && extra != extraNeeded)
            {
                // Fall back to exact need if a full clump is unavailable.
                extra = extraNeeded;
                al = allocateBlocks(extra, hint, start);
            }
            if (al != kFsOk)
            {
                return al;
            }
            if (!metadataCnid)
            {
                m_vh.nextAllocation = start + extra;
                if (m_vh.nextAllocation < m_metadataZoneEnd)
                {
                    m_vh.nextAllocation = m_metadataZoneEnd;
                }
            }

            const std::int32_t ae =
                m_extentMap.appendExtentForFile(fork, cnid, forkType, start, extra);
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

        std::int32_t HfsPlusVolume::extendBTreeFork(ForkData &fork, std::uint32_t cnid,
                                                    std::uint32_t addNodes, std::uint16_t nodeSize)
        {
            if (addNodes == 0 || nodeSize == 0)
            {
                return kFsErrInvalid;
            }

            const std::uint32_t currentNodes =
                static_cast<std::uint32_t>(fork.logicalSize / nodeSize);
            const std::uint64_t needBytes =
                static_cast<std::uint64_t>(currentNodes + addNodes) * nodeSize;
            return growFork(fork, cnid, kForkTypeData, needBytes);
        }

        std::int32_t HfsPlusVolume::extendCatalogHandler(void *ctx, std::uint32_t addNodes)
        {
            auto *self = static_cast<HfsPlusVolume *>(ctx);
            return self->extendBTreeFork(self->m_vh.catalogFile, kCnCatalogFile, addNodes,
                                         kCatalogNodeSize);
        }

        std::int32_t HfsPlusVolume::extendExtentsHandler(void *ctx, std::uint32_t addNodes)
        {
            auto *self = static_cast<HfsPlusVolume *>(ctx);
            return self->extendBTreeFork(self->m_vh.extentsFile, kCnExtentsFile, addNodes,
                                         kCatalogNodeSize);
        }

        std::int32_t HfsPlusVolume::extendAttributesHandler(void *ctx, std::uint32_t addNodes)
        {
            auto *self = static_cast<HfsPlusVolume *>(ctx);
            return self->extendBTreeFork(self->m_vh.attributesFile, kCnAttributesFile, addNodes,
                                         kCatalogNodeSize);
        }

        std::int32_t HfsPlusVolume::resolveXattrCnid(const char *path, std::uint32_t &outCnid)
        {
            outCnid = 0;
            if (!m_mounted)
            {
                return kFsErrNotMounted;
            }
            if (!m_attributes.isBound())
            {
                return kFsErrInvalid;
            }
            if (requireAbsolutePath(path) != kFsOk)
            {
                return kFsErrInvalid;
            }
            return m_catalog.resolvePath(path, outCnid);
        }

        std::int32_t HfsPlusVolume::allocateAttrFork(std::uint32_t byteSize, std::uint32_t fileId,
                                                     const char *utf8Name, ForkData &outFork)
        {
            outFork = {};
            if (byteSize == 0 || m_io.blockSize() == 0 || utf8Name == nullptr)
            {
                return kFsErrInvalid;
            }
            if (byteSize > kAttrForkDataMaxSize)
            {
                return kFsErrNoSpace;
            }

            const std::uint32_t bs = m_io.blockSize();
            const std::uint32_t needBlocks = (byteSize + bs - 1) / bs;

            std::array<Extent, 8> overflow{};
            std::uint32_t overflowCount = 0;
            std::uint32_t overflowStart = 0;
            std::uint32_t assigned = 0;

            auto flushOverflow = [&]() -> std::int32_t
            {
                if (overflowCount == 0)
                {
                    return kFsOk;
                }
                while (overflowCount < 8)
                {
                    overflow[overflowCount++] = {};
                }
                const std::int32_t se =
                    m_attributes.setAttrExtents(fileId, utf8Name, overflowStart, overflow);
                overflow = {};
                overflowCount = 0;
                return se;
            };

            auto pushExtent = [&](std::uint32_t start, std::uint32_t count) -> std::int32_t
            {
                const std::int32_t ae = ExtentMap::appendExtent(outFork, start, count);
                if (ae == kFsOk)
                {
                    assigned += count;
                    return kFsOk;
                }
                if (ae != kFsErrNoSpace)
                {
                    return ae;
                }
                // Inline descriptors full — spill to AttrExtents (startBlock > 0).
                if (overflowCount == 0)
                {
                    overflowStart = assigned;
                }
                if (overflowCount > 0)
                {
                    Extent &prev = overflow[overflowCount - 1];
                    if (prev.blockCount != 0 && prev.startBlock + prev.blockCount == start)
                    {
                        prev.blockCount += count;
                        assigned += count;
                        outFork.totalBlocks += count;
                        return kFsOk;
                    }
                }
                if (overflowCount == 8)
                {
                    const std::int32_t fo = flushOverflow();
                    if (fo != kFsOk)
                    {
                        return fo;
                    }
                    overflowStart = assigned;
                }
                overflow[overflowCount].startBlock = start;
                overflow[overflowCount].blockCount = count;
                ++overflowCount;
                assigned += count;
                outFork.totalBlocks += count;
                return kFsOk;
            };

            std::uint32_t remaining = needBlocks;
            while (remaining > 0)
            {
                std::uint32_t want = remaining;
                std::uint32_t start = 0;
                std::int32_t al = kFsErrDiskFull;
                while (want >= 1)
                {
                    al = allocateBlocks(want, m_vh.nextAllocation, start);
                    if (al == kFsOk)
                    {
                        break;
                    }
                    if (want == 1)
                    {
                        break;
                    }
                    want = want / 2;
                    if (want == 0)
                    {
                        want = 1;
                    }
                }
                if (al != kFsOk)
                {
                    (void)flushOverflow();
                    (void)freeAttrFork(fileId, utf8Name, outFork);
                    return al;
                }
                m_vh.nextAllocation = start + want;
                const std::int32_t pe = pushExtent(start, want);
                if (pe != kFsOk)
                {
                    (void)m_alloc.clearRange(start, want);
                    m_vh.freeBlocks += want;
                    (void)flushOverflow();
                    (void)freeAttrFork(fileId, utf8Name, outFork);
                    return pe;
                }
                remaining -= want;
            }

            const std::int32_t fo = flushOverflow();
            if (fo != kFsOk)
            {
                (void)freeAttrFork(fileId, utf8Name, outFork);
                return fo;
            }

            outFork.logicalSize = byteSize;
            outFork.clumpSize = bs;
            // totalBlocks already accounts for inline + overflow pushes.
            if (outFork.totalBlocks != needBlocks)
            {
                outFork.totalBlocks = needBlocks;
            }
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::resolveAttrAbn(const ForkData &fork, std::uint32_t fileId,
                                                   const char *utf8Name, std::uint32_t logicalBlock,
                                                   std::uint32_t &outAbn)
        {
            outAbn = 0;
            const std::int32_t ir = ExtentMap::resolve(fork, logicalBlock, outAbn);
            if (ir == kFsOk)
            {
                return kFsOk;
            }

            // Past inline descriptors: walk AttrExtents records in startBlock order.
            std::uint32_t covered = 0;
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                if (fork.extents[i].blockCount > UINT32_MAX - covered)
                {
                    return kFsErrCorrupt;
                }
                covered += fork.extents[i].blockCount;
            }
            if (logicalBlock < covered)
            {
                return ir;
            }

            std::uint32_t cursor = covered;
            while (cursor <= logicalBlock)
            {
                std::array<Extent, 8> extents{};
                bool found = false;
                const std::int32_t lk =
                    m_attributes.lookupAttrExtents(fileId, utf8Name, cursor, extents, found);
                if (lk != kFsOk)
                {
                    return lk;
                }
                if (!found)
                {
                    return kFsErrInvalid;
                }
                for (std::uint32_t i = 0; i < 8; ++i)
                {
                    if (extents[i].blockCount == 0)
                    {
                        break;
                    }
                    if (extents[i].blockCount > UINT32_MAX - cursor)
                    {
                        return kFsErrCorrupt;
                    }
                    if (logicalBlock >= cursor && logicalBlock < cursor + extents[i].blockCount)
                    {
                        const std::uint32_t delta = logicalBlock - cursor;
                        if (extents[i].startBlock > UINT32_MAX - delta)
                        {
                            return kFsErrCorrupt;
                        }
                        outAbn = extents[i].startBlock + delta;
                        return kFsOk;
                    }
                    cursor += extents[i].blockCount;
                }
                if (cursor == covered)
                {
                    return kFsErrCorrupt;
                }
                covered = cursor;
            }
            return kFsErrInvalid;
        }

        std::int32_t HfsPlusVolume::readAttrFork(const ForkData &fork, std::uint32_t fileId,
                                                 const char *utf8Name, std::uint8_t *buf,
                                                 std::uint32_t len)
        {
            if (buf == nullptr || len == 0)
            {
                return (buf == nullptr && len > 0) ? kFsErrInvalid : kFsOk;
            }
            const std::uint32_t bs = m_io.blockSize();
            std::uint32_t done = 0;
            while (done < len)
            {
                const std::uint32_t logical = done / bs;
                const std::uint32_t off = done % bs;
                const std::uint32_t chunk = std::min(bs - off, len - done);
                std::uint32_t abn = 0;
                const std::int32_t rr = resolveAttrAbn(fork, fileId, utf8Name, logical, abn);
                if (rr != kFsOk)
                {
                    return rr;
                }
                if (off == 0 && chunk == bs)
                {
                    const std::int32_t br = m_io.readBlock(abn, buf + done, bs);
                    if (br != kFsOk)
                    {
                        return br;
                    }
                }
                else
                {
                    auto &scratch = fsIoScratch();
                    const std::int32_t br = m_io.readBlock(abn, scratch.data(), bs);
                    if (br != kFsOk)
                    {
                        return br;
                    }
                    std::memcpy(buf + done, scratch.data() + off, chunk);
                }
                done += chunk;
            }
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::writeAttrFork(ForkData &fork, std::uint32_t fileId,
                                                  const char *utf8Name, const std::uint8_t *buf,
                                                  std::uint32_t len)
        {
            if (buf == nullptr || len == 0)
            {
                return (buf == nullptr && len > 0) ? kFsErrInvalid : kFsOk;
            }
            const std::uint32_t bs = m_io.blockSize();
            std::uint32_t done = 0;
            while (done < len)
            {
                const std::uint32_t logical = done / bs;
                const std::uint32_t off = done % bs;
                const std::uint32_t chunk = std::min(bs - off, len - done);
                std::uint32_t abn = 0;
                const std::int32_t rr = resolveAttrAbn(fork, fileId, utf8Name, logical, abn);
                if (rr != kFsOk)
                {
                    return rr;
                }
                if (off == 0 && chunk == bs)
                {
                    const std::int32_t bw = m_io.writeBlock(abn, buf + done, bs);
                    if (bw != kFsOk)
                    {
                        return bw;
                    }
                }
                else
                {
                    auto &scratch = fsIoScratch();
                    const std::int32_t br = m_io.readBlock(abn, scratch.data(), bs);
                    if (br != kFsOk)
                    {
                        return br;
                    }
                    std::memcpy(scratch.data() + off, buf + done, chunk);
                    const std::int32_t bw = m_io.writeBlock(abn, scratch.data(), bs);
                    if (bw != kFsOk)
                    {
                        return bw;
                    }
                }
                done += chunk;
            }
            if (len > fork.logicalSize)
            {
                fork.logicalSize = len;
            }
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::freeAttrFork(std::uint32_t fileId, const char *utf8Name,
                                                 const ForkData &fork)
        {
            const std::int32_t fi = freeInlineForkExtents(fork);
            if (fi != kFsOk)
            {
                return fi;
            }

            std::uint32_t covered = 0;
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                covered += fork.extents[i].blockCount;
            }
            std::uint32_t cursor = covered;
            while (cursor < fork.totalBlocks)
            {
                std::array<Extent, 8> extents{};
                bool found = false;
                const std::int32_t lk =
                    m_attributes.lookupAttrExtents(fileId, utf8Name, cursor, extents, found);
                if (lk != kFsOk)
                {
                    return lk;
                }
                if (!found)
                {
                    break;
                }
                std::uint32_t advanced = 0;
                for (std::uint32_t i = 0; i < 8; ++i)
                {
                    if (extents[i].blockCount == 0)
                    {
                        break;
                    }
                    const std::int32_t cr =
                        m_alloc.clearRange(extents[i].startBlock, extents[i].blockCount);
                    if (cr != kFsOk)
                    {
                        return cr;
                    }
                    m_vh.freeBlocks += extents[i].blockCount;
                    advanced += extents[i].blockCount;
                }
                if (advanced == 0)
                {
                    break;
                }
                cursor += advanced;
            }
            return m_attributes.removeAttrExtents(fileId, utf8Name);
        }

        std::int32_t HfsPlusVolume::loadDecmpfsIntoSlot(OpenSlot &slot)
        {
            std::array<std::uint8_t, kAttrInlineMaxSize> attr{};
            const std::int32_t need = m_attributes.get(slot.cnid, kDecmpfsXattrName, nullptr, 0);
            if (need == kFsErrNotFound)
            {
                return kFsErrNotFound;
            }
            if (need < 0)
            {
                return need;
            }
            if (m_decmpfsOwner >= 0)
            {
                return kFsErrBusy;
            }
            if (static_cast<std::uint32_t>(need) > attr.size())
            {
                return kFsErrInvalid;
            }
            const std::int32_t got = m_attributes.get(slot.cnid, kDecmpfsXattrName, attr.data(),
                                                      static_cast<std::uint32_t>(need));
            if (got < 0)
            {
                return got;
            }

            DecmpfsHeader hdr{};
            const std::int32_t ph =
                parseDecmpfsHeader(attr.data(), static_cast<std::uint32_t>(got), hdr);
            if (ph != kFsOk)
            {
                return ph;
            }

            std::int32_t n = kFsErrInvalid;
            if (decmpfsTypeIsInline(hdr.compressionType))
            {
                n = decompressDecmpfsInline(attr.data(), static_cast<std::uint32_t>(got),
                                            g_decmpfsCache.data(),
                                            static_cast<std::uint32_t>(g_decmpfsCache.size()));
            }
            else if (decmpfsTypeIsResource(hdr.compressionType))
            {
                // Resource-fork payload: stage compressed bytes in the catalog
                // node buffer (idle during this path), then expand into cache.
                const std::uint64_t rsrcSize = slot.companionFork.logicalSize;
                if (rsrcSize == 0 || rsrcSize > m_catalogNodeBuf.size())
                {
                    return kFsErrInvalid;
                }
                const std::uint32_t rsrcLen = static_cast<std::uint32_t>(rsrcSize);
                const std::int32_t rr =
                    m_extentMap.readForkData(m_io, slot.companionFork, slot.cnid, kForkTypeResource,
                                             0, m_catalogNodeBuf.data(), rsrcLen);
                if (rr != kFsOk)
                {
                    return rr;
                }
                n = decompressDecmpfsResource(
                    hdr.compressionType, hdr.uncompressedSize, m_catalogNodeBuf.data(), rsrcLen,
                    g_decmpfsCache.data(), static_cast<std::uint32_t>(g_decmpfsCache.size()));
            }
            if (n < 0)
            {
                return n;
            }
            slot.compressed = true;
            slot.compressedSize = static_cast<std::uint32_t>(n);
            slot.fork.logicalSize = static_cast<std::uint64_t>(n);
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::recordHotFileAccess(std::uint32_t cnid, std::uint8_t forkType)
        {
            if (m_readOnly)
            {
                return kFsErrReadOnly;
            }
            if (!m_hotFilesBound || cnid < kCnFirstUser || cnid == m_hotFilesCnid)
            {
                return kFsErrInvalid;
            }

            const std::int32_t jb = m_journal.begin();
            if (jb != kFsOk)
            {
                return jb;
            }

            BTree hotTree{};
            hotTree.bind(&m_io, &m_hotFilesFork, g_hotFilesNodeBuf.data());
            hotTree.setJournal(&m_journal);
            BtHeader hh{};
            const std::int32_t rh = hotTree.readHeader(hh);
            if (rh != kFsOk)
            {
                (void)m_journal.abort();
                return rh;
            }

            std::uint8_t threadKey[kHotFileKeyLength]{};
            encodeHotFileKey(forkType, kHotFileLookupTag, cnid, threadKey);
            std::uint32_t nodeNum = 0;
            std::uint16_t recIdx = 0;
            bool found = false;
            const std::int32_t sr = hotTree.search(threadKey, kHotFileKeyLength, hotFileKeyCompare,
                                                   nullptr, nodeNum, recIdx, found);
            if (sr != kFsOk)
            {
                (void)m_journal.abort();
                return sr;
            }
            if (found)
            {
                // Re-access: bump temperature (remove old hot key, insert new, update thread).
                std::uint16_t dataLen = 0;
                const std::uint8_t *data = hotTree.recordData(recIdx, dataLen);
                if (data == nullptr || dataLen < 4)
                {
                    (void)m_journal.abort();
                    return kFsErrCorrupt;
                }
                std::uint32_t temp = loadBe32(data);
                if (temp < 0xFFFFFFFEu)
                {
                    ++temp;
                }
                std::uint8_t oldHotKey[kHotFileKeyLength]{};
                encodeHotFileKey(forkType, loadBe32(data), cnid, oldHotKey);
                (void)hotTree.remove(oldHotKey, kHotFileKeyLength, hotFileKeyCompare, nullptr);

                std::uint8_t tempBe[4]{};
                storeBe32(tempBe, temp);
                std::uint8_t hotKey[kHotFileKeyLength]{};
                encodeHotFileKey(forkType, temp, cnid, hotKey);
                const std::int32_t ih = hotTree.insert(hotKey, kHotFileKeyLength, tempBe, 4,
                                                       hotFileKeyCompare, nullptr);
                if (ih != kFsOk && ih != kFsErrExists)
                {
                    (void)m_journal.abort();
                    return ih;
                }
                const std::int32_t rp = hotTree.replaceRecordData(
                    threadKey, kHotFileKeyLength, tempBe, 4, hotFileKeyCompare, nullptr);
                if (rp != kFsOk)
                {
                    (void)m_journal.abort();
                    return rp;
                }
                return m_journal.commit();
            }

            std::uint8_t tempBe[4]{};
            storeBe32(tempBe, kHotFileMinTemperature);
            const std::int32_t it =
                hotTree.insert(threadKey, kHotFileKeyLength, tempBe, 4, hotFileKeyCompare, nullptr);
            if (it != kFsOk)
            {
                (void)m_journal.abort();
                return it;
            }
            std::uint8_t hotKey[kHotFileKeyLength]{};
            encodeHotFileKey(forkType, kHotFileMinTemperature, cnid, hotKey);
            const std::int32_t ih =
                hotTree.insert(hotKey, kHotFileKeyLength, tempBe, 4, hotFileKeyCompare, nullptr);
            if (ih != kFsOk && ih != kFsErrExists)
            {
                (void)m_journal.abort();
                return ih;
            }
            return m_journal.commit();
        }

        std::int32_t HfsPlusVolume::listxattr(const char *path, char *buf, std::uint32_t bufSize)
        {
            std::uint32_t cnid = 0;
            const std::int32_t rp = resolveXattrCnid(path, cnid);
            if (rp != kFsOk)
            {
                return rp;
            }
            return m_attributes.list(cnid, buf, bufSize);
        }

        std::int32_t HfsPlusVolume::getxattr(const char *path, const char *name, std::uint8_t *buf,
                                             std::uint32_t bufSize)
        {
            std::uint32_t cnid = 0;
            const std::int32_t rp = resolveXattrCnid(path, cnid);
            if (rp != kFsOk)
            {
                return rp;
            }

            std::uint32_t recType = 0;
            ForkData fork{};
            const std::int32_t ir = m_attributes.inspect(cnid, name, recType, fork);
            if (ir != kFsOk)
            {
                return ir;
            }

            if (recType == kAttrRecForkData)
            {
                if (bufSize == 0 || buf == nullptr)
                {
                    return static_cast<std::int32_t>(fork.logicalSize);
                }
                if (bufSize < fork.logicalSize)
                {
                    return kFsErrNoSpace;
                }
                if (fork.logicalSize == 0)
                {
                    return 0;
                }
                const std::int32_t rr = readAttrFork(fork, cnid, name, buf,
                                                     static_cast<std::uint32_t>(fork.logicalSize));
                if (rr != kFsOk)
                {
                    return rr;
                }
                return static_cast<std::int32_t>(fork.logicalSize);
            }

            return m_attributes.get(cnid, name, buf, bufSize);
        }

        std::int32_t HfsPlusVolume::setxattr(const char *path, const char *name,
                                             const std::uint8_t *buf, std::uint32_t bufSize)
        {
            if (m_readOnly)
            {
                return kFsErrReadOnly;
            }
            if (bufSize > 0 && buf == nullptr)
            {
                return kFsErrInvalid;
            }
            std::uint32_t cnid = 0;
            const std::int32_t rp = resolveXattrCnid(path, cnid);
            if (rp != kFsOk)
            {
                return rp;
            }

            std::uint32_t oldType = 0;
            ForkData oldFork{};
            bool hadOld = false;
            {
                const std::int32_t ir = m_attributes.inspect(cnid, name, oldType, oldFork);
                if (ir == kFsOk)
                {
                    hadOld = true;
                }
                else if (ir != kFsErrNotFound)
                {
                    return ir;
                }
            }

            const std::int32_t jb = m_journal.begin();
            if (jb != kFsOk)
            {
                return jb;
            }

            if (hadOld && oldType == kAttrRecForkData)
            {
                const std::int32_t fr = freeAttrFork(cnid, name, oldFork);
                if (fr != kFsOk)
                {
                    (void)m_journal.abort();
                    return fr;
                }
            }

            ForkData newFork{};
            std::int32_t sx = kFsOk;
            if (bufSize <= kAttrInlineMaxSize)
            {
                sx = m_attributes.set(cnid, name, buf, bufSize);
            }
            else
            {
                sx = allocateAttrFork(bufSize, cnid, name, newFork);
                if (sx == kFsOk)
                {
                    sx = writeAttrFork(newFork, cnid, name, buf, bufSize);
                }
                if (sx == kFsOk)
                {
                    sx = m_attributes.setForkData(cnid, name, newFork);
                }
                if (sx != kFsOk && newFork.totalBlocks != 0)
                {
                    (void)freeAttrFork(cnid, name, newFork);
                }
            }
            if (sx != kFsOk)
            {
                (void)m_journal.abort();
                return sx;
            }

            // Reflect attribute presence in the catalog file flags (TN1150 / Apple).
            {
                std::uint32_t parent = 0;
                char fname[kMaxPathLen]{};
                CatalogFileRecord fr{};
                if (loadFileAtPath(path, parent, fname, fr) == kFsOk)
                {
                    std::uint32_t updParent = parent;
                    char updName[kMaxPathLen]{};
                    std::memcpy(updName, fname, std::strlen(fname) + 1);
                    CatalogFileRecord *target = &fr;
                    CatalogFileRecord inodeFr{};
                    if (isHardLinkFile(fr.userInfo))
                    {
                        std::uint32_t inodeParent = 0;
                        if (resolveHardLinkTarget(fr, inodeFr, inodeParent, updName) == kFsOk)
                        {
                            updParent = inodeParent;
                            target = &inodeFr;
                        }
                    }
                    target->flags |= kCatalogHasAttributesMask;
                    if (name != nullptr && std::strcmp(name, kAclSecurityXattrName) == 0)
                    {
                        target->flags |= kCatalogHasSecurityMask;
                    }
                    target->attributeModDate = MacTime::now();
                    const std::int32_t uf = m_catalog.updateFileRecord(updParent, updName, *target);
                    if (uf != kFsOk)
                    {
                        (void)m_journal.abort();
                        return uf;
                    }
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

        std::int32_t HfsPlusVolume::removexattr(const char *path, const char *name)
        {
            if (m_readOnly)
            {
                return kFsErrReadOnly;
            }
            std::uint32_t cnid = 0;
            const std::int32_t rp = resolveXattrCnid(path, cnid);
            if (rp != kFsOk)
            {
                return rp;
            }

            std::uint32_t recType = 0;
            ForkData fork{};
            const std::int32_t ir = m_attributes.inspect(cnid, name, recType, fork);
            if (ir != kFsOk)
            {
                return ir;
            }

            const std::int32_t jb = m_journal.begin();
            if (jb != kFsOk)
            {
                return jb;
            }
            const std::int32_t rx = m_attributes.remove(cnid, name);
            if (rx != kFsOk)
            {
                (void)m_journal.abort();
                return rx;
            }
            if (recType == kAttrRecForkData)
            {
                const std::int32_t fr = freeAttrFork(cnid, name, fork);
                if (fr != kFsOk)
                {
                    (void)m_journal.abort();
                    return fr;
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

        std::int32_t HfsPlusVolume::setAclBlob(const char *path, const std::uint8_t *buf,
                                               std::uint32_t bufSize)
        {
            return setxattr(path, kAclSecurityXattrName, buf, bufSize);
        }

        std::int32_t HfsPlusVolume::getAclBlob(const char *path, std::uint8_t *buf,
                                               std::uint32_t bufSize)
        {
            return getxattr(path, kAclSecurityXattrName, buf, bufSize);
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

            if (s->compressed)
            {
                if (m_decmpfsOwner < 0)
                {
                    return kFsErrInvalid;
                }
                std::memcpy(buf, g_decmpfsCache.data() + static_cast<std::size_t>(s->position),
                            toRead);
                s->position += toRead;
                if (!m_readOnly)
                {
                    s->accessed = true;
                    (void)recordHotFileAccess(s->cnid, kForkTypeData);
                }
                return static_cast<std::int32_t>(toRead);
            }

            const std::uint8_t forkType = s->resourceFork ? kForkTypeResource : kForkTypeData;
            const std::int32_t rr = m_extentMap.readForkData(m_io, s->fork, s->cnid, forkType,
                                                             s->position, buf, toRead);
            if (rr != kFsOk)
            {
                return rr;
            }
            s->position += toRead;
            if (!m_readOnly)
            {
                s->accessed = true;
                (void)recordHotFileAccess(s->cnid, forkType);
            }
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

            // Writes always store uncompressed data forks; refuse in-place rewrite of
            // a decmpfs-backed open (caller should trunc/create without the xattr).
            if (s->compressed)
            {
                return kFsErrInvalid;
            }

            const std::uint8_t forkType = s->resourceFork ? kForkTypeResource : kForkTypeData;
            const std::uint64_t end = s->position + count;

            // growFork() can allocate blocks and insert into the extents-overflow
            // B-tree once the fork exceeds its 8 inline extents. Keep grow + data
            // write + bitmap flush + VH in one transaction so a crash cannot
            // apply overflow inserts without the matching allocation bits, and
            // so a failed write after grow does not leave committed metadata
            // without a dirty catalog fork.
            const ForkData forkSnap = s->fork;
            const std::uint32_t freeSnap = m_vh.freeBlocks;
            const std::uint32_t nextAllocSnap = m_vh.nextAllocation;

            const std::int32_t jb = m_journal.begin();
            if (jb != kFsOk)
            {
                return jb;
            }

            const std::int32_t gr = growFork(s->fork, s->cnid, forkType, end);
            if (gr != kFsOk)
            {
                (void)m_journal.abort();
                return gr;
            }

            const std::int32_t wr = m_extentMap.writeForkData(m_io, s->fork, s->cnid, forkType,
                                                              s->position, buf, count);
            if (wr != kFsOk)
            {
                (void)m_journal.abort();
                s->fork = forkSnap;
                m_vh.freeBlocks = freeSnap;
                m_vh.nextAllocation = nextAllocSnap;
                m_alloc.discardWindow();
                BtHeader eh{};
                (void)m_extentsTree.readHeader(eh);
                return wr;
            }

            const std::int32_t af = m_alloc.flush();
            if (af != kFsOk)
            {
                (void)m_journal.abort();
                s->fork = forkSnap;
                m_vh.freeBlocks = freeSnap;
                m_vh.nextAllocation = nextAllocSnap;
                m_alloc.discardWindow();
                BtHeader eh{};
                (void)m_extentsTree.readHeader(eh);
                return af;
            }
            const std::int32_t wh = writeVolumeHeader();
            if (wh != kFsOk)
            {
                (void)m_journal.abort();
                s->fork = forkSnap;
                m_vh.freeBlocks = freeSnap;
                m_vh.nextAllocation = nextAllocSnap;
                m_alloc.discardWindow();
                BtHeader eh{};
                (void)m_extentsTree.readHeader(eh);
                return wh;
            }
            const std::int32_t jc = m_journal.commit();
            if (jc != kFsOk)
            {
                return jc;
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
            const std::int32_t sr = m_catalog.statPath(path, out, cnid);
            if (sr != kFsOk)
            {
                return sr;
            }
            if ((out.attributes & kAttrDirectory) != 0)
            {
                return kFsOk;
            }

            std::uint32_t parent = 0;
            char name[kMaxPathLen]{};
            const std::int32_t pn = parentAndName(path, parent, name);
            if (pn != kFsOk)
            {
                return pn;
            }
            CatalogLookupResult lr{};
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
            std::uint32_t sizeCnid = fr.fileId;
            if (isHardLinkFile(fr.userInfo))
            {
                CatalogFileRecord inodeFr{};
                std::uint32_t inodeParent = 0;
                char inodeName[kMaxPathLen]{};
                const std::int32_t rh = resolveHardLinkTarget(fr, inodeFr, inodeParent, inodeName);
                if (rh != kFsOk)
                {
                    return rh;
                }
                out.size = static_cast<std::uint32_t>(inodeFr.dataFork.logicalSize);
                out.mode = inodeFr.permissions.fileMode;
                out.uid = inodeFr.permissions.ownerId;
                out.gid = inodeFr.permissions.groupId;
                sizeCnid = inodeFr.fileId;
            }

            // Prefer decmpfs uncompressed size when the attribute is present.
            const std::int32_t need = m_attributes.get(sizeCnid, kDecmpfsXattrName, nullptr, 0);
            if (need >= static_cast<std::int32_t>(kDecmpfsHeaderSize) &&
                static_cast<std::uint32_t>(need) <= kAttrInlineMaxSize)
            {
                std::array<std::uint8_t, kAttrInlineMaxSize> attr{};
                const std::int32_t gx = m_attributes.get(sizeCnid, kDecmpfsXattrName, attr.data(),
                                                         static_cast<std::uint32_t>(need));
                if (gx >= static_cast<std::int32_t>(kDecmpfsHeaderSize))
                {
                    DecmpfsHeader hdr{};
                    if (parseDecmpfsHeader(attr.data(), static_cast<std::uint32_t>(gx), hdr) ==
                        kFsOk)
                    {
                        out.size = static_cast<std::uint32_t>(hdr.uncompressedSize);
                    }
                }
            }
            return kFsOk;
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

            std::uint32_t folderId = 0;
            const std::int32_t aid = allocateCatalogId(folderId);
            if (aid != kFsOk)
            {
                return aid;
            }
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

                if (isHardLinkFile(fr.userInfo))
                {
                    CatalogFileRecord inodeFr{};
                    std::uint32_t inodeParent = 0;
                    char inodeName[kMaxPathLen]{};
                    const std::int32_t rh =
                        resolveHardLinkTarget(fr, inodeFr, inodeParent, inodeName);
                    if (rh != kFsOk)
                    {
                        (void)m_journal.abort();
                        return rh;
                    }

                    std::uint32_t linkCount = inodeFr.permissions.special;
                    if (linkCount > 0)
                    {
                        --linkCount;
                    }
                    inodeFr.permissions.special = linkCount;
                    inodeFr.attributeModDate = MacTime::now();

                    if (linkCount == 0)
                    {
                        const std::int32_t fd =
                            freeForkExtents(inodeFr.fileId, kForkTypeData, inodeFr.dataFork);
                        if (fd != kFsOk)
                        {
                            (void)m_journal.abort();
                            return fd;
                        }
                        const std::int32_t frc = freeForkExtents(inodeFr.fileId, kForkTypeResource,
                                                                 inodeFr.resourceFork);
                        if (frc != kFsOk)
                        {
                            (void)m_journal.abort();
                            return frc;
                        }
                        (void)m_attributes.remove(inodeFr.fileId, kFirstLinkXattrName);
                        const std::int32_t ri = m_catalog.remove(inodeParent, inodeName, nullptr);
                        if (ri != kFsOk)
                        {
                            (void)m_journal.abort();
                            return ri;
                        }
                        if (m_vh.fileCount > 0)
                        {
                            --m_vh.fileCount;
                        }
                    }
                    else
                    {
                        const std::int32_t ui =
                            m_catalog.updateFileRecord(inodeParent, inodeName, inodeFr);
                        if (ui != kFsOk)
                        {
                            (void)m_journal.abort();
                            return ui;
                        }
                    }

                    if (m_vh.fileCount > 0)
                    {
                        --m_vh.fileCount;
                    }
                }
                else
                {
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

            // Renaming a path to itself is a harmless no-op per POSIX rename()
            // semantics, not a collision with itself. Only short-circuits on an
            // exact byte-identical (parent, name) pair -- a same-parent rename
            // that only changes case (legitimate on a case-insensitive volume,
            // to fix stored casing) still goes through the real rename below.
            if (oldParent == newParent && std::strcmp(oldName, newName) == 0)
            {
                return kFsOk;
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

        namespace
        {
            void appendU32Dec(char *out, std::uint32_t outMax, std::uint32_t value,
                              std::uint32_t &outLen)
            {
                char tmp[16]{};
                std::uint32_t n = 0;
                if (value == 0)
                {
                    tmp[n++] = '0';
                }
                else
                {
                    while (value > 0 && n < sizeof(tmp))
                    {
                        tmp[n++] = static_cast<char>('0' + (value % 10));
                        value /= 10;
                    }
                }
                outLen = 0;
                while (n > 0 && outLen + 1 < outMax)
                {
                    out[outLen++] = tmp[--n];
                }
                if (outLen < outMax)
                {
                    out[outLen] = '\0';
                }
            }
        }  // namespace

        std::int32_t HfsPlusVolume::makeHardLinkRecord(CatalogFileRecord &out, std::uint32_t fileId,
                                                       std::uint32_t linkRef,
                                                       std::uint32_t createDate)
        {
            out = {};
            out.recordType = kCatalogFileRecord;
            out.flags = kCatalogThreadExistsMask | kCatalogHasLinkChainMask;
            out.fileId = fileId;
            out.createDate = createDate;
            out.contentModDate = createDate;
            out.attributeModDate = createDate;
            out.accessDate = createDate;
            out.textEncoding = kTextEncodingMacUnicode;
            out.permissions = defaultFileBsdInfo();
            out.permissions.special = linkRef;
            setFinderFileTypeCreator(out.userInfo, kHardLinkFileType, kHfsPlusCreator);
            setFinderFlags(out.userInfo, kFinderHasBeenInited);
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::ensurePrivateDataFolder(std::uint32_t &outCnid)
        {
            std::array<std::uint16_t, kPrivateDataNameLen> name{};
            std::uint16_t nameLen = 0;
            fillPrivateDataFolderName(name.data(), static_cast<std::uint16_t>(name.size()),
                                      nameLen);
            if (nameLen == 0)
            {
                return kFsErrInvalid;
            }

            CatalogLookupResult lr{};
            if (m_catalog.lookupUtf16(kCnRootFolder, name.data(), nameLen, lr) == kFsOk)
            {
                if (lr.recordType != kCatalogFolderRecord)
                {
                    return kFsErrCorrupt;
                }
                outCnid = lr.cnid;
                return kFsOk;
            }

            // Not found: this is a mutating path (creates a new catalog folder
            // record) reachable from read-only callers too (open()/stat()
            // resolving a hard link whose Private Data folder is missing).
            // Refuse on a read-only mount, and open our own journal
            // transaction only if the caller (e.g. link()) hasn't already
            // begun one -- a nested begin() would reset the outer
            // transaction's already-staged blocks (Journal::begin() always
            // clears m_entryCount).
            if (m_readOnly)
            {
                return kFsErrReadOnly;
            }
            const bool ownTransaction = !m_journal.inTransaction();
            if (ownTransaction)
            {
                const std::int32_t jb = m_journal.begin();
                if (jb != kFsOk)
                {
                    return jb;
                }
            }

            CatalogFolderRecord fr{};
            const std::int32_t aid = allocateCatalogId(fr.folderId);
            if (aid != kFsOk)
            {
                if (ownTransaction)
                {
                    (void)m_journal.abort();
                }
                return aid;
            }
            fr.createDate = MacTime::now();
            fr.contentModDate = fr.createDate;
            fr.attributeModDate = fr.createDate;
            fr.accessDate = fr.createDate;
            fr.textEncoding = kTextEncodingMacUnicode;
            fr.permissions = defaultDirBsdInfo();
            setFinderFlags(fr.userInfo,
                           static_cast<std::uint16_t>(kFinderIsInvisible | kFinderNameLocked));
            storeBe16(fr.userInfo.data() + 10, 22460);
            storeBe16(fr.userInfo.data() + 12, 22460);

            const std::int32_t cr =
                m_catalog.createFolderRecordUtf16(kCnRootFolder, name.data(), nameLen, fr);
            if (cr != kFsOk)
            {
                if (ownTransaction)
                {
                    (void)m_journal.abort();
                }
                return cr;
            }
            ++m_vh.folderCount;
            outCnid = fr.folderId;

            if (ownTransaction)
            {
                // allocateCatalogId() advanced nextCatalogId and folderCount in
                // RAM; persist VH with the catalog create or a remount can reuse
                // the same CNID for a later create.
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
                const std::int32_t jc = m_journal.commit();
                if (jc != kFsOk)
                {
                    return jc;
                }
            }
            return kFsOk;
        }

        std::int32_t HfsPlusVolume::lookupIndirectNode(std::uint32_t linkRef,
                                                       CatalogLookupResult &out,
                                                       std::uint32_t &privateCnid,
                                                       char *inodeNameOut)
        {
            const std::int32_t ep = ensurePrivateDataFolder(privateCnid);
            if (ep != kFsOk)
            {
                return ep;
            }

            char name[kMaxPathLen]{};
            name[0] = 'i';
            name[1] = 'N';
            name[2] = 'o';
            name[3] = 'd';
            name[4] = 'e';
            std::uint32_t dlen = 0;
            appendU32Dec(name + 5, kMaxPathLen - 5, linkRef, dlen);
            if (inodeNameOut != nullptr)
            {
                std::memcpy(inodeNameOut, name, std::strlen(name) + 1);
            }
            return m_catalog.lookup(privateCnid, name, out);
        }

        std::int32_t HfsPlusVolume::resolveHardLinkTarget(const CatalogFileRecord &linkFr,
                                                          CatalogFileRecord &inodeFr,
                                                          std::uint32_t &inodeParent,
                                                          char *inodeNameOut)
        {
            const std::uint32_t linkRef = linkFr.permissions.special;
            if (linkRef == 0)
            {
                return kFsErrCorrupt;
            }
            CatalogLookupResult lr{};
            const std::int32_t lk = lookupIndirectNode(linkRef, lr, inodeParent, inodeNameOut);
            if (lk != kFsOk)
            {
                return lk;
            }
            return Catalog::decodeFileRecord(lr.recordBuf, lr.recordLen, inodeFr);
        }

        std::int32_t HfsPlusVolume::loadFileAtPath(const char *path, std::uint32_t &parent,
                                                   char *nameOut, CatalogFileRecord &fr)
        {
            const std::int32_t pn = parentAndName(path, parent, nameOut);
            if (pn != kFsOk)
            {
                return pn;
            }
            CatalogLookupResult lr{};
            const std::int32_t lk = m_catalog.lookup(parent, nameOut, lr);
            if (lk != kFsOk)
            {
                return lk;
            }
            if (lr.recordType != kCatalogFileRecord)
            {
                return kFsErrIsDir;
            }
            return Catalog::decodeFileRecord(lr.recordBuf, lr.recordLen, fr);
        }

        std::int32_t HfsPlusVolume::writeTargetFork(std::uint32_t parent, const char *name,
                                                    std::uint32_t cnid, const char *target,
                                                    std::uint32_t targetLen)
        {
            ForkData fork{};
            const std::int32_t gr = growFork(fork, cnid, kForkTypeData, targetLen);
            if (gr != kFsOk)
            {
                return gr;
            }
            const std::int32_t wr = m_extentMap.writeForkData(
                m_io, fork, cnid, kForkTypeData, 0, reinterpret_cast<const std::uint8_t *>(target),
                targetLen);
            if (wr != kFsOk)
            {
                return wr;
            }
            return m_catalog.updateFileFork(parent, name, fork);
        }

        std::int32_t HfsPlusVolume::symlink(const char *target, const char *linkPath)
        {
            if (!m_mounted || m_readOnly)
            {
                return m_readOnly ? kFsErrReadOnly : kFsErrNotMounted;
            }
            if (target == nullptr || target[0] == '\0' || requireAbsolutePath(linkPath) != kFsOk)
            {
                return kFsErrInvalid;
            }

            const std::uint32_t targetLen = static_cast<std::uint32_t>(std::strlen(target));
            if (targetLen == 0 || targetLen >= kMaxPathLen)
            {
                return kFsErrInvalid;
            }

            std::uint32_t parent = 0;
            char name[kMaxPathLen]{};
            const std::int32_t pn = parentAndName(linkPath, parent, name);
            if (pn != kFsOk)
            {
                return pn;
            }

            CatalogLookupResult existing{};
            if (m_catalog.lookup(parent, name, existing) == kFsOk)
            {
                return kFsErrExists;
            }

            std::uint32_t fileId = 0;
            const std::int32_t aid = allocateCatalogId(fileId);
            if (aid != kFsOk)
            {
                return aid;
            }
            CatalogFileRecord fr{};
            fr.fileId = fileId;
            fr.createDate = MacTime::now();
            fr.contentModDate = fr.createDate;
            fr.attributeModDate = fr.createDate;
            fr.accessDate = fr.createDate;
            fr.textEncoding = kTextEncodingMacUnicode;
            fr.permissions = defaultSymlinkBsdInfo();
            setFinderFileTypeCreator(fr.userInfo, kSymLinkFileType, kSymLinkCreator);

            const std::int32_t jb = m_journal.begin();
            if (jb != kFsOk)
            {
                return jb;
            }
            const std::int32_t cf = m_catalog.createFileRecord(parent, name, fr);
            if (cf != kFsOk)
            {
                (void)m_journal.abort();
                return cf;
            }
            const std::int32_t wt = writeTargetFork(parent, name, fileId, target, targetLen);
            if (wt != kFsOk)
            {
                (void)m_journal.abort();
                return wt;
            }
            ++m_vh.fileCount;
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

        std::int32_t HfsPlusVolume::readlink(const char *path, char *buf, std::uint32_t bufSize)
        {
            if (!m_mounted)
            {
                return kFsErrNotMounted;
            }
            if (requireAbsolutePath(path) != kFsOk)
            {
                return kFsErrInvalid;
            }

            std::uint32_t parent = 0;
            char name[kMaxPathLen]{};
            CatalogFileRecord fr{};
            const std::int32_t lf = loadFileAtPath(path, parent, name, fr);
            if (lf != kFsOk)
            {
                return lf;
            }
            if (!isSymLinkMode(fr.permissions.fileMode))
            {
                return kFsErrInvalid;
            }

            const std::uint32_t need = static_cast<std::uint32_t>(fr.dataFork.logicalSize);
            if (bufSize == 0 || buf == nullptr)
            {
                return static_cast<std::int32_t>(need);
            }
            if (bufSize < need)
            {
                return kFsErrInvalid;
            }
            const std::int32_t rr =
                m_extentMap.readForkData(m_io, fr.dataFork, fr.fileId, kForkTypeData, 0,
                                         reinterpret_cast<std::uint8_t *>(buf), need);
            if (rr != kFsOk)
            {
                return rr;
            }
            if (need < bufSize)
            {
                buf[need] = '\0';
            }
            return static_cast<std::int32_t>(need);
        }

        std::int32_t HfsPlusVolume::link(const char *existingPath, const char *newPath)
        {
            if (!m_mounted || m_readOnly)
            {
                return m_readOnly ? kFsErrReadOnly : kFsErrNotMounted;
            }
            if (requireAbsolutePath(existingPath) != kFsOk || requireAbsolutePath(newPath) != kFsOk)
            {
                return kFsErrInvalid;
            }

            std::uint32_t oldParent = 0;
            char oldName[kMaxPathLen]{};
            CatalogFileRecord oldFr{};
            const std::int32_t lf = loadFileAtPath(existingPath, oldParent, oldName, oldFr);
            if (lf != kFsOk)
            {
                return lf;
            }
            if (isSymLinkMode(oldFr.permissions.fileMode))
            {
                return kFsErrInvalid;
            }
            // link() moves the source's catalog entry into the Private Data
            // folder (or bumps an existing inode's link count) -- exactly the
            // kind of catalog-identity change remove() also guards against
            // racing with an open, dirty OpenSlot that still targets the old
            // (parent, name) and would splice a stale write into the wrong
            // record on close().
            // link() moves the source's catalog entry into the Private Data
            // folder (or bumps an existing inode's link count) -- exactly the
            // kind of catalog-identity change remove() also guards against
            // racing with an open, dirty OpenSlot that still targets the old
            // (parent, name) and would splice a stale write into the wrong
            // record on close().
            if (isFileOpen(oldFr.fileId, oldParent, oldName))
            {
                return kFsErrBusy;
            }

            std::uint32_t newParent = 0;
            char newName[kMaxPathLen]{};
            const std::int32_t np = parentAndName(newPath, newParent, newName);
            if (np != kFsOk)
            {
                return np;
            }
            CatalogLookupResult clash{};
            if (m_catalog.lookup(newParent, newName, clash) == kFsOk)
            {
                return kFsErrExists;
            }

            const std::int32_t jb = m_journal.begin();
            if (jb != kFsOk)
            {
                return jb;
            }

            std::uint32_t privateCnid = 0;
            std::uint32_t linkRef = 0;
            std::uint32_t inodeParent = 0;
            char inodeName[kMaxPathLen]{};
            CatalogFileRecord inodeFr{};
            std::uint32_t firstLinkCnid = oldFr.fileId;

            if (isHardLinkFile(oldFr.userInfo))
            {
                const std::int32_t rh =
                    resolveHardLinkTarget(oldFr, inodeFr, inodeParent, inodeName);
                if (rh != kFsOk)
                {
                    (void)m_journal.abort();
                    return rh;
                }
                linkRef = oldFr.permissions.special;
                privateCnid = inodeParent;
                inodeFr.permissions.special += 1;
                inodeFr.attributeModDate = MacTime::now();
                const std::int32_t ui = m_catalog.updateFileRecord(inodeParent, inodeName, inodeFr);
                if (ui != kFsOk)
                {
                    (void)m_journal.abort();
                    return ui;
                }
            }
            else
            {
                const std::int32_t ep = ensurePrivateDataFolder(privateCnid);
                if (ep != kFsOk)
                {
                    (void)m_journal.abort();
                    return ep;
                }

                // Move the original into Private Data as iNodeN (keeps CNID + extents).
                linkRef = oldFr.fileId;
                if (linkRef < kMinLinkReference)
                {
                    linkRef = kMinLinkReference + oldFr.fileId;
                }

                inodeName[0] = 'i';
                inodeName[1] = 'N';
                inodeName[2] = 'o';
                inodeName[3] = 'd';
                inodeName[4] = 'e';
                std::uint32_t dlen = 0;
                appendU32Dec(inodeName + 5, kMaxPathLen - 5, linkRef, dlen);

                const std::int32_t rn =
                    m_catalog.rename(oldParent, oldName, privateCnid, inodeName);
                if (rn != kFsOk)
                {
                    (void)m_journal.abort();
                    return rn;
                }
                inodeParent = privateCnid;

                CatalogLookupResult inodeLr{};
                const std::int32_t il = m_catalog.lookup(privateCnid, inodeName, inodeLr);
                if (il != kFsOk)
                {
                    (void)m_journal.abort();
                    return il;
                }
                const std::int32_t idr =
                    Catalog::decodeFileRecord(inodeLr.recordBuf, inodeLr.recordLen, inodeFr);
                if (idr != kFsOk)
                {
                    (void)m_journal.abort();
                    return idr;
                }
                inodeFr.permissions.special = 2;
                inodeFr.flags |= kCatalogHasLinkChainMask | kCatalogHasAttributesMask;
                inodeFr.attributeModDate = MacTime::now();
                const std::int32_t ui = m_catalog.updateFileRecord(privateCnid, inodeName, inodeFr);
                if (ui != kFsOk)
                {
                    (void)m_journal.abort();
                    return ui;
                }

                std::uint32_t firstLinkId = 0;
                const std::int32_t aid = allocateCatalogId(firstLinkId);
                if (aid != kFsOk)
                {
                    (void)m_journal.abort();
                    return aid;
                }
                CatalogFileRecord firstLink{};
                (void)makeHardLinkRecord(firstLink, firstLinkId, linkRef,
                                         oldFr.createDate);  // always returns kFsOk
                firstLink.permissions.ownerId = oldFr.permissions.ownerId;
                firstLink.permissions.groupId = oldFr.permissions.groupId;
                const std::int32_t cf = m_catalog.createFileRecord(oldParent, oldName, firstLink);
                if (cf != kFsOk)
                {
                    (void)m_journal.abort();
                    return cf;
                }
                ++m_vh.fileCount;
                firstLinkCnid = firstLinkId;

                char firstAscii[16]{};
                std::uint32_t flen = 0;
                appendU32Dec(firstAscii, sizeof(firstAscii), firstLinkCnid, flen);
                const std::int32_t sx =
                    m_attributes.set(inodeFr.fileId, kFirstLinkXattrName,
                                     reinterpret_cast<const std::uint8_t *>(firstAscii), flen);
                if (sx != kFsOk)
                {
                    (void)m_journal.abort();
                    return sx;
                }
            }

            std::uint32_t newId = 0;
            const std::int32_t aid2 = allocateCatalogId(newId);
            if (aid2 != kFsOk)
            {
                (void)m_journal.abort();
                return aid2;
            }
            CatalogFileRecord newLink{};
            (void)makeHardLinkRecord(newLink, newId, linkRef,
                                     MacTime::now());  // always returns kFsOk
            const std::int32_t cn = m_catalog.createFileRecord(newParent, newName, newLink);
            if (cn != kFsOk)
            {
                (void)m_journal.abort();
                return cn;
            }
            ++m_vh.fileCount;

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

        std::int32_t HfsPlusVolume::updatePermissionsAtPath(const char *path, bool setMode,
                                                            std::uint16_t mode, bool setOwner,
                                                            std::uint32_t uid, std::uint32_t gid)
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

            CatalogLookupResult lr{};
            const std::int32_t lk = m_catalog.lookup(parent, name, lr);
            if (lk != kFsOk)
            {
                return lk;
            }

            const std::int32_t jb = m_journal.begin();
            if (jb != kFsOk)
            {
                return jb;
            }

            if (lr.recordType == kCatalogFolderRecord)
            {
                CatalogFolderRecord fr{};
                const std::int32_t dr = Catalog::decodeFolderRecord(lr.recordBuf, lr.recordLen, fr);
                if (dr != kFsOk)
                {
                    (void)m_journal.abort();
                    return dr;
                }
                if (setMode)
                {
                    fr.permissions.fileMode = static_cast<std::uint16_t>(
                        (fr.permissions.fileMode & kSIfmt) | (mode & 07777));
                }
                if (setOwner)
                {
                    fr.permissions.ownerId = uid;
                    fr.permissions.groupId = gid;
                }
                fr.attributeModDate = MacTime::now();

                const std::int32_t ur = m_catalog.updateFolderRecord(parent, name, fr);
                if (ur != kFsOk)
                {
                    (void)m_journal.abort();
                    return ur;
                }
                const std::int32_t wh = writeVolumeHeader();
                if (wh != kFsOk)
                {
                    (void)m_journal.abort();
                    return wh;
                }
                return m_journal.commit();
            }

            CatalogFileRecord fr{};
            const std::int32_t dr = Catalog::decodeFileRecord(lr.recordBuf, lr.recordLen, fr);
            if (dr != kFsOk)
            {
                (void)m_journal.abort();
                return dr;
            }

            std::uint32_t updParent = parent;
            char updName[kMaxPathLen]{};
            std::memcpy(updName, name, std::strlen(name) + 1);
            CatalogFileRecord *target = &fr;

            CatalogFileRecord inodeFr{};
            if (isHardLinkFile(fr.userInfo))
            {
                std::uint32_t inodeParent = 0;
                const std::int32_t rh = resolveHardLinkTarget(fr, inodeFr, inodeParent, updName);
                if (rh != kFsOk)
                {
                    (void)m_journal.abort();
                    return rh;
                }
                updParent = inodeParent;
                target = &inodeFr;
            }

            if (setMode)
            {
                target->permissions.fileMode = static_cast<std::uint16_t>(
                    (target->permissions.fileMode & kSIfmt) | (mode & 07777));
                if ((mode & 0222) == 0)
                {
                    target->flags |= kCatalogFileLockedMask;
                }
                else
                {
                    target->flags =
                        static_cast<std::uint16_t>(target->flags & ~kCatalogFileLockedMask);
                }
            }
            if (setOwner)
            {
                target->permissions.ownerId = uid;
                target->permissions.groupId = gid;
            }
            target->attributeModDate = MacTime::now();

            const std::int32_t ur = m_catalog.updateFileRecord(updParent, updName, *target);
            if (ur != kFsOk)
            {
                (void)m_journal.abort();
                return ur;
            }
            const std::int32_t wh = writeVolumeHeader();
            if (wh != kFsOk)
            {
                (void)m_journal.abort();
                return wh;
            }
            return m_journal.commit();
        }

        std::int32_t HfsPlusVolume::chmod(const char *path, std::uint16_t mode)
        {
            return updatePermissionsAtPath(path, true, mode, false, 0, 0);
        }

        std::int32_t HfsPlusVolume::chown(const char *path, std::uint32_t uid, std::uint32_t gid)
        {
            return updatePermissionsAtPath(path, false, 0, true, uid, gid);
        }

    }  // namespace hfsplus
}  // namespace fs
