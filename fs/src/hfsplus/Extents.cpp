#include "fs/hfsplus/Extents.h"

#include "fs/hfsplus/BTree.h"
#include "fs/hfsplus/Endian.h"
#include "fs/hfsplus/FsCcmScratch.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        namespace
        {
            std::uint32_t inlineCoverage(const ForkData &fork)
            {
                std::uint32_t n = 0;
                for (std::uint32_t i = 0; i < 8; ++i)
                {
                    n += fork.extents[i].blockCount;
                }
                return n;
            }

            void encodeExtentDescriptor(std::uint8_t *out, const Extent &e)
            {
                storeBe32(out + 0, e.startBlock);
                storeBe32(out + 4, e.blockCount);
            }

            Extent decodeExtentDescriptor(const std::uint8_t *p)
            {
                Extent e{};
                e.startBlock = loadBe32(p + 0);
                e.blockCount = loadBe32(p + 4);
                return e;
            }
        }  // namespace

        std::uint16_t ExtentMap::encodeExtentKey(std::uint8_t forkType, std::uint32_t fileId,
                                                 std::uint32_t startBlock, std::uint8_t *out,
                                                 std::uint16_t outMax)
        {
            if (out == nullptr || outMax < kExtentKeyMaxLength)
            {
                return 0;
            }
            out[0] = forkType;
            out[1] = 0;
            storeBe32(out + 2, fileId);
            storeBe32(out + 6, startBlock);
            return kExtentKeyMaxLength;
        }

        int ExtentMap::extentKeyCompare(const std::uint8_t *a, std::uint16_t aLen,
                                        const std::uint8_t *b, std::uint16_t bLen, void * /*ctx*/)
        {
            if (a == nullptr || b == nullptr || aLen < kExtentKeyMaxLength ||
                bLen < kExtentKeyMaxLength)
            {
                if (aLen < bLen)
                {
                    return -1;
                }
                if (aLen > bLen)
                {
                    return 1;
                }
                return 0;
            }

            if (a[0] != b[0])
            {
                return (a[0] < b[0]) ? -1 : 1;
            }
            const std::uint32_t aId = loadBe32(a + 2);
            const std::uint32_t bId = loadBe32(b + 2);
            if (aId != bId)
            {
                return (aId < bId) ? -1 : 1;
            }
            const std::uint32_t aStart = loadBe32(a + 6);
            const std::uint32_t bStart = loadBe32(b + 6);
            if (aStart != bStart)
            {
                return (aStart < bStart) ? -1 : 1;
            }
            return 0;
        }

        std::int32_t ExtentMap::resolve(const ForkData &fork, std::uint32_t logicalBlock,
                                        std::uint32_t &physicalAbn)
        {
            std::uint32_t remaining = logicalBlock;
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                if (fork.extents[i].blockCount == 0)
                {
                    break;
                }

                if (remaining < fork.extents[i].blockCount)
                {
                    // Hostile startBlock near UINT32_MAX + remaining wraps to a
                    // low in-volume ABN (e.g. the volume header). Reject before
                    // BlockIo sees an apparently-valid offset.
                    if (fork.extents[i].startBlock > UINT32_MAX - remaining)
                    {
                        return kFsErrCorrupt;
                    }
                    physicalAbn = fork.extents[i].startBlock + remaining;
                    return kFsOk;
                }
                remaining -= fork.extents[i].blockCount;
            }
            return kFsErrInvalid;
        }

        std::int32_t ExtentMap::lookupOverflowRecord(std::uint32_t fileId, std::uint8_t forkType,
                                                     std::uint32_t logicalBlock,
                                                     std::uint32_t &nodeNum,
                                                     std::uint16_t &recIndex, bool &found,
                                                     std::uint32_t &recStartBlock)
        {
            found = false;
            recStartBlock = 0;
            if (m_overflowTree == nullptr)
            {
                return kFsErrInvalid;
            }

            std::array<std::uint8_t, kExtentKeyMaxLength> key{};
            encodeExtentKey(forkType, fileId, logicalBlock, key.data(),
                            static_cast<std::uint16_t>(key.size()));

            const std::int32_t sr =
                m_overflowTree->search(key.data(), kExtentKeyMaxLength, extentKeyCompare, nullptr,
                                       nodeNum, recIndex, found);
            if (sr != kFsOk)
            {
                return sr;
            }

            if (found)
            {
                recStartBlock = logicalBlock;
                return kFsOk;
            }

            // Insertion point: predecessor must cover this logical block. If the
            // search landed at record 0 of this leaf, the predecessor (if any) is
            // the last record of the PREVIOUS leaf in the fLink/bLink chain, not
            // "no predecessor" -- a tree with more than one leaf node makes this
            // reachable for any file whose overflow record isn't the very first
            // key in the whole tree.
            std::int32_t rn = m_overflowTree->readNode(nodeNum);
            if (rn != kFsOk)
            {
                return rn;
            }

            std::uint16_t pred = 0;
            if (recIndex == 0)
            {
                const std::uint32_t prevNode = m_overflowTree->currentNodeBLink();
                if (prevNode == 0)
                {
                    return kFsErrNotFound;
                }
                rn = m_overflowTree->readNode(prevNode);
                if (rn != kFsOk)
                {
                    return rn;
                }
                const std::uint16_t prevCount = m_overflowTree->currentNodeRecordCount();
                if (prevCount == 0)
                {
                    return kFsErrNotFound;
                }
                nodeNum = prevNode;
                pred = static_cast<std::uint16_t>(prevCount - 1);
            }
            else
            {
                pred = static_cast<std::uint16_t>(recIndex - 1);
            }

            std::uint16_t keyLen = 0;
            const std::uint8_t *predKey = m_overflowTree->recordKey(pred, keyLen);
            if (predKey == nullptr || keyLen < kExtentKeyMaxLength)
            {
                return kFsErrCorrupt;
            }
            if (predKey[0] != forkType || loadBe32(predKey + 2) != fileId)
            {
                return kFsErrNotFound;
            }

            recStartBlock = loadBe32(predKey + 6);
            if (recStartBlock > logicalBlock)
            {
                return kFsErrNotFound;
            }

            recIndex = pred;
            found = true;
            return kFsOk;
        }

        std::int32_t ExtentMap::resolveFork(const ForkData &fork, std::uint32_t fileId,
                                            std::uint8_t forkType, std::uint32_t logicalBlock,
                                            std::uint32_t &physicalAbn)
        {
            const std::int32_t inlineRc = resolve(fork, logicalBlock, physicalAbn);
            if (inlineRc == kFsOk)
            {
                return kFsOk;
            }

            if (m_overflowTree == nullptr || logicalBlock < inlineCoverage(fork))
            {
                return inlineRc;
            }

            std::uint32_t nodeNum = 0;
            std::uint16_t recIndex = 0;
            bool found = false;
            std::uint32_t recStart = 0;
            const std::int32_t lk = lookupOverflowRecord(fileId, forkType, logicalBlock, nodeNum,
                                                         recIndex, found, recStart);
            if (lk != kFsOk || !found)
            {
                return kFsErrInvalid;
            }

            const std::int32_t rn = m_overflowTree->readNode(nodeNum);
            if (rn != kFsOk)
            {
                return rn;
            }

            std::uint16_t dataLen = 0;
            const std::uint8_t *data = m_overflowTree->recordData(recIndex, dataLen);
            if (data == nullptr || dataLen < kExtentOverflowRecordSize)
            {
                return kFsErrCorrupt;
            }

            std::uint32_t remaining = logicalBlock - recStart;
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                const Extent e = decodeExtentDescriptor(data + i * 8);
                if (e.blockCount == 0)
                {
                    break;
                }
                if (remaining < e.blockCount)
                {
                    if (e.startBlock > UINT32_MAX - remaining)
                    {
                        return kFsErrCorrupt;
                    }
                    physicalAbn = e.startBlock + remaining;
                    return kFsOk;
                }
                remaining -= e.blockCount;
            }
            return kFsErrInvalid;
        }

        std::int32_t ExtentMap::readFork(BlockIo &io, const ForkData &fork,
                                         std::uint64_t byteOffset, std::uint8_t *buf,
                                         std::uint32_t len)
        {
            if (buf == nullptr)
            {
                return kFsErrInvalid;
            }

            if (len == 0)
            {
                return kFsOk;
            }

            const std::uint32_t blockSize = io.blockSize();
            std::uint32_t done = 0;
            while (done < len)
            {
                const std::uint64_t abs = byteOffset + done;
                const std::uint32_t logicalBlock = static_cast<std::uint32_t>(abs / blockSize);
                const std::uint32_t offsetInBlock = static_cast<std::uint32_t>(abs % blockSize);
                const std::uint32_t chunk = std::min(blockSize - offsetInBlock, len - done);

                std::uint32_t abn = 0;
                const std::int32_t rc = resolve(fork, logicalBlock, abn);
                if (rc != kFsOk)
                {
                    return rc;
                }

                if (offsetInBlock == 0 && chunk == blockSize)
                {
                    const std::int32_t br = io.readBlock(abn, buf + done, blockSize);
                    if (br != kFsOk)
                    {
                        return br;
                    }
                }
                else
                {
                    // Not fsIoScratch(): this is B-tree node I/O (BTree.cpp's
                    // readNodeInternal), which can run while a split has that
                    // shared arena's first kMaxNodeSize bytes checked out as
                    // g_splitSource. See FsCcmScratch.h.
                    std::array<std::uint8_t, kMaxAllocationBlockSize> scratch{};
                    const std::int32_t br = io.readBlock(abn, scratch.data(), blockSize);
                    if (br != kFsOk)
                    {
                        return br;
                    }
                    std::memcpy(buf + done, scratch.data() + offsetInBlock, chunk);
                }
                done += chunk;
            }
            return kFsOk;
        }

        std::int32_t ExtentMap::writeFork(BlockIo &io, ForkData &fork, std::uint64_t byteOffset,
                                          const std::uint8_t *buf, std::uint32_t len)
        {
            if (buf == nullptr)
            {
                return kFsErrInvalid;
            }

            if (len == 0)
            {
                return kFsOk;
            }

            const std::uint32_t blockSize = io.blockSize();
            std::uint32_t done = 0;
            while (done < len)
            {
                const std::uint64_t abs = byteOffset + done;
                const std::uint32_t logicalBlock = static_cast<std::uint32_t>(abs / blockSize);
                const std::uint32_t offsetInBlock = static_cast<std::uint32_t>(abs % blockSize);
                const std::uint32_t chunk = std::min(blockSize - offsetInBlock, len - done);

                std::uint32_t abn = 0;
                const std::int32_t rc = resolve(fork, logicalBlock, abn);
                if (rc != kFsOk)
                {
                    return rc;
                }

                if (offsetInBlock == 0 && chunk == blockSize)
                {
                    const std::int32_t bw = io.writeBlock(abn, buf + done, blockSize);
                    if (bw != kFsOk)
                    {
                        return bw;
                    }
                }
                else
                {
                    // Not fsIoScratch(): see the identical note in readFork() above --
                    // this is the B-tree node I/O write path.
                    std::array<std::uint8_t, kMaxAllocationBlockSize> scratch{};
                    const std::int32_t br = io.readBlock(abn, scratch.data(), blockSize);
                    if (br != kFsOk)
                    {
                        return br;
                    }
                    std::memcpy(scratch.data() + offsetInBlock, buf + done, chunk);
                    const std::int32_t bw = io.writeBlock(abn, scratch.data(), blockSize);
                    if (bw != kFsOk)
                    {
                        return bw;
                    }
                }
                done += chunk;
            }

            const std::uint64_t end = byteOffset + len;
            if (end > fork.logicalSize)
            {
                fork.logicalSize = end;
            }
            return kFsOk;
        }

        std::int32_t ExtentMap::readForkData(BlockIo &io, const ForkData &fork,
                                             std::uint32_t fileId, std::uint8_t forkType,
                                             std::uint64_t byteOffset, std::uint8_t *buf,
                                             std::uint32_t len)
        {
            if (buf == nullptr)
            {
                return kFsErrInvalid;
            }
            if (len == 0)
            {
                return kFsOk;
            }

            const std::uint32_t blockSize = io.blockSize();
            std::uint32_t done = 0;
            while (done < len)
            {
                const std::uint64_t abs = byteOffset + done;
                const std::uint32_t logicalBlock = static_cast<std::uint32_t>(abs / blockSize);
                const std::uint32_t offsetInBlock = static_cast<std::uint32_t>(abs % blockSize);
                const std::uint32_t chunk = std::min(blockSize - offsetInBlock, len - done);

                std::uint32_t abn = 0;
                const std::int32_t rc = resolveFork(fork, fileId, forkType, logicalBlock, abn);
                if (rc != kFsOk)
                {
                    return rc;
                }

                if (offsetInBlock == 0 && chunk == blockSize)
                {
                    const std::int32_t br = io.readBlock(abn, buf + done, blockSize);
                    if (br != kFsOk)
                    {
                        return br;
                    }
                }
                else
                {
                    auto &scratch = fsIoScratch();
                    const std::int32_t br = io.readBlock(abn, scratch.data(), blockSize);
                    if (br != kFsOk)
                    {
                        return br;
                    }
                    std::memcpy(buf + done, scratch.data() + offsetInBlock, chunk);
                }
                done += chunk;
            }
            return kFsOk;
        }

        std::int32_t ExtentMap::writeForkData(BlockIo &io, ForkData &fork, std::uint32_t fileId,
                                              std::uint8_t forkType, std::uint64_t byteOffset,
                                              const std::uint8_t *buf, std::uint32_t len)
        {
            if (buf == nullptr)
            {
                return kFsErrInvalid;
            }
            if (len == 0)
            {
                return kFsOk;
            }

            const std::uint32_t blockSize = io.blockSize();
            std::uint32_t done = 0;
            while (done < len)
            {
                const std::uint64_t abs = byteOffset + done;
                const std::uint32_t logicalBlock = static_cast<std::uint32_t>(abs / blockSize);
                const std::uint32_t offsetInBlock = static_cast<std::uint32_t>(abs % blockSize);
                const std::uint32_t chunk = std::min(blockSize - offsetInBlock, len - done);

                std::uint32_t abn = 0;
                const std::int32_t rc = resolveFork(fork, fileId, forkType, logicalBlock, abn);
                if (rc != kFsOk)
                {
                    return rc;
                }

                if (offsetInBlock == 0 && chunk == blockSize)
                {
                    const std::int32_t bw = io.writeBlock(abn, buf + done, blockSize);
                    if (bw != kFsOk)
                    {
                        return bw;
                    }
                }
                else
                {
                    auto &scratch = fsIoScratch();
                    const std::int32_t br = io.readBlock(abn, scratch.data(), blockSize);
                    if (br != kFsOk)
                    {
                        return br;
                    }
                    std::memcpy(scratch.data() + offsetInBlock, buf + done, chunk);
                    const std::int32_t bw = io.writeBlock(abn, scratch.data(), blockSize);
                    if (bw != kFsOk)
                    {
                        return bw;
                    }
                }
                done += chunk;
            }

            const std::uint64_t end = byteOffset + len;
            if (end > fork.logicalSize)
            {
                fork.logicalSize = end;
            }
            return kFsOk;
        }

        std::int32_t ExtentMap::appendExtent(ForkData &fork, std::uint32_t startAbn,
                                             std::uint32_t blockCount)
        {
            if (blockCount == 0)
            {
                return kFsOk;
            }

            std::int32_t last = -1;
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                if (fork.extents[i].blockCount == 0)
                {
                    break;
                }
                last = static_cast<std::int32_t>(i);
            }

            if (last >= 0)
            {
                Extent &prev = fork.extents[static_cast<std::uint32_t>(last)];
                if (prev.startBlock + prev.blockCount == startAbn)
                {
                    prev.blockCount += blockCount;
                    fork.totalBlocks += blockCount;
                    return kFsOk;
                }
            }

            if (last + 1 < 8)
            {
                const std::uint32_t slot = static_cast<std::uint32_t>(last + 1);
                fork.extents[slot].startBlock = startAbn;
                fork.extents[slot].blockCount = blockCount;
                fork.totalBlocks += blockCount;
                return kFsOk;
            }

            return kFsErrNoSpace;
        }

        std::int32_t ExtentMap::appendOverflow(ForkData &fork, std::uint32_t fileId,
                                               std::uint8_t forkType, std::uint32_t startAbn,
                                               std::uint32_t blockCount)
        {
            if (m_overflowTree == nullptr)
            {
                return kFsErrNoSpace;
            }

            const std::uint32_t logicalStart = fork.totalBlocks;

            // Prefer extending the last overflow record for this file.
            std::uint32_t nodeNum = 0;
            std::uint16_t recIndex = 0;
            bool found = false;
            std::uint32_t recStart = 0;
            const std::int32_t lk =
                lookupOverflowRecord(fileId, forkType, logicalStart > 0 ? logicalStart - 1 : 0,
                                     nodeNum, recIndex, found, recStart);

            std::array<std::uint8_t, kExtentOverflowRecordSize> rec{};
            if (lk == kFsOk && found && logicalStart >= recStart)
            {
                const std::int32_t rn = m_overflowTree->readNode(nodeNum);
                if (rn != kFsOk)
                {
                    return rn;
                }
                std::uint16_t dataLen = 0;
                const std::uint8_t *data = m_overflowTree->recordData(recIndex, dataLen);
                if (data == nullptr || dataLen < kExtentOverflowRecordSize)
                {
                    return kFsErrCorrupt;
                }
                std::memcpy(rec.data(), data, kExtentOverflowRecordSize);

                std::int32_t last = -1;
                std::uint32_t covered = 0;
                for (std::uint32_t i = 0; i < 8; ++i)
                {
                    const Extent e = decodeExtentDescriptor(rec.data() + i * 8);
                    if (e.blockCount == 0)
                    {
                        break;
                    }
                    covered += e.blockCount;
                    last = static_cast<std::int32_t>(i);
                }

                if (recStart + covered == logicalStart)
                {
                    if (last >= 0)
                    {
                        Extent prev = decodeExtentDescriptor(rec.data() + last * 8);
                        if (prev.startBlock + prev.blockCount == startAbn)
                        {
                            prev.blockCount += blockCount;
                            encodeExtentDescriptor(rec.data() + last * 8, prev);
                            std::array<std::uint8_t, kExtentKeyMaxLength> key{};
                            encodeExtentKey(forkType, fileId, recStart, key.data(),
                                            static_cast<std::uint16_t>(key.size()));
                            const std::int32_t rr = m_overflowTree->replaceRecordData(
                                key.data(), kExtentKeyMaxLength, rec.data(),
                                kExtentOverflowRecordSize, extentKeyCompare, nullptr);
                            if (rr != kFsOk)
                            {
                                return rr;
                            }
                            fork.totalBlocks += blockCount;
                            return kFsOk;
                        }
                    }
                    if (last + 1 < 8)
                    {
                        const std::uint32_t slot = static_cast<std::uint32_t>(last + 1);
                        Extent neu{};
                        neu.startBlock = startAbn;
                        neu.blockCount = blockCount;
                        encodeExtentDescriptor(rec.data() + slot * 8, neu);
                        std::array<std::uint8_t, kExtentKeyMaxLength> key{};
                        encodeExtentKey(forkType, fileId, recStart, key.data(),
                                        static_cast<std::uint16_t>(key.size()));
                        const std::int32_t rr = m_overflowTree->replaceRecordData(
                            key.data(), kExtentKeyMaxLength, rec.data(), kExtentOverflowRecordSize,
                            extentKeyCompare, nullptr);
                        if (rr != kFsOk)
                        {
                            return rr;
                        }
                        fork.totalBlocks += blockCount;
                        return kFsOk;
                    }
                }
            }

            // New overflow record keyed at the first logical block it describes.
            std::memset(rec.data(), 0, rec.size());
            Extent neu{};
            neu.startBlock = startAbn;
            neu.blockCount = blockCount;
            encodeExtentDescriptor(rec.data(), neu);

            std::array<std::uint8_t, kExtentKeyMaxLength> key{};
            encodeExtentKey(forkType, fileId, logicalStart, key.data(),
                            static_cast<std::uint16_t>(key.size()));
            const std::int32_t ir =
                m_overflowTree->insert(key.data(), kExtentKeyMaxLength, rec.data(),
                                       kExtentOverflowRecordSize, extentKeyCompare, nullptr);
            if (ir != kFsOk)
            {
                return ir;
            }
            fork.totalBlocks += blockCount;
            return kFsOk;
        }

        std::int32_t ExtentMap::appendExtentForFile(ForkData &fork, std::uint32_t fileId,
                                                    std::uint8_t forkType, std::uint32_t startAbn,
                                                    std::uint32_t blockCount)
        {
            const std::int32_t inlineRc = appendExtent(fork, startAbn, blockCount);
            if (inlineRc == kFsOk)
            {
                return kFsOk;
            }
            if (inlineRc != kFsErrNoSpace)
            {
                return inlineRc;
            }
            return appendOverflow(fork, fileId, forkType, startAbn, blockCount);
        }

        std::int32_t ExtentMap::forEachOverflowExtent(
            std::uint32_t fileId, std::uint8_t forkType,
            bool (*visit)(std::uint32_t startAbn, std::uint32_t blockCount, void *ctx), void *ctx)
        {
            if (m_overflowTree == nullptr || visit == nullptr)
            {
                return kFsOk;
            }

            // Walk by repeatedly searching for the next record of this file.
            std::uint32_t startHint = 0;
            for (;;)
            {
                std::array<std::uint8_t, kExtentKeyMaxLength> key{};
                encodeExtentKey(forkType, fileId, startHint, key.data(),
                                static_cast<std::uint16_t>(key.size()));

                std::uint32_t nodeNum = 0;
                std::uint16_t recIndex = 0;
                bool found = false;
                const std::int32_t sr =
                    m_overflowTree->search(key.data(), kExtentKeyMaxLength, extentKeyCompare,
                                           nullptr, nodeNum, recIndex, found);
                if (sr != kFsOk)
                {
                    return sr;
                }

                const std::int32_t rn = m_overflowTree->readNode(nodeNum);
                if (rn != kFsOk)
                {
                    return rn;
                }

                // If exact miss, recIndex is the first greater key — use it if same file.
                std::uint16_t idx = found ? recIndex : recIndex;
                std::uint16_t keyLen = 0;
                const std::uint8_t *rk = m_overflowTree->recordKey(idx, keyLen);
                if (rk == nullptr || keyLen < kExtentKeyMaxLength || rk[0] != forkType ||
                    loadBe32(rk + 2) != fileId)
                {
                    // Try previous if we landed past the file's records.
                    if (!found && idx > 0)
                    {
                        idx = static_cast<std::uint16_t>(idx - 1);
                        rk = m_overflowTree->recordKey(idx, keyLen);
                    }
                    if (rk == nullptr || keyLen < kExtentKeyMaxLength || rk[0] != forkType ||
                        loadBe32(rk + 2) != fileId)
                    {
                        return kFsOk;
                    }
                    if (loadBe32(rk + 6) < startHint)
                    {
                        return kFsOk;
                    }
                }

                const std::uint32_t recStart = loadBe32(rk + 6);
                if (recStart < startHint && !found)
                {
                    // Need the next record after this one — bump hint past this record.
                    std::uint16_t dataLen = 0;
                    const std::uint8_t *data = m_overflowTree->recordData(idx, dataLen);
                    std::uint32_t covered = 0;
                    if (data != nullptr && dataLen >= kExtentOverflowRecordSize)
                    {
                        for (std::uint32_t i = 0; i < 8; ++i)
                        {
                            covered += decodeExtentDescriptor(data + i * 8).blockCount;
                        }
                    }
                    startHint = recStart + (covered > 0 ? covered : 1);
                    continue;
                }

                std::uint16_t dataLen = 0;
                const std::uint8_t *data = m_overflowTree->recordData(idx, dataLen);
                if (data == nullptr || dataLen < kExtentOverflowRecordSize)
                {
                    return kFsErrCorrupt;
                }

                std::uint32_t covered = 0;
                for (std::uint32_t i = 0; i < 8; ++i)
                {
                    const Extent e = decodeExtentDescriptor(data + i * 8);
                    if (e.blockCount == 0)
                    {
                        break;
                    }
                    if (!visit(e.startBlock, e.blockCount, ctx))
                    {
                        return kFsOk;
                    }
                    covered += e.blockCount;
                }

                startHint = recStart + (covered > 0 ? covered : 1);
            }
        }

        std::int32_t ExtentMap::removeOverflowForFile(std::uint32_t fileId, std::uint8_t forkType)
        {
            if (m_overflowTree == nullptr)
            {
                return kFsOk;
            }

            for (;;)
            {
                std::array<std::uint8_t, kExtentKeyMaxLength> probe{};
                encodeExtentKey(forkType, fileId, 0, probe.data(),
                                static_cast<std::uint16_t>(probe.size()));

                std::uint32_t nodeNum = 0;
                std::uint16_t recIndex = 0;
                bool found = false;
                const std::int32_t sr =
                    m_overflowTree->search(probe.data(), kExtentKeyMaxLength, extentKeyCompare,
                                           nullptr, nodeNum, recIndex, found);
                if (sr != kFsOk)
                {
                    return sr;
                }

                // Empty tree (no root / no leaf records).
                if (nodeNum == 0)
                {
                    return kFsOk;
                }

                const std::int32_t rn = m_overflowTree->readNode(nodeNum);
                if (rn != kFsOk)
                {
                    return rn;
                }

                // search() insertion point is the first key > probe. For probe
                // startBlock=0 that is the first overflow record for this file,
                // if any exist.
                std::uint16_t idx = recIndex;
                std::uint16_t keyLen = 0;
                const std::uint8_t *rk = nullptr;
                if (found)
                {
                    rk = m_overflowTree->recordKey(idx, keyLen);
                }
                else
                {
                    // Prefer the key at the insertion point; if it is past this
                    // file's range, the predecessor may still belong to us.
                    rk = m_overflowTree->recordKey(idx, keyLen);
                    if (rk == nullptr || keyLen < kExtentKeyMaxLength || rk[0] != forkType ||
                        loadBe32(rk + 2) != fileId)
                    {
                        if (idx == 0)
                        {
                            return kFsOk;
                        }
                        idx = static_cast<std::uint16_t>(idx - 1);
                        rk = m_overflowTree->recordKey(idx, keyLen);
                    }
                }

                if (rk == nullptr || keyLen < kExtentKeyMaxLength || rk[0] != forkType ||
                    loadBe32(rk + 2) != fileId)
                {
                    return kFsOk;
                }

                std::array<std::uint8_t, kExtentKeyMaxLength> delKey{};
                std::memcpy(delKey.data(), rk, kExtentKeyMaxLength);
                const std::int32_t rr = m_overflowTree->remove(delKey.data(), kExtentKeyMaxLength,
                                                               extentKeyCompare, nullptr);
                if (rr == kFsErrNotFound)
                {
                    return kFsOk;
                }
                if (rr != kFsOk)
                {
                    return rr;
                }
            }
        }

        std::int32_t ExtentMap::addBadBlockExtent(std::uint32_t startAbn, std::uint32_t blockCount)
        {
            if (m_overflowTree == nullptr || blockCount == 0)
            {
                return kFsErrInvalid;
            }

            // Sparse identity: key.startBlock matches physical start (TN1150 bad-block file).
            std::array<std::uint8_t, kExtentOverflowRecordSize> rec{};
            std::memset(rec.data(), 0, rec.size());
            Extent neu{};
            neu.startBlock = startAbn;
            neu.blockCount = blockCount;
            encodeExtentDescriptor(rec.data(), neu);

            std::array<std::uint8_t, kExtentKeyMaxLength> key{};
            encodeExtentKey(kForkTypeData, kCnBadBlockFile, startAbn, key.data(),
                            static_cast<std::uint16_t>(key.size()));

            // Replace if the same physical range was already spared.
            std::uint32_t nodeNum = 0;
            std::uint16_t recIndex = 0;
            bool found = false;
            const std::int32_t sr =
                m_overflowTree->search(key.data(), kExtentKeyMaxLength, extentKeyCompare, nullptr,
                                       nodeNum, recIndex, found);
            if (sr != kFsOk)
            {
                return sr;
            }
            if (found)
            {
                return m_overflowTree->replaceRecordData(key.data(), kExtentKeyMaxLength,
                                                         rec.data(), kExtentOverflowRecordSize,
                                                         extentKeyCompare, nullptr);
            }
            return m_overflowTree->insert(key.data(), kExtentKeyMaxLength, rec.data(),
                                          kExtentOverflowRecordSize, extentKeyCompare, nullptr);
        }

    }  // namespace hfsplus
}  // namespace fs
