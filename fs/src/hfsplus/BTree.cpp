#include "fs/hfsplus/BTree.h"

#include "fs/hfsplus/Endian.h"
#include "fs/hfsplus/Extents.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        namespace
        {
            std::uint16_t keyLenField(const std::uint8_t *key)
            {
                return loadBe16(key);
            }

            std::uint16_t alignUp2(std::uint32_t v)
            {
                return static_cast<std::uint16_t>((v + 1u) & ~1u);
            }

            // One shared leaf-snapshot buffer in BSS. Split builds left then right
            // into m_nodeBuf so we never place three 8 KiB arrays on the CLI stack
            // or blow the F207/F407 SRAM budget.
            std::array<std::uint8_t, kMaxNodeSize> g_splitSource{};
        }  // namespace

        std::uint16_t BTree::recordBytes(std::uint16_t keyLen, std::uint16_t dataLen)
        {
            const std::uint16_t keyEnd = alignUp2(2u + keyLen);
            return alignUp2(static_cast<std::uint32_t>(keyEnd) + dataLen);
        }

        std::uint32_t BTree::mapRecordCapacity(std::uint16_t nodeSize)
        {
            const std::uint32_t freeOffset =
                static_cast<std::uint32_t>(nodeSize) - 2u * (kBtHeaderNodeRecords + 1u);
            if (freeOffset <= kBtMapRecOffset)
            {
                return 0;
            }
            return (freeOffset - kBtMapRecOffset) * 8u;
        }

        void BTree::bind(BlockIo *io, ForkData *fork, std::uint8_t *nodeBuf)
        {
            m_io = io;
            m_fork = fork;
            m_nodeBuf = nodeBuf;
            m_journal = nullptr;
            m_header = {};
        }

        void BTree::parseDesc(const std::uint8_t *buf, NodeDesc &d) const
        {
            d.fLink = loadBe32(buf + 0);
            d.bLink = loadBe32(buf + 4);
            d.kind = buf[8];
            d.height = buf[9];
            d.numRecords = loadBe16(buf + 10);
        }

        void BTree::writeDesc(std::uint8_t *buf, const NodeDesc &d) const
        {
            storeBe32(buf + 0, d.fLink);
            storeBe32(buf + 4, d.bLink);
            buf[8] = d.kind;
            buf[9] = d.height;
            storeBe16(buf + 10, d.numRecords);
            storeBe16(buf + 12, 0);
        }

        std::uint16_t BTree::recordOffset(const std::uint8_t *buf, std::uint16_t index) const
        {
            const std::uint16_t nodeSize = m_header.nodeSize;
            const std::uint16_t tableBase = static_cast<std::uint16_t>(nodeSize - 2 * (index + 1));
            return loadBe16(buf + tableBase);
        }

        void BTree::setRecordOffset(std::uint8_t *buf, std::uint16_t index, std::uint16_t off) const
        {
            const std::uint16_t nodeSize = m_header.nodeSize;
            const std::uint16_t tableBase = static_cast<std::uint16_t>(nodeSize - 2 * (index + 1));
            storeBe16(buf + tableBase, off);
        }

        std::uint16_t BTree::recordDataOffset(const std::uint8_t *buf, std::uint16_t index) const
        {
            const std::uint16_t off = recordOffset(buf, index);
            const std::uint16_t keyLen = keyLenField(buf + off);
            return alignUp2(static_cast<std::uint32_t>(off) + 2u + keyLen);
        }

        std::uint16_t BTree::freeSpace(const std::uint8_t *buf) const
        {
            NodeDesc d{};
            parseDesc(buf, d);
            const std::uint16_t tableStart =
                static_cast<std::uint16_t>(m_header.nodeSize - 2 * (d.numRecords + 1));
            const std::uint16_t lastRecEnd = (d.numRecords == 0)
                                                 ? static_cast<std::uint16_t>(kBtNodeDescSize)
                                                 : recordOffset(buf, d.numRecords);
            if (tableStart <= lastRecEnd)
            {
                return 0;
            }
            return static_cast<std::uint16_t>(tableStart - lastRecEnd);
        }

        std::int32_t BTree::readNodeInternal(std::uint32_t nodeNum, std::uint8_t *buf)
        {
            if (m_io == nullptr || m_fork == nullptr || buf == nullptr)
            {
                return kFsErrInvalid;
            }
            const std::uint64_t off = static_cast<std::uint64_t>(nodeNum) * m_header.nodeSize;
            return ExtentMap::readFork(*m_io, *m_fork, off, buf, m_header.nodeSize);
        }

        std::int32_t BTree::writeNodeInternal(std::uint32_t nodeNum, const std::uint8_t *buf)
        {
            if (m_io == nullptr || m_fork == nullptr || buf == nullptr)
            {
                return kFsErrInvalid;
            }
            const std::uint64_t off = static_cast<std::uint64_t>(nodeNum) * m_header.nodeSize;

            // Stage catalog/extents node payloads into the redo journal when a
            // transaction is open so commit() has something to replay.
            if (m_journal != nullptr && m_journal->enabled() && m_journal->inTransaction())
            {
                const std::uint32_t blockSize = m_io->blockSize();
                if (blockSize == 0 || (m_header.nodeSize % blockSize) != 0)
                {
                    return kFsErrCorrupt;
                }
                const std::uint32_t blocksPerNode = m_header.nodeSize / blockSize;
                const std::uint32_t firstLogical = static_cast<std::uint32_t>(off / blockSize);
                for (std::uint32_t i = 0; i < blocksPerNode; ++i)
                {
                    std::uint32_t phys = 0;
                    const std::int32_t rr =
                        ExtentMap::resolve(*m_fork, firstLogical + i, phys);
                    if (rr != kFsOk)
                    {
                        return rr;
                    }
                    const std::int32_t lr =
                        m_journal->logBlock(phys, buf + i * blockSize, blockSize);
                    if (lr != kFsOk)
                    {
                        return lr;
                    }
                }
            }

            return ExtentMap::writeFork(*m_io, *m_fork, off, buf, m_header.nodeSize);
        }

        std::int32_t BTree::readNode(std::uint32_t nodeNum)
        {
            return readNodeInternal(nodeNum, m_nodeBuf);
        }

        std::int32_t BTree::writeNode(std::uint32_t nodeNum)
        {
            return writeNodeInternal(nodeNum, m_nodeBuf);
        }

        std::int32_t BTree::readHeader(BtHeader &out)
        {
            const std::int32_t rc = readNode(0);
            if (rc != kFsOk)
            {
                return rc;
            }

            NodeDesc d{};
            parseDesc(m_nodeBuf, d);
            if (d.kind != kNodeHeader)
            {
                return kFsErrCorrupt;
            }

            // BTHeaderRec (TN1150): reserved1 at 30, clumpSize at 32, btreeType at 36,
            // keyCompareType at 37, attributes at 38.
            const std::uint8_t *h = m_nodeBuf + kBtNodeDescSize;
            out.depth = loadBe16(h + 0);
            out.root = loadBe32(h + 2);
            out.leafRecords = loadBe32(h + 6);
            out.firstLeaf = loadBe32(h + 10);
            out.lastLeaf = loadBe32(h + 14);
            out.nodeSize = loadBe16(h + 18);
            out.maxKeyLength = loadBe16(h + 20);
            out.totalNodes = loadBe32(h + 22);
            out.freeNodes = loadBe32(h + 26);
            out.clumpSize = loadBe32(h + 32);
            out.btreeType = h[36];
            out.keyCompareType = h[37];
            out.attributes = loadBe32(h + 38);
            if (out.nodeSize < kBtNodeDescSize + kBtHeaderRecSize || out.nodeSize > kMaxNodeSize ||
                (out.nodeSize & (out.nodeSize - 1)) != 0)
            {
                return kFsErrCorrupt;
            }
            if (out.freeNodes > out.totalNodes)
            {
                return kFsErrCorrupt;
            }
            m_header = out;
            return kFsOk;
        }

        std::int32_t BTree::writeHeader(const BtHeader &hdr)
        {
            m_header = hdr;
            std::memset(m_nodeBuf, 0, hdr.nodeSize);

            NodeDesc d{};
            d.kind = kNodeHeader;
            d.height = 0;
            d.numRecords = kBtHeaderNodeRecords;
            writeDesc(m_nodeBuf, d);

            std::uint8_t *h = m_nodeBuf + kBtNodeDescSize;
            storeBe16(h + 0, hdr.depth);
            storeBe32(h + 2, hdr.root);
            storeBe32(h + 6, hdr.leafRecords);
            storeBe32(h + 10, hdr.firstLeaf);
            storeBe32(h + 14, hdr.lastLeaf);
            storeBe16(h + 18, hdr.nodeSize);
            storeBe16(h + 20, hdr.maxKeyLength);
            storeBe32(h + 22, hdr.totalNodes);
            storeBe32(h + 26, hdr.freeNodes);
            storeBe16(h + 30, 0);
            storeBe32(h + 32, hdr.clumpSize);
            h[36] = hdr.btreeType;
            h[37] = hdr.keyCompareType;
            storeBe32(h + 38, hdr.attributes);

            const std::uint16_t freeOffset =
                static_cast<std::uint16_t>(hdr.nodeSize - 2 * (kBtHeaderNodeRecords + 1));
            setRecordOffset(m_nodeBuf, 0, kBtNodeDescSize);
            setRecordOffset(m_nodeBuf, 1, kBtHeaderDataOffset);
            setRecordOffset(m_nodeBuf, 2, kBtMapRecOffset);
            setRecordOffset(m_nodeBuf, 3, freeOffset);

            // Map record is the node bitmap: bit i set means node i is allocated.
            // Nodes are handed out sequentially and never reclaimed, so the used
            // prefix is exactly totalNodes - freeNodes.
            const std::uint32_t used = hdr.totalNodes - hdr.freeNodes;
            const std::uint32_t capacity = mapRecordCapacity(hdr.nodeSize);
            std::uint8_t *map = m_nodeBuf + kBtMapRecOffset;
            for (std::uint32_t i = 0; i < used && i < capacity; ++i)
            {
                map[i >> 3] |= static_cast<std::uint8_t>(0x80u >> (i & 7u));
            }

            return writeNode(0);
        }

        const std::uint8_t *BTree::recordKey(std::uint16_t index, std::uint16_t &keyLen) const
        {
            const std::uint16_t off = recordOffset(m_nodeBuf, index);
            const std::uint8_t *rec = m_nodeBuf + off;
            keyLen = keyLenField(rec);
            return rec + 2;
        }

        const std::uint8_t *BTree::recordData(std::uint16_t index, std::uint16_t &dataLen) const
        {
            const std::uint16_t dataOff = recordDataOffset(m_nodeBuf, index);
            const std::uint16_t nextOff =
                recordOffset(m_nodeBuf, static_cast<std::uint16_t>(index + 1));
            dataLen = (nextOff > dataOff) ? static_cast<std::uint16_t>(nextOff - dataOff) : 0;
            return m_nodeBuf + dataOff;
        }

        std::int32_t BTree::searchNode(const std::uint8_t *key, std::uint16_t keyLen,
                                       KeyCompare cmp, void *ctx, std::uint16_t &recordIndex,
                                       bool &found) const
        {
            NodeDesc d{};
            parseDesc(m_nodeBuf, d);
            found = false;
            recordIndex = 0;

            std::int32_t lo = 0;
            std::int32_t hi = static_cast<std::int32_t>(d.numRecords) - 1;
            std::int32_t result = 1;

            while (lo <= hi)
            {
                const std::int32_t mid = (lo + hi) / 2;
                std::uint16_t recKeyLen = 0;
                const std::uint8_t *recKey = recordKey(static_cast<std::uint16_t>(mid), recKeyLen);
                result = cmp(key, keyLen, recKey, recKeyLen, ctx);
                if (result == 0)
                {
                    recordIndex = static_cast<std::uint16_t>(mid);
                    found = true;
                    return kFsOk;
                }

                if (result < 0)
                {
                    hi = mid - 1;
                }
                else
                {
                    lo = mid + 1;
                }
            }

            recordIndex = static_cast<std::uint16_t>(lo);
            return kFsOk;
        }

        std::int32_t BTree::search(const std::uint8_t *key, std::uint16_t keyLen, KeyCompare cmp,
                                   void *ctx, std::uint32_t &nodeNum, std::uint16_t &recordIndex,
                                   bool &found)
        {
            if (m_header.root == 0)
            {
                found = false;
                nodeNum = 0;
                recordIndex = 0;
                return kFsOk;
            }

            nodeNum = m_header.root;
            for (std::uint32_t depth = 0; depth < 32; ++depth)
            {
                const std::int32_t rc = readNode(nodeNum);
                if (rc != kFsOk)
                {
                    return rc;
                }

                NodeDesc d{};
                parseDesc(m_nodeBuf, d);
                if (d.numRecords == 0)
                {
                    found = false;
                    recordIndex = 0;
                    return (d.kind == kNodeLeaf) ? kFsOk : kFsErrCorrupt;
                }

                if (d.kind == kNodeLeaf)
                {
                    return searchNode(key, keyLen, cmp, ctx, recordIndex, found);
                }

                // Index: follow child of the last record whose key <= search key.
                std::uint16_t childIdx = 0;
                for (std::uint16_t i = 0; i < d.numRecords; ++i)
                {
                    std::uint16_t recKeyLen = 0;
                    const std::uint8_t *recKey = recordKey(i, recKeyLen);
                    if (cmp(key, keyLen, recKey, recKeyLen, ctx) >= 0)
                    {
                        childIdx = i;
                    }
                    else
                    {
                        break;
                    }
                }

                std::uint16_t dummy = 0;
                const std::uint8_t *data = recordData(childIdx, dummy);
                if (data == nullptr)
                {
                    return kFsErrCorrupt;
                }

                const std::uint32_t next = loadBe32(data);
                if (next == 0 || next == nodeNum || next >= m_header.totalNodes)
                {
                    return kFsErrCorrupt;
                }

                nodeNum = next;
            }

            return kFsErrCorrupt;
        }

        std::int32_t BTree::insertRecord(std::uint8_t *buf, std::uint16_t index,
                                         const std::uint8_t *key, std::uint16_t keyLen,
                                         const std::uint8_t *data, std::uint16_t dataLen)
        {
            NodeDesc d{};
            parseDesc(buf, d);
            if (index > d.numRecords)
            {
                return kFsErrInvalid;
            }

            const std::uint16_t recSize = recordBytes(keyLen, dataLen);
            if (freeSpace(buf) < recSize + 2)
            {
                return kFsErrNoSpace;
            }

            std::array<std::uint16_t, 256> offs{};
            if (static_cast<std::size_t>(d.numRecords) + 1u >= offs.size())
            {
                return kFsErrNoSpace;
            }

            for (std::uint16_t i = 0; i <= d.numRecords; ++i)
            {
                offs[i] = recordOffset(buf, i);
            }

            const std::uint16_t startOff =
                (index == d.numRecords) ? offs[d.numRecords] : offs[index];
            const std::uint16_t oldEnd = offs[d.numRecords];
            if (oldEnd > startOff)
            {
                std::memmove(buf + startOff + recSize, buf + startOff, oldEnd - startOff);
            }

            std::memset(buf + startOff, 0, recSize);
            storeBe16(buf + startOff, keyLen);
            std::memcpy(buf + startOff + 2, key, keyLen);
            const std::uint16_t dataOff =
                alignUp2(static_cast<std::uint32_t>(startOff) + 2u + keyLen);
            std::memcpy(buf + dataOff, data, dataLen);

            for (std::uint16_t i = 0; i < index; ++i)
            {
                setRecordOffset(buf, i, offs[i]);
            }

            setRecordOffset(buf, index, startOff);
            for (std::uint16_t i = index; i < d.numRecords; ++i)
            {
                setRecordOffset(buf, static_cast<std::uint16_t>(i + 1),
                                static_cast<std::uint16_t>(offs[i] + recSize));
            }

            setRecordOffset(buf, static_cast<std::uint16_t>(d.numRecords + 1),
                            static_cast<std::uint16_t>(oldEnd + recSize));
            d.numRecords++;
            writeDesc(buf, d);
            return kFsOk;
        }

        std::int32_t BTree::deleteRecord(std::uint8_t *buf, std::uint16_t index)
        {
            NodeDesc d{};
            parseDesc(buf, d);
            if (index >= d.numRecords)
            {
                return kFsErrInvalid;
            }

            const std::uint16_t delOff = recordOffset(buf, index);
            const std::uint16_t nextRecOff =
                recordOffset(buf, static_cast<std::uint16_t>(index + 1));
            const std::uint16_t delLen = static_cast<std::uint16_t>(nextRecOff - delOff);
            const std::uint16_t oldEnd = recordOffset(buf, d.numRecords);
            const std::uint16_t tailLen = static_cast<std::uint16_t>(oldEnd - nextRecOff);

            if (tailLen > 0)
            {
                std::memmove(buf + delOff, buf + nextRecOff, tailLen);
            }

            for (std::uint16_t i = index + 1; i <= d.numRecords; ++i)
            {
                setRecordOffset(buf, static_cast<std::uint16_t>(i - 1),
                                static_cast<std::uint16_t>(recordOffset(buf, i) - delLen));
            }

            d.numRecords--;
            writeDesc(buf, d);
            return kFsOk;
        }

        std::uint32_t BTree::allocateNode()
        {
            if (m_fork == nullptr || m_header.freeNodes == 0 ||
                m_header.freeNodes > m_header.totalNodes)
            {
                return 0;
            }

            const std::uint32_t n = m_header.totalNodes - m_header.freeNodes;
            if (n >= mapRecordCapacity(m_header.nodeSize))
            {
                return 0;
            }

            --m_header.freeNodes;
            return n;
        }

        std::int32_t BTree::splitLeaf(std::uint32_t leafNum, const std::uint8_t *key,
                                      std::uint16_t keyLen, const std::uint8_t *data,
                                      std::uint16_t dataLen, KeyCompare cmp, void *ctx,
                                      std::uint8_t *promoteKey, std::uint16_t &promoteKeyLen,
                                      std::uint32_t &newRightNode)
        {
            const std::int32_t rr = readNode(leafNum);
            if (rr != kFsOk)
            {
                return rr;
            }

            std::uint16_t idx = 0;
            bool found = false;
            searchNode(key, keyLen, cmp, ctx, idx, found);
            if (found)
            {
                return kFsErrExists;
            }

            NodeDesc src{};
            parseDesc(m_nodeBuf, src);
            if (src.numRecords < 1)
            {
                return kFsErrNoSpace;
            }

            // Snapshot the full leaf; merged (existing + new) does not fit in one node.
            static_assert(kCatalogNodeSize <= kMaxNodeSize, "split scratch sized for max node");
            const std::uint32_t origBLink = src.bLink;
            const std::uint32_t origFLink = src.fLink;
            std::memcpy(g_splitSource.data(), m_nodeBuf, m_header.nodeSize);

            const std::uint16_t total = static_cast<std::uint16_t>(src.numRecords + 1);
            const std::uint16_t mid = static_cast<std::uint16_t>(total / 2);
            if (mid == 0 || mid >= total)
            {
                return kFsErrNoSpace;
            }

            auto keyFromSource = [this](std::uint16_t index, std::uint16_t &outKeyLen) {
                const std::uint16_t off = recordOffset(g_splitSource.data(), index);
                const std::uint8_t *rec = g_splitSource.data() + off;
                outKeyLen = keyLenField(rec);
                return rec + 2;
            };
            auto dataFromSource = [this](std::uint16_t index, std::uint16_t &outDataLen) {
                const std::uint16_t dataOff = recordDataOffset(g_splitSource.data(), index);
                const std::uint16_t nextOff =
                    recordOffset(g_splitSource.data(), static_cast<std::uint16_t>(index + 1));
                outDataLen = static_cast<std::uint16_t>(nextOff - dataOff);
                return g_splitSource.data() + dataOff;
            };

            auto fillHalf = [&](std::uint16_t begin, std::uint16_t end, std::uint16_t &outCount,
                                bool capturePromote) -> std::int32_t {
                std::memset(m_nodeBuf, 0, m_header.nodeSize);
                NodeDesc half{};
                half.kind = kNodeLeaf;
                half.height = 1;
                writeDesc(m_nodeBuf, half);
                setRecordOffset(m_nodeBuf, 0, kBtNodeDescSize);
                outCount = 0;
                for (std::uint16_t p = begin; p < end; ++p)
                {
                    std::array<std::uint8_t, kCatalogKeyMaxLength> kCopy{};
                    std::array<std::uint8_t, kCatalogRecordMax> dCopy{};
                    std::uint16_t kL = 0;
                    std::uint16_t dL = 0;

                    if (p == idx)
                    {
                        if (keyLen > kCopy.size() || dataLen > dCopy.size())
                        {
                            return kFsErrInvalid;
                        }
                        kL = keyLen;
                        dL = dataLen;
                        std::memcpy(kCopy.data(), key, keyLen);
                        std::memcpy(dCopy.data(), data, dataLen);
                    }
                    else
                    {
                        const std::uint16_t srcIdx =
                            static_cast<std::uint16_t>(p < idx ? p : (p - 1));
                        const std::uint8_t *k = keyFromSource(srcIdx, kL);
                        const std::uint8_t *dat = dataFromSource(srcIdx, dL);
                        if (kL > kCopy.size() || dL > dCopy.size())
                        {
                            return kFsErrCorrupt;
                        }
                        std::memcpy(kCopy.data(), k, kL);
                        std::memcpy(dCopy.data(), dat, dL);
                    }

                    if (capturePromote && outCount == 0)
                    {
                        promoteKeyLen = kL;
                        std::memcpy(promoteKey, kCopy.data(), kL);
                    }

                    const std::int32_t ir =
                        insertRecord(m_nodeBuf, outCount, kCopy.data(), kL, dCopy.data(), dL);
                    if (ir != kFsOk)
                    {
                        return ir;
                    }
                    ++outCount;
                }
                return kFsOk;
            };

            newRightNode = allocateNode();
            if (newRightNode == 0)
            {
                return kFsErrDiskFull;
            }

            // Persist totalNodes before writing the new leaf so a remount never
            // sees a child pointer past the on-disk header.
            const std::int32_t whEarly = writeHeader(m_header);
            if (whEarly != kFsOk)
            {
                return whEarly;
            }

            std::uint16_t leftCount = 0;
            const std::int32_t fl = fillHalf(0, mid, leftCount, false);
            if (fl != kFsOk)
            {
                return fl;
            }
            NodeDesc leftDesc{};
            parseDesc(m_nodeBuf, leftDesc);
            leftDesc.fLink = newRightNode;
            leftDesc.bLink = origBLink;
            writeDesc(m_nodeBuf, leftDesc);
            const std::int32_t wl = writeNode(leafNum);
            if (wl != kFsOk)
            {
                return wl;
            }

            std::uint16_t rightCount = 0;
            const std::int32_t fr = fillHalf(mid, total, rightCount, true);
            if (fr != kFsOk)
            {
                return fr;
            }
            NodeDesc rightDesc{};
            parseDesc(m_nodeBuf, rightDesc);
            rightDesc.bLink = leafNum;
            rightDesc.fLink = origFLink;
            writeDesc(m_nodeBuf, rightDesc);
            return writeNodeInternal(newRightNode, m_nodeBuf);
        }

        std::int32_t BTree::insertIntoIndex(std::uint32_t nodeNum, const std::uint8_t *key,
                                            std::uint16_t keyLen, std::uint32_t childNode,
                                            KeyCompare cmp, void *ctx)
        {
            const std::int32_t rc = readNode(nodeNum);
            if (rc != kFsOk)
            {
                return rc;
            }

            std::uint8_t childData[4];
            storeBe32(childData, childNode);

            NodeDesc d{};
            parseDesc(m_nodeBuf, d);
            const std::uint16_t recSize = recordBytes(keyLen, 4);
            if (freeSpace(m_nodeBuf) < recSize + 2)
            {
                // v1: index split not implemented
                return kFsErrNoSpace;
            }

            std::uint16_t idx = 0;
            bool found = false;
            searchNode(key, keyLen, cmp, ctx, idx, found);
            const std::int32_t ir = insertRecord(m_nodeBuf, idx, key, keyLen, childData, 4);
            if (ir != kFsOk)
            {
                return ir;
            }

            const std::int32_t wn = writeNode(nodeNum);
            if (wn != kFsOk)
            {
                return wn;
            }

            // Persist totalNodes / leaf links after splitLeaf allocated new nodes.
            return writeHeader(m_header);
        }

        std::int32_t BTree::insertIntoLeaf(std::uint32_t nodeNum, const std::uint8_t *key,
                                           std::uint16_t keyLen, const std::uint8_t *data,
                                           std::uint16_t dataLen, KeyCompare cmp, void *ctx)
        {
            const std::int32_t rc = readNode(nodeNum);
            if (rc != kFsOk)
            {
                return rc;
            }

            std::uint16_t idx = 0;
            bool found = false;
            searchNode(key, keyLen, cmp, ctx, idx, found);
            if (found)
            {
                return kFsErrExists;
            }

            const std::uint16_t recSize = recordBytes(keyLen, dataLen);
            if (freeSpace(m_nodeBuf) >= recSize + 2)
            {
                const std::int32_t ir = insertRecord(m_nodeBuf, idx, key, keyLen, data, dataLen);
                if (ir != kFsOk)
                {
                    return ir;
                }

                m_header.leafRecords++;
                const std::int32_t wn = writeNode(nodeNum);
                if (wn != kFsOk)
                {
                    return wn;
                }

                return writeHeader(m_header);
            }

            // Refuse to split if we cannot finish the structural update — a
            // half-applied split remounts as Corrupt.
            const std::uint32_t nodesNeeded = (m_header.depth <= 1) ? 2u : 1u;
            if (m_fork == nullptr || m_header.freeNodes < nodesNeeded)
            {
                return kFsErrDiskFull;
            }

            if (m_header.depth > 1)
            {
                const std::int32_t rr = readNodeInternal(m_header.root, g_splitSource.data());
                if (rr != kFsOk)
                {
                    return rr;
                }
                // Worst-case index record size; refuse before tearing the leaf.
                const std::uint16_t maxNeed = recordBytes(m_header.maxKeyLength, 4);
                if (freeSpace(g_splitSource.data()) < maxNeed + 2)
                {
                    return kFsErrNoSpace;
                }
            }

            std::array<std::uint8_t, kCatalogKeyMaxLength> promoteKey{};
            std::uint16_t promoteKeyLen = 0;
            std::uint32_t newRight = 0;
            const std::int32_t sp = splitLeaf(nodeNum, key, keyLen, data, dataLen, cmp, ctx,
                                              promoteKey.data(), promoteKeyLen, newRight);
            if (sp != kFsOk)
            {
                return sp;
            }

            m_header.leafRecords++;
            if (nodeNum == m_header.lastLeaf)
            {
                m_header.lastLeaf = newRight;
            }

            if (nodeNum == m_header.root || m_header.depth <= 1)
            {
                const std::uint32_t newRoot = allocateNode();
                if (newRoot == 0)
                {
                    return kFsErrDiskFull;
                }
                const std::int32_t whEarly = writeHeader(m_header);
                if (whEarly != kFsOk)
                {
                    return whEarly;
                }

                // First key of left leaf for index record 0.
                std::array<std::uint8_t, kCatalogKeyMaxLength> leftKey{};
                std::uint16_t leftKeyLen = 0;
                const std::int32_t rl = readNode(nodeNum);
                if (rl != kFsOk)
                {
                    return rl;
                }

                {
                    std::uint16_t kL = 0;
                    const std::uint8_t *k = recordKey(0, kL);
                    if (kL > leftKey.size())
                    {
                        return kFsErrCorrupt;
                    }
                    leftKeyLen = kL;
                    std::memcpy(leftKey.data(), k, kL);
                }

                std::memset(m_nodeBuf, 0, m_header.nodeSize);
                NodeDesc nd{};
                nd.kind = kNodeIndex;
                nd.height = 2;
                writeDesc(m_nodeBuf, nd);
                setRecordOffset(m_nodeBuf, 0, kBtNodeDescSize);

                std::uint8_t leftChild[4];
                storeBe32(leftChild, nodeNum);
                const std::int32_t i0 =
                    insertRecord(m_nodeBuf, 0, leftKey.data(), leftKeyLen, leftChild, 4);
                if (i0 != kFsOk)
                {
                    return i0;
                }

                std::uint8_t rightChild[4];
                storeBe32(rightChild, newRight);
                const std::int32_t i1 =
                    insertRecord(m_nodeBuf, 1, promoteKey.data(), promoteKeyLen, rightChild, 4);
                if (i1 != kFsOk)
                {
                    return i1;
                }

                m_header.root = newRoot;
                m_header.depth = 2;
                m_header.firstLeaf = nodeNum;
                m_header.lastLeaf = newRight;
                const std::int32_t wn = writeNode(newRoot);
                if (wn != kFsOk)
                {
                    return wn;
                }

                return writeHeader(m_header);
            }

            return insertIntoIndex(m_header.root, promoteKey.data(), promoteKeyLen, newRight, cmp,
                                   ctx);
        }

        std::int32_t BTree::insert(const std::uint8_t *key, std::uint16_t keyLen,
                                   const std::uint8_t *data, std::uint16_t dataLen, KeyCompare cmp,
                                   void *ctx)
        {
            if (key == nullptr || data == nullptr || m_nodeBuf == nullptr)
            {
                return kFsErrInvalid;
            }

            if (m_header.root == 0)
            {
                // Empty tree (header node only): promote node 1 to the first leaf.
                if (m_header.totalNodes < 2 || m_header.freeNodes < 1)
                {
                    return kFsErrNoSpace;
                }
                m_header.root = 1;
                m_header.firstLeaf = 1;
                m_header.lastLeaf = 1;
                m_header.depth = 1;
                m_header.freeNodes = m_header.totalNodes - 2;

                std::memset(m_nodeBuf, 0, m_header.nodeSize);
                NodeDesc ld{};
                ld.kind = kNodeLeaf;
                ld.height = 1;
                ld.numRecords = 0;
                writeDesc(m_nodeBuf, ld);
                setRecordOffset(m_nodeBuf, 0, kBtNodeDescSize);
                const std::int32_t wl = writeNode(1);
                if (wl != kFsOk)
                {
                    return wl;
                }

                const std::int32_t wh = writeHeader(m_header);
                if (wh != kFsOk)
                {
                    return wh;
                }
            }

            std::uint32_t nodeNum = 0;
            std::uint16_t recIdx = 0;
            bool found = false;
            const std::int32_t sr = search(key, keyLen, cmp, ctx, nodeNum, recIdx, found);
            if (sr != kFsOk)
            {
                return sr;
            }

            if (found)
            {
                return kFsErrExists;
            }

            std::uint32_t leafNum = nodeNum;
            const std::int32_t rn = readNode(nodeNum);
            if (rn != kFsOk)
            {
                return rn;
            }
            NodeDesc d{};
            parseDesc(m_nodeBuf, d);
            if (d.kind != kNodeLeaf)
            {
                // Search must land on a leaf; falling back to firstLeaf corrupts the tree.
                return kFsErrCorrupt;
            }

            return insertIntoLeaf(leafNum, key, keyLen, data, dataLen, cmp, ctx);
        }

        std::int32_t BTree::remove(const std::uint8_t *key, std::uint16_t keyLen, KeyCompare cmp,
                                   void *ctx)
        {
            std::uint32_t nodeNum = 0;
            std::uint16_t recIdx = 0;
            bool found = false;
            const std::int32_t sr = search(key, keyLen, cmp, ctx, nodeNum, recIdx, found);
            if (sr != kFsOk)
            {
                return sr;
            }

            if (!found)
            {
                return kFsErrNotFound;
            }

            const std::int32_t rc = readNode(nodeNum);
            if (rc != kFsOk)
            {
                return rc;
            }

            NodeDesc d{};
            parseDesc(m_nodeBuf, d);
            if (d.kind != kNodeLeaf)
            {
                return kFsErrInvalid;
            }

            deleteRecord(m_nodeBuf, recIdx);
            if (m_header.leafRecords > 0)
            {
                --m_header.leafRecords;
            }

            const std::int32_t wn = writeNode(nodeNum);
            if (wn != kFsOk)
            {
                return wn;
            }

            return writeHeader(m_header);
        }

        std::int32_t BTree::replaceRecordData(const std::uint8_t *key, std::uint16_t keyLen,
                                              const std::uint8_t *data, std::uint16_t dataLen,
                                              KeyCompare cmp, void *ctx)
        {
            if (key == nullptr || data == nullptr)
            {
                return kFsErrInvalid;
            }

            std::uint32_t nodeNum = 0;
            std::uint16_t recIdx = 0;
            bool found = false;
            const std::int32_t sr = search(key, keyLen, cmp, ctx, nodeNum, recIdx, found);
            if (sr != kFsOk)
            {
                return sr;
            }
            if (!found)
            {
                return kFsErrNotFound;
            }

            const std::int32_t rc = readNode(nodeNum);
            if (rc != kFsOk)
            {
                return rc;
            }

            NodeDesc d{};
            parseDesc(m_nodeBuf, d);
            if (d.kind != kNodeLeaf)
            {
                return kFsErrInvalid;
            }

            const std::uint16_t off = recordOffset(m_nodeBuf, recIdx);
            const std::uint16_t recKeyLen = loadBe16(m_nodeBuf + off);
            const std::uint16_t nextOff =
                recordOffset(m_nodeBuf, static_cast<std::uint16_t>(recIdx + 1));
            const std::uint16_t oldRecBytes = static_cast<std::uint16_t>(nextOff - off);
            const std::uint16_t newRecBytes = recordBytes(recKeyLen, dataLen);
            if (newRecBytes > oldRecBytes)
            {
                return kFsErrNoSpace;
            }

            const std::uint16_t dataOff = recordDataOffset(m_nodeBuf, recIdx);
            std::memcpy(m_nodeBuf + dataOff, data, dataLen);
            if (newRecBytes < oldRecBytes)
            {
                const std::uint16_t shrink = static_cast<std::uint16_t>(oldRecBytes - newRecBytes);
                const std::uint16_t tailStart = static_cast<std::uint16_t>(off + oldRecBytes);
                const std::uint16_t tailEnd = recordOffset(m_nodeBuf, d.numRecords);
                if (tailEnd > tailStart)
                {
                    std::memmove(m_nodeBuf + tailStart - shrink, m_nodeBuf + tailStart,
                                 tailEnd - tailStart);
                }
                for (std::uint16_t i = recIdx + 1; i <= d.numRecords; ++i)
                {
                    setRecordOffset(
                        m_nodeBuf, i,
                        static_cast<std::uint16_t>(recordOffset(m_nodeBuf, i) - shrink));
                }
            }

            return writeNode(nodeNum);
        }

    }  // namespace hfsplus
}  // namespace fs
