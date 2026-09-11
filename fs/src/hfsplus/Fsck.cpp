#include "fs/hfsplus/Fsck.h"

#include "fs/hfsplus/Endian.h"
#include "fs/hfsplus/HfsPlusVolume.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        namespace
        {
            void noteError(std::uint32_t &errorCount)
            {
                if (errorCount < 0xFFFFFFFFu)
                {
                    ++errorCount;
                }
            }

            void markForkUsed(AllocationBitmap &alloc, const ForkData &fork, std::uint32_t &errors)
            {
                const std::uint32_t totalBlocks = alloc.totalBlocks();
                for (std::uint32_t i = 0; i < 8; ++i)
                {
                    const Extent &e = fork.extents[i];
                    if (e.blockCount == 0)
                    {
                        break;
                    }
                    // blockCount is an untrusted on-disk field (up to 4 billion);
                    // no legitimate extent ever needs more iterations than the
                    // volume's own total block count, so cap the walk there
                    // instead of looping for an effectively unbounded time.
                    const std::uint32_t count = std::min(e.blockCount, totalBlocks);
                    if (count < e.blockCount)
                    {
                        noteError(errors);
                    }
                    for (std::uint32_t b = 0; b < count; ++b)
                    {
                        if (!alloc.isUsed(e.startBlock + b))
                        {
                            noteError(errors);
                        }
                    }
                }
            }

            bool signaturesOk(const VolumeHeader &vh)
            {
                if (vh.signature == kSigHfsPlus && vh.version == kVersionHfsPlus)
                {
                    return true;
                }
                if (vh.signature == kSigHfsX && vh.version == kVersionHfsX)
                {
                    return true;
                }
                return false;
            }

            bool headersMatch(const VolumeHeader &a, const VolumeHeader &b)
            {
                // Alternate VH is refreshed on clean unmount / format; mid-session
                // primary commits intentionally skip the alt to keep journal room.
                return a.signature == b.signature && a.version == b.version &&
                       a.blockSize == b.blockSize && a.totalBlocks == b.totalBlocks;
            }
        }  // namespace

        std::int32_t HfsPlusVolume::check(std::uint32_t &errorCount)
        {
            errorCount = 0;
            if (!m_mounted)
            {
                return kFsErrNotMounted;
            }

            if (!signaturesOk(m_vh))
            {
                noteError(errorCount);
            }

            // Alternate VH at end-1024 must match primary on key fields.
            {
                const std::uint64_t volBytes =
                    static_cast<std::uint64_t>(m_vh.totalBlocks) * m_vh.blockSize;
                if (volBytes < kAlternateVolumeHeaderOffset + kVolumeHeaderSize)
                {
                    noteError(errorCount);
                }
                else
                {
                    std::array<std::uint8_t, kVolumeHeaderSize> raw{};
                    const std::uint64_t altOff = volBytes - kAlternateVolumeHeaderOffset;
                    const std::int32_t rr = m_io.readBytes(altOff, raw.data(), kVolumeHeaderSize);
                    if (rr != kFsOk)
                    {
                        noteError(errorCount);
                    }
                    else
                    {
                        VolumeHeader alt{};
                        if (!decodeVolumeHeader(raw.data(), alt) || !headersMatch(m_vh, alt))
                        {
                            noteError(errorCount);
                        }
                    }
                }
            }

            // Special-file extents must be marked allocated.
            markForkUsed(m_alloc, m_vh.allocationFile, errorCount);
            markForkUsed(m_alloc, m_vh.extentsFile, errorCount);
            markForkUsed(m_alloc, m_vh.catalogFile, errorCount);
            markForkUsed(m_alloc, m_vh.attributesFile, errorCount);
            markForkUsed(m_alloc, m_vh.startupFile, errorCount);
            if (m_vh.totalBlocks > 0 && !m_alloc.isUsed(m_vh.totalBlocks - 1))
            {
                noteError(errorCount);
            }

            // B-tree header nodes: readHeader validates kind == kNodeHeader.
            {
                BtHeader ch{};
                const std::int32_t cr = m_catalogTree.readHeader(ch);
                if (cr != kFsOk || ch.nodeSize == 0 || (ch.root == 0 && ch.leafRecords != 0))
                {
                    noteError(errorCount);
                }

                BtHeader eh{};
                const std::int32_t er = m_extentsTree.readHeader(eh);
                if (er != kFsOk || eh.nodeSize == 0)
                {
                    noteError(errorCount);
                }

                if (m_vh.attributesFile.totalBlocks > 0)
                {
                    BtHeader ah{};
                    const std::int32_t ar = m_attributesTree.readHeader(ah);
                    if (ar != kFsOk || ah.nodeSize == 0)
                    {
                        noteError(errorCount);
                    }
                }
            }

            // Sample: root folder valence vs raw child-record count (includes
            // null-prefixed Private Data names that readdir hides).
            {
                std::uint32_t children = 0;
                const std::int32_t cc = m_catalog.countChildren(kCnRootFolder, children);
                if (cc != kFsOk)
                {
                    noteError(errorCount);
                }
                else
                {
                    CatalogThreadRecord tr{};
                    const std::int32_t lt = m_catalog.lookupThread(kCnRootFolder, tr);
                    if (lt != kFsOk)
                    {
                        noteError(errorCount);
                    }
                    else
                    {
                        CatalogLookupResult lr{};
                        const std::int32_t lk = m_catalog.lookupUtf16(tr.parentId, tr.nameBe.data(),
                                                                     tr.nameLen, lr);
                        if (lk != kFsOk || lr.recordType != kCatalogFolderRecord)
                        {
                            noteError(errorCount);
                        }
                        else
                        {
                            CatalogFolderRecord fr{};
                            if (Catalog::decodeFolderRecord(lr.recordBuf, lr.recordLen, fr) !=
                                    kFsOk ||
                                fr.valence != children)
                            {
                                noteError(errorCount);
                            }
                        }
                    }
                }
            }

            // Catalog leaf walk: file/folder counts vs VH + thread pairing (capped).
            {
                BtHeader ch{};
                if (m_catalogTree.readHeader(ch) == kFsOk && ch.firstLeaf != 0)
                {
                    std::uint32_t files = 0;
                    std::uint32_t folders = 0;
                    std::uint32_t nodeNum = ch.firstLeaf;
                    std::uint16_t recIdx = 0;
                    std::uint32_t walked = 0;
                    constexpr std::uint32_t kMaxWalk = 4096;

                    // Position at first record of first leaf.
                    if (m_catalogTree.readNode(nodeNum) == kFsOk)
                    {
                        for (;;)
                        {
                            if (walked >= kMaxWalk)
                            {
                                break;
                            }
                            ++walked;

                            std::uint16_t dataLen = 0;
                            const std::uint8_t *data =
                                m_catalogTree.recordData(recIdx, dataLen);
                            if (data != nullptr && dataLen >= 2)
                            {
                                const std::int16_t recType =
                                    static_cast<std::int16_t>(loadBe16(data));
                                if (recType == kCatalogFileRecord)
                                {
                                    ++files;
                                    CatalogFileRecord fr{};
                                    if (Catalog::decodeFileRecord(data, dataLen, fr) == kFsOk)
                                    {
                                        CatalogThreadRecord thr{};
                                        if (m_catalog.lookupThread(fr.fileId, thr) != kFsOk)
                                        {
                                            noteError(errorCount);
                                        }
                                        markForkUsed(m_alloc, fr.dataFork, errorCount);
                                        markForkUsed(m_alloc, fr.resourceFork, errorCount);
                                    }
                                    else
                                    {
                                        noteError(errorCount);
                                    }
                                }
                                else if (recType == kCatalogFolderRecord)
                                {
                                    // Root folder is not counted in VH folderCount.
                                    CatalogFolderRecord fr{};
                                    if (Catalog::decodeFolderRecord(data, dataLen, fr) == kFsOk)
                                    {
                                        if (fr.folderId != kCnRootFolder)
                                        {
                                            ++folders;
                                        }
                                        CatalogThreadRecord thr{};
                                        if (m_catalog.lookupThread(fr.folderId, thr) != kFsOk)
                                        {
                                            noteError(errorCount);
                                        }
                                    }
                                    else
                                    {
                                        noteError(errorCount);
                                    }
                                }
                            }

                            const std::int32_t nx =
                                m_catalogTree.nextRecord(nodeNum, recIdx);
                            if (nx == kFsErrNotFound)
                            {
                                break;
                            }
                            if (nx != kFsOk)
                            {
                                noteError(errorCount);
                                break;
                            }
                        }
                    }

                    if (walked < kMaxWalk)
                    {
                        if (files != m_vh.fileCount)
                        {
                            noteError(errorCount);
                        }
                        if (folders != m_vh.folderCount)
                        {
                            noteError(errorCount);
                        }
                    }
                    else
                    {
                        // P2-5: the walk was capped before visiting every
                        // catalog record, so `files`/`folders` are partial
                        // counts -- comparing them against the volume
                        // header's true totals would be meaningless (a
                        // spurious match is as likely as a spurious
                        // mismatch). Report the check as incomplete rather
                        // than silently returning kFsOk on a volume whose
                        // catalog might actually be inconsistent with its
                        // header.
                        noteError(errorCount);
                    }
                }
            }

            // Attributes leaf walk: AttrForkData extents must be allocated.
            if (m_vh.attributesFile.totalBlocks > 0)
            {
                BtHeader ah{};
                if (m_attributesTree.readHeader(ah) == kFsOk && ah.firstLeaf != 0)
                {
                    std::uint32_t nodeNum = ah.firstLeaf;
                    std::uint16_t recIdx = 0;
                    std::uint32_t walked = 0;
                    constexpr std::uint32_t kMaxAttrWalk = 4096;
                    if (m_attributesTree.readNode(nodeNum) == kFsOk)
                    {
                        for (;;)
                        {
                            if (walked >= kMaxAttrWalk)
                            {
                                break;
                            }
                            ++walked;

                            std::uint16_t keyLen = 0;
                            const std::uint8_t *key = m_attributesTree.recordKey(recIdx, keyLen);
                            std::uint16_t dataLen = 0;
                            const std::uint8_t *data =
                                m_attributesTree.recordData(recIdx, dataLen);
                            if (key != nullptr && keyLen >= 10 && data != nullptr && dataLen >= 4)
                            {
                                const std::uint32_t startBlock = loadBe32(key + 6);
                                const std::uint32_t recType = loadBe32(data);
                                if (startBlock == 0)
                                {
                                    if (recType == kAttrRecForkData)
                                    {
                                        ForkData fork{};
                                        if (Attributes::decodeForkDataRecord(data, dataLen,
                                                                             fork) == kFsOk)
                                        {
                                            markForkUsed(m_alloc, fork, errorCount);
                                        }
                                        else
                                        {
                                            noteError(errorCount);
                                        }
                                    }
                                    else if (recType != kAttrRecInlineData)
                                    {
                                        noteError(errorCount);
                                    }
                                }
                                else if (recType == kAttrRecExtents)
                                {
                                    std::array<Extent, 8> extents{};
                                    if (Attributes::decodeAttrExtentsRecord(data, dataLen,
                                                                            extents) == kFsOk)
                                    {
                                        ForkData overflowFork{};
                                        overflowFork.extents = extents;
                                        for (std::uint32_t i = 0; i < 8; ++i)
                                        {
                                            overflowFork.totalBlocks += extents[i].blockCount;
                                        }
                                        markForkUsed(m_alloc, overflowFork, errorCount);
                                    }
                                    else
                                    {
                                        noteError(errorCount);
                                    }
                                }
                                else
                                {
                                    noteError(errorCount);
                                }
                            }

                            const std::int32_t nx =
                                m_attributesTree.nextRecord(nodeNum, recIdx);
                            if (nx == kFsErrNotFound)
                            {
                                break;
                            }
                            if (nx != kFsOk)
                            {
                                noteError(errorCount);
                                break;
                            }
                        }
                    }
                }
            }

            // Hot Files btree header when present.
            if (m_hotFilesBound)
            {
                markForkUsed(m_alloc, m_hotFilesFork, errorCount);
                BTree hotTree{};
                hotTree.bind(&m_io, &m_hotFilesFork, m_attributesNodeBuf.data());
                BtHeader hh{};
                // P3-7: previously only checked readHeader()'s own success and
                // nodeSize != 0, with no cross-check of the header's internal
                // consistency (freeNodes/totalNodes) or the root node itself --
                // unlike the catalog/attributes walks above, which read
                // through their trees and so benefit from BTree's own
                // record-table validation catching a hostile/corrupted node.
                if (hotTree.readHeader(hh) != kFsOk || hh.nodeSize == 0 ||
                    hh.freeNodes > hh.totalNodes)
                {
                    noteError(errorCount);
                }
                else if (hh.root != 0 && hotTree.readNode(hh.root) != kFsOk)
                {
                    noteError(errorCount);
                }
            }

            return errorCount == 0 ? kFsOk : kFsErrCorrupt;
        }

    }  // namespace hfsplus
}  // namespace fs
