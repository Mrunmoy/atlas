#include "fs/hfsplus/BTree.h"

#include "fs/hfsplus/Endian.h"
#include "fs/hfsplus/Extents.h"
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
            std::uint16_t keyLenField(const std::uint8_t *key)
            {
                return loadBe16(key);
            }

            std::uint16_t alignUp2(std::uint32_t v)
            {
                return static_cast<std::uint16_t>((v + 1u) & ~1u);
            }

            // First kMaxNodeSize bytes of the shared CCM arena (FsCcmScratch).
            // Reinterpret so existing .data() call sites keep working.
            auto &g_splitSource =
                *reinterpret_cast<std::array<std::uint8_t, kMaxNodeSize> *>(g_fsCcmScratch);

            bool mapBitGet(const std::uint8_t *map, std::uint32_t nodeNum)
            {
                return (map[nodeNum >> 3] & static_cast<std::uint8_t>(0x80u >> (nodeNum & 7u))) !=
                       0;
            }

            void mapBitSet(std::uint8_t *map, std::uint32_t nodeNum)
            {
                map[nodeNum >> 3] |= static_cast<std::uint8_t>(0x80u >> (nodeNum & 7u));
            }

            void mapBitClear(std::uint8_t *map, std::uint32_t nodeNum)
            {
                map[nodeNum >> 3] &=
                    static_cast<std::uint8_t>(~(0x80u >> (nodeNum & 7u)));
            }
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

        std::uint32_t BTree::mapNodeBitCapacity(std::uint16_t nodeSize)
        {
            // TN1150: map record = nodeSize - 20 (descriptor + 2 offsets + 2 free).
            if (nodeSize < 20u)
            {
                return 0;
            }
            return (static_cast<std::uint32_t>(nodeSize) - 20u) * 8u;
        }

        void BTree::bind(BlockIo *io, ForkData *fork, std::uint8_t *nodeBuf)
        {
            m_io = io;
            m_fork = fork;
            m_nodeBuf = nodeBuf;
            m_journal = nullptr;
            m_extendFn = nullptr;
            m_extendCtx = nullptr;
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

        bool BTree::validateNodeRecords(const std::uint8_t *buf, const NodeDesc &d) const
        {
            const std::uint16_t nodeSize = m_header.nodeSize;
            const std::uint32_t tableBytes = 2u * (static_cast<std::uint32_t>(d.numRecords) + 1u);
            if (tableBytes > nodeSize || nodeSize - tableBytes < kBtNodeDescSize)
            {
                return false;
            }
            const std::uint16_t tableStart = static_cast<std::uint16_t>(nodeSize - tableBytes);

            std::uint16_t prevOff = static_cast<std::uint16_t>(kBtNodeDescSize);
            for (std::uint16_t i = 0; i < d.numRecords; ++i)
            {
                const std::uint16_t off = recordOffset(buf, i);
                const std::uint16_t nextOff = recordOffset(buf, static_cast<std::uint16_t>(i + 1));
                if (off < prevOff || off > tableStart || nextOff < off || nextOff > tableStart)
                {
                    return false;
                }

                const std::uint16_t keyLen = keyLenField(buf + off);
                const std::uint32_t keyEnd = static_cast<std::uint32_t>(off) + 2u + keyLen;
                if (keyLen > m_header.maxKeyLength || keyEnd > nextOff)
                {
                    return false;
                }
                prevOff = off;
            }
            return true;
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
            const std::int32_t rc =
                ExtentMap::readFork(*m_io, *m_fork, off, buf, m_header.nodeSize);
            if (rc != kFsOk)
            {
                return rc;
            }

            // Overlay in-flight journal payloads so deferred home writes still
            // read-your-writes within the open transaction.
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
                    bool found = false;
                    const std::int32_t lr =
                        m_journal->readLoggedBlock(phys, buf + i * blockSize, found);
                    if (lr != kFsOk)
                    {
                        return lr;
                    }
                }
            }

            // Reject corrupted leaf/index nodes before any caller (search, insert,
            // delete, enumeration) trusts numRecords, the offset table, or a
            // record's key length to index into this buffer. Header/map nodes use
            // fixed layouts decoded separately and are not covered here.
            NodeDesc d{};
            parseDesc(buf, d);
            if ((d.kind == kNodeLeaf || d.kind == kNodeIndex) && !validateNodeRecords(buf, d))
            {
                return kFsErrCorrupt;
            }
            return kFsOk;
        }

        std::int32_t BTree::writeNodeInternal(std::uint32_t nodeNum, const std::uint8_t *buf)
        {
            if (m_io == nullptr || m_fork == nullptr || buf == nullptr)
            {
                return kFsErrInvalid;
            }
            const std::uint64_t off = static_cast<std::uint64_t>(nodeNum) * m_header.nodeSize;

            // Stage catalog/extents node payloads into the redo journal when a
            // transaction is open. Home-block writes wait for commit() so a crash
            // before the dirty marker still leaves a clean, replayable volume.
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
                return kFsOk;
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

            // Preserve the on-disk map and header fLink (map-node chain) so free/allocate
            // holes survive header updates. Fresh volumes fall back to a dense used prefix.
            bool preserveMap = false;
            std::uint32_t preservedFLink = 0;
            if (readNodeInternal(0, g_splitSource.data()) == kFsOk &&
                g_splitSource[8] == kNodeHeader)
            {
                preserveMap = true;
                preservedFLink = loadBe32(g_splitSource.data() + 0);
            }

            std::memset(m_nodeBuf, 0, hdr.nodeSize);

            NodeDesc d{};
            d.fLink = preservedFLink;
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

            std::uint8_t *map = m_nodeBuf + kBtMapRecOffset;
            const std::uint32_t mapBytes =
                static_cast<std::uint32_t>(freeOffset) - kBtMapRecOffset;
            if (preserveMap)
            {
                std::memcpy(map, g_splitSource.data() + kBtMapRecOffset, mapBytes);
            }
            else
            {
                const std::uint32_t used = hdr.totalNodes - hdr.freeNodes;
                const std::uint32_t capacity = mapRecordCapacity(hdr.nodeSize);
                for (std::uint32_t i = 0; i < used && i < capacity; ++i)
                {
                    mapBitSet(map, i);
                }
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

        std::uint16_t BTree::currentNodeRecordCount() const
        {
            if (m_nodeBuf == nullptr)
            {
                return 0;
            }
            NodeDesc d{};
            parseDesc(m_nodeBuf, d);
            return d.numRecords;
        }

        std::uint32_t BTree::currentNodeBLink() const
        {
            if (m_nodeBuf == nullptr)
            {
                return 0;
            }
            NodeDesc d{};
            parseDesc(m_nodeBuf, d);
            return d.bLink;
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
            m_pathLen = 0;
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
                    if (m_pathLen < kMaxSearchDepth)
                    {
                        m_pathNode[m_pathLen] = nodeNum;
                        m_pathChildIdx[m_pathLen] = 0;
                        ++m_pathLen;
                    }
                    return (d.kind == kNodeLeaf) ? kFsOk : kFsErrCorrupt;
                }

                if (d.kind == kNodeLeaf)
                {
                    if (m_pathLen < kMaxSearchDepth)
                    {
                        m_pathNode[m_pathLen] = nodeNum;
                        m_pathChildIdx[m_pathLen] = 0;
                        ++m_pathLen;
                    }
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

                if (m_pathLen < kMaxSearchDepth)
                {
                    m_pathNode[m_pathLen] = nodeNum;
                    m_pathChildIdx[m_pathLen] = childIdx;
                    ++m_pathLen;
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

        std::uint32_t BTree::mapCoverage()
        {
            const std::uint32_t headerCap = mapRecordCapacity(m_header.nodeSize);
            const std::uint32_t mapCap = mapNodeBitCapacity(m_header.nodeSize);
            if (mapCap == 0 || g_splitSource[8] != kNodeHeader)
            {
                return headerCap;
            }

            std::uint32_t mapCount = 0;
            std::uint32_t n = loadBe32(g_splitSource.data() + 0);
            // Bound walks by totalNodes to avoid cycles on corrupt media.
            for (std::uint32_t guard = 0; n != 0 && guard < m_header.totalNodes; ++guard)
            {
                ++mapCount;
                if (readNodeInternal(n, m_nodeBuf) != kFsOk || m_nodeBuf[8] != kNodeMap)
                {
                    break;
                }
                n = loadBe32(m_nodeBuf + 0);
            }
            return headerCap + mapCount * mapCap;
        }

        std::int32_t BTree::initMapNode(std::uint32_t nodeNum, std::uint32_t fLink)
        {
            std::memset(m_nodeBuf, 0, m_header.nodeSize);
            NodeDesc d{};
            d.fLink = fLink;
            d.bLink = 0;
            d.kind = kNodeMap;
            d.height = 0;
            d.numRecords = 1;
            writeDesc(m_nodeBuf, d);

            const std::uint16_t mapBytes =
                static_cast<std::uint16_t>(m_header.nodeSize - 20u);
            const std::uint16_t mapEnd =
                static_cast<std::uint16_t>(kBtNodeDescSize + mapBytes);
            setRecordOffset(m_nodeBuf, 0, kBtNodeDescSize);
            setRecordOffset(m_nodeBuf, 1, mapEnd);
            return writeNodeInternal(nodeNum, m_nodeBuf);
        }

        bool BTree::getNodeMapBit(std::uint32_t nodeNum, bool &usedOut)
        {
            usedOut = false;
            if (nodeNum >= m_header.totalNodes)
            {
                return false;
            }

            const std::uint32_t headerCap = mapRecordCapacity(m_header.nodeSize);
            if (nodeNum < headerCap)
            {
                if (readNodeInternal(0, g_splitSource.data()) != kFsOk ||
                    g_splitSource[8] != kNodeHeader)
                {
                    return false;
                }
                usedOut = mapBitGet(g_splitSource.data() + kBtMapRecOffset, nodeNum);
                return true;
            }

            const std::uint32_t mapCap = mapNodeBitCapacity(m_header.nodeSize);
            if (mapCap == 0 || readNodeInternal(0, g_splitSource.data()) != kFsOk ||
                g_splitSource[8] != kNodeHeader)
            {
                return false;
            }

            std::uint32_t remain = nodeNum - headerCap;
            std::uint32_t mapNode = loadBe32(g_splitSource.data() + 0);
            for (std::uint32_t guard = 0; mapNode != 0 && guard < m_header.totalNodes; ++guard)
            {
                if (readNodeInternal(mapNode, m_nodeBuf) != kFsOk || m_nodeBuf[8] != kNodeMap)
                {
                    return false;
                }
                if (remain < mapCap)
                {
                    usedOut = mapBitGet(m_nodeBuf + kBtNodeDescSize, remain);
                    return true;
                }
                remain -= mapCap;
                mapNode = loadBe32(m_nodeBuf + 0);
            }
            return false;
        }

        std::int32_t BTree::setNodeMapBit(std::uint32_t nodeNum, bool used)
        {
            if (nodeNum == 0 || nodeNum >= m_header.totalNodes)
            {
                return kFsErrInvalid;
            }

            const std::uint32_t headerCap = mapRecordCapacity(m_header.nodeSize);
            if (nodeNum < headerCap)
            {
                if (readNodeInternal(0, g_splitSource.data()) != kFsOk ||
                    g_splitSource[8] != kNodeHeader)
                {
                    return kFsErrCorrupt;
                }
                std::uint8_t *map = g_splitSource.data() + kBtMapRecOffset;
                if (used)
                {
                    mapBitSet(map, nodeNum);
                }
                else
                {
                    mapBitClear(map, nodeNum);
                }
                return writeNodeInternal(0, g_splitSource.data());
            }

            const std::uint32_t mapCap = mapNodeBitCapacity(m_header.nodeSize);
            if (mapCap == 0 || readNodeInternal(0, g_splitSource.data()) != kFsOk ||
                g_splitSource[8] != kNodeHeader)
            {
                return kFsErrCorrupt;
            }

            std::uint32_t remain = nodeNum - headerCap;
            std::uint32_t mapNode = loadBe32(g_splitSource.data() + 0);
            for (std::uint32_t guard = 0; mapNode != 0 && guard < m_header.totalNodes; ++guard)
            {
                if (readNodeInternal(mapNode, m_nodeBuf) != kFsOk || m_nodeBuf[8] != kNodeMap)
                {
                    return kFsErrCorrupt;
                }
                if (remain < mapCap)
                {
                    std::uint8_t *map = m_nodeBuf + kBtNodeDescSize;
                    if (used)
                    {
                        mapBitSet(map, remain);
                    }
                    else
                    {
                        mapBitClear(map, remain);
                    }
                    return writeNodeInternal(mapNode, m_nodeBuf);
                }
                remain -= mapCap;
                mapNode = loadBe32(m_nodeBuf + 0);
            }
            return kFsErrCorrupt;
        }

        std::uint32_t BTree::allocateNodeFromMap()
        {
            if (m_header.freeNodes == 0)
            {
                return 0;
            }
            if (readNodeInternal(0, g_splitSource.data()) != kFsOk ||
                g_splitSource[8] != kNodeHeader)
            {
                return 0;
            }

            const std::uint32_t headerCap = mapRecordCapacity(m_header.nodeSize);
            const std::uint32_t headerLimit =
                (m_header.totalNodes < headerCap) ? m_header.totalNodes : headerCap;
            std::uint8_t *headerMap = g_splitSource.data() + kBtMapRecOffset;

            for (std::uint32_t n = 1; n < headerLimit; ++n)
            {
                if (mapBitGet(headerMap, n))
                {
                    continue;
                }

                mapBitSet(headerMap, n);
                --m_header.freeNodes;
                storeBe32(g_splitSource.data() + kBtNodeDescSize + 26, m_header.freeNodes);
                if (writeNodeInternal(0, g_splitSource.data()) != kFsOk)
                {
                    return 0;
                }
                return n;
            }

            // Overflow map nodes: bits for nodeNum >= headerCap.
            const std::uint32_t mapCap = mapNodeBitCapacity(m_header.nodeSize);
            if (mapCap == 0 || m_header.totalNodes <= headerCap)
            {
                return 0;
            }

            std::uint32_t mapNode = loadBe32(g_splitSource.data() + 0);
            std::uint32_t base = headerCap;
            for (std::uint32_t guard = 0; mapNode != 0 && guard < m_header.totalNodes; ++guard)
            {
                if (readNodeInternal(mapNode, m_nodeBuf) != kFsOk || m_nodeBuf[8] != kNodeMap)
                {
                    return 0;
                }

                std::uint8_t *map = m_nodeBuf + kBtNodeDescSize;
                const std::uint32_t limit =
                    (m_header.totalNodes < base + mapCap) ? m_header.totalNodes : (base + mapCap);
                for (std::uint32_t n = base; n < limit; ++n)
                {
                    const std::uint32_t local = n - base;
                    if (mapBitGet(map, local))
                    {
                        continue;
                    }
                    mapBitSet(map, local);
                    if (writeNodeInternal(mapNode, m_nodeBuf) != kFsOk)
                    {
                        return 0;
                    }
                    --m_header.freeNodes;
                    // Persist freeNodes in header (g_splitSource still holds it).
                    storeBe32(g_splitSource.data() + kBtNodeDescSize + 26, m_header.freeNodes);
                    if (writeNodeInternal(0, g_splitSource.data()) != kFsOk)
                    {
                        return 0;
                    }
                    return n;
                }

                base += mapCap;
                mapNode = loadBe32(m_nodeBuf + 0);
            }
            return 0;
        }

        std::uint32_t BTree::allocateNode()
        {
            if (m_fork == nullptr || m_header.freeNodes > m_header.totalNodes)
            {
                return 0;
            }

            const std::uint32_t fromMap = allocateNodeFromMap();
            if (fromMap != 0)
            {
                return fromMap;
            }

            // Free map exhausted (or freeNodes==0): grow the fork; add map nodes past
            // header map capacity (TN1150 kNodeMap chain via header fLink).
            if (m_extendFn == nullptr || m_header.nodeSize == 0)
            {
                return 0;
            }

            if (readNodeInternal(0, g_splitSource.data()) != kFsOk ||
                g_splitSource[8] != kNodeHeader)
            {
                return 0;
            }

            const std::uint32_t headerCap = mapRecordCapacity(m_header.nodeSize);
            const std::uint32_t mapCap = mapNodeBitCapacity(m_header.nodeSize);
            const std::uint32_t covered = mapCoverage();

            std::uint32_t addData = m_header.clumpSize / m_header.nodeSize;
            if (addData < 8u)
            {
                addData = 8u;
            }

            std::uint32_t addMap = 0;
            if (m_header.totalNodes + addData > covered)
            {
                if (mapCap == 0)
                {
                    return 0;
                }
                // Solve for extra map nodes needed to cover new total.
                for (std::uint32_t iter = 0; iter < 8u; ++iter)
                {
                    const std::uint32_t newTotal = m_header.totalNodes + addData + addMap;
                    std::uint32_t needMaps = 0;
                    if (newTotal > headerCap)
                    {
                        needMaps = (newTotal - headerCap + mapCap - 1u) / mapCap;
                    }
                    // Existing map node count from coverage.
                    const std::uint32_t haveMaps =
                        (covered > headerCap) ? (covered - headerCap) / mapCap : 0u;
                    const std::uint32_t wantExtra =
                        (needMaps > haveMaps) ? (needMaps - haveMaps) : 0u;
                    if (wantExtra == addMap)
                    {
                        break;
                    }
                    addMap = wantExtra;
                }
            }

            // Within header capacity only: clamp data growth to remaining header bits.
            if (m_header.totalNodes < headerCap && addMap == 0)
            {
                if (m_header.totalNodes + addData > headerCap)
                {
                    addData = headerCap - m_header.totalNodes;
                }
            }

            const std::uint32_t addNodes = addData + addMap;
            if (addNodes == 0)
            {
                return 0;
            }

            if (m_extendFn(m_extendCtx, addNodes) != kFsOk)
            {
                return 0;
            }

            if (readNodeInternal(0, g_splitSource.data()) != kFsOk ||
                g_splitSource[8] != kNodeHeader)
            {
                return 0;
            }

            const std::uint32_t oldTotal = m_header.totalNodes;
            m_header.totalNodes += addNodes;
            // New map nodes are used; only data nodes increase freeNodes.
            m_header.freeNodes += addData;
            storeBe32(g_splitSource.data() + kBtNodeDescSize + 22, m_header.totalNodes);
            storeBe32(g_splitSource.data() + kBtNodeDescSize + 26, m_header.freeNodes);

            // Clear header-map bits for any new nodes still inside header capacity.
            std::uint8_t *headerMap = g_splitSource.data() + kBtMapRecOffset;
            const std::uint32_t headerClearEnd =
                (m_header.totalNodes < headerCap) ? m_header.totalNodes : headerCap;
            for (std::uint32_t n = oldTotal; n < headerClearEnd; ++n)
            {
                mapBitClear(headerMap, n);
            }

            // Create and chain new map nodes at the start of the newly grown range when
            // growing past header capacity.
            std::uint32_t nextNew = oldTotal;
            if (addMap > 0)
            {
                std::uint32_t prevFLink = loadBe32(g_splitSource.data() + 0);
                // Append new map nodes: find tail of existing chain.
                std::uint32_t tail = 0;
                std::uint32_t walk = prevFLink;
                for (std::uint32_t guard = 0; walk != 0 && guard < oldTotal; ++guard)
                {
                    tail = walk;
                    if (readNodeInternal(walk, m_nodeBuf) != kFsOk || m_nodeBuf[8] != kNodeMap)
                    {
                        return 0;
                    }
                    walk = loadBe32(m_nodeBuf + 0);
                }

                std::uint32_t firstNewMap = 0;
                for (std::uint32_t i = 0; i < addMap; ++i)
                {
                    const std::uint32_t mapNodeNum = nextNew++;
                    if (i == 0)
                    {
                        firstNewMap = mapNodeNum;
                    }
                    const std::uint32_t fl =
                        (i + 1u < addMap) ? (mapNodeNum + 1u) : 0u;
                    if (initMapNode(mapNodeNum, fl) != kFsOk)
                    {
                        return 0;
                    }
                }

                if (tail == 0)
                {
                    storeBe32(g_splitSource.data() + 0, firstNewMap);
                }
                else
                {
                    if (readNodeInternal(tail, m_nodeBuf) != kFsOk)
                    {
                        return 0;
                    }
                    storeBe32(m_nodeBuf + 0, firstNewMap);
                    if (writeNodeInternal(tail, m_nodeBuf) != kFsOk)
                    {
                        return 0;
                    }
                }

                // Mark each new map node used in the map that describes it, and clear
                // bits for the free data nodes that follow.
                // Persist header (fLink + counts) before setNodeMapBit which re-reads it.
                if (writeNodeInternal(0, g_splitSource.data()) != kFsOk)
                {
                    return 0;
                }

                for (std::uint32_t i = 0; i < addMap; ++i)
                {
                    if (setNodeMapBit(oldTotal + i, true) != kFsOk)
                    {
                        return 0;
                    }
                }
                for (std::uint32_t n = oldTotal + addMap; n < m_header.totalNodes; ++n)
                {
                    if (setNodeMapBit(n, false) != kFsOk)
                    {
                        return 0;
                    }
                }
            }
            else
            {
                if (writeNodeInternal(0, g_splitSource.data()) != kFsOk)
                {
                    return 0;
                }
                // Clear overflow bits for newly added free data nodes when extending
                // inside existing map-node coverage.
                if (oldTotal >= headerCap)
                {
                    for (std::uint32_t n = oldTotal; n < m_header.totalNodes; ++n)
                    {
                        if (setNodeMapBit(n, false) != kFsOk)
                        {
                            return 0;
                        }
                    }
                }
            }

            return allocateNodeFromMap();
        }

        std::int32_t BTree::freeNode(std::uint32_t nodeNum)
        {
            if (nodeNum == 0 || nodeNum >= m_header.totalNodes || m_fork == nullptr)
            {
                return kFsErrInvalid;
            }

            bool used = false;
            if (!getNodeMapBit(nodeNum, used))
            {
                return kFsErrCorrupt;
            }
            if (!used)
            {
                return kFsErrInvalid;
            }

            const std::int32_t sr = setNodeMapBit(nodeNum, false);
            if (sr != kFsOk)
            {
                return sr;
            }

            if (readNodeInternal(0, g_splitSource.data()) != kFsOk ||
                g_splitSource[8] != kNodeHeader)
            {
                return kFsErrCorrupt;
            }
            ++m_header.freeNodes;
            storeBe32(g_splitSource.data() + kBtNodeDescSize + 26, m_header.freeNodes);
            return writeNodeInternal(0, g_splitSource.data());
        }

        std::int32_t BTree::ensureFreeNodes(std::uint32_t need)
        {
            if (m_header.freeNodes >= need)
            {
                return kFsOk;
            }

            // allocateNode() only takes the "grow the fork" branch once the
            // free-node map is fully exhausted (allocateNodeFromMap returns 0
            // only when freeNodes==0); a nonzero-but-insufficient freeNodes
            // (e.g. 2 free, 3 needed for a multi-level split cascade) would
            // otherwise let allocateNode() keep quietly recycling the same
            // handful of existing free nodes forever. Drain what's currently
            // free first (remembering the node numbers) so the next call is
            // forced to grow, then hand everything back.
            std::array<std::uint32_t, 8> drained{};
            std::uint32_t drainedCount = 0;
            std::int32_t result = kFsOk;

            while (m_header.freeNodes > 0 && result == kFsOk)
            {
                if (drainedCount >= drained.size())
                {
                    result = kFsErrCorrupt;
                    break;
                }
                const std::uint32_t n = allocateNode();
                if (n == 0)
                {
                    result = kFsErrDiskFull;
                    break;
                }
                drained[drainedCount++] = n;
            }

            while (result == kFsOk && m_header.freeNodes < need)
            {
                if (drainedCount >= drained.size())
                {
                    result = kFsErrCorrupt;
                    break;
                }
                const std::uint32_t n = allocateNode();
                if (n == 0)
                {
                    result = kFsErrDiskFull;
                    break;
                }
                drained[drainedCount++] = n;
            }

            for (std::uint32_t i = 0; i < drainedCount; ++i)
            {
                const std::int32_t fr = freeNode(drained[i]);
                if (fr != kFsOk && result == kFsOk)
                {
                    result = fr;
                }
            }
            return result;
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
            (void)searchNode(key, keyLen, cmp, ctx, idx, found);  // never fails; output params only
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

            static_assert(kCatalogNodeSize <= kMaxNodeSize, "split scratch sized for max node");
            const std::uint32_t origBLink = src.bLink;
            const std::uint32_t origFLink = src.fLink;
            const std::uint16_t total = static_cast<std::uint16_t>(src.numRecords + 1);
            const std::uint16_t mid = static_cast<std::uint16_t>(total / 2);
            if (mid == 0 || mid >= total)
            {
                return kFsErrNoSpace;
            }

            // Allocate (and persist header map) before snapshotting the leaf into
            // g_splitSource — allocateNode/writeHeader also use that scratch.
            newRightNode = allocateNode();
            if (newRightNode == 0)
            {
                return kFsErrDiskFull;
            }

            const std::int32_t whEarly = writeHeader(m_header);
            if (whEarly != kFsOk)
            {
                return whEarly;
            }

            const std::int32_t reread = readNode(leafNum);
            if (reread != kFsOk)
            {
                return reread;
            }
            std::memcpy(g_splitSource.data(), m_nodeBuf, m_header.nodeSize);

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

        std::int32_t BTree::findParent(std::uint32_t child, std::uint32_t &parentOut,
                                       std::uint16_t &childRecIndex)
        {
            for (std::uint8_t i = 1; i < m_pathLen; ++i)
            {
                if (m_pathNode[i] == child)
                {
                    parentOut = m_pathNode[i - 1];
                    childRecIndex = m_pathChildIdx[i - 1];
                    return kFsOk;
                }
            }

            // Fallback: scan allocated index nodes (clobbers m_nodeBuf).
            if (readNodeInternal(0, g_splitSource.data()) != kFsOk)
            {
                return kFsErrCorrupt;
            }
            const std::uint8_t *map = g_splitSource.data() + kBtMapRecOffset;
            for (std::uint32_t n = 1; n < m_header.totalNodes; ++n)
            {
                if (!mapBitGet(map, n))
                {
                    continue;
                }
                const std::int32_t rc = readNode(n);
                if (rc != kFsOk)
                {
                    return rc;
                }
                NodeDesc d{};
                parseDesc(m_nodeBuf, d);
                if (d.kind != kNodeIndex)
                {
                    continue;
                }
                for (std::uint16_t i = 0; i < d.numRecords; ++i)
                {
                    std::uint16_t dataLen = 0;
                    const std::uint8_t *data = recordData(i, dataLen);
                    if (data == nullptr || dataLen < 4)
                    {
                        return kFsErrCorrupt;
                    }
                    if (loadBe32(data) == child)
                    {
                        parentOut = n;
                        childRecIndex = i;
                        return kFsOk;
                    }
                }
            }
            return kFsErrNotFound;
        }

        std::int32_t BTree::splitIndex(std::uint32_t indexNum, const std::uint8_t *key,
                                       std::uint16_t keyLen, std::uint32_t childNode,
                                       KeyCompare cmp, void *ctx, std::uint8_t *promoteKey,
                                       std::uint16_t &promoteKeyLen, std::uint32_t &newRightNode)
        {
            const std::int32_t rr = readNode(indexNum);
            if (rr != kFsOk)
            {
                return rr;
            }

            std::uint16_t idx = 0;
            bool found = false;
            (void)searchNode(key, keyLen, cmp, ctx, idx, found);  // never fails; output params only

            NodeDesc src{};
            parseDesc(m_nodeBuf, src);
            if (src.numRecords < 1)
            {
                return kFsErrNoSpace;
            }

            const std::uint8_t srcHeight = src.height;
            const std::uint16_t total = static_cast<std::uint16_t>(src.numRecords + 1);
            const std::uint16_t mid = static_cast<std::uint16_t>(total / 2);
            if (mid == 0 || mid >= total)
            {
                return kFsErrNoSpace;
            }

            newRightNode = allocateNode();
            if (newRightNode == 0)
            {
                return kFsErrDiskFull;
            }
            const std::int32_t whEarly = writeHeader(m_header);
            if (whEarly != kFsOk)
            {
                return whEarly;
            }

            const std::int32_t reread = readNode(indexNum);
            if (reread != kFsOk)
            {
                return reread;
            }
            std::memcpy(g_splitSource.data(), m_nodeBuf, m_header.nodeSize);

            std::uint8_t childData[4];
            storeBe32(childData, childNode);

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
                half.kind = kNodeIndex;
                half.height = srcHeight;
                writeDesc(m_nodeBuf, half);
                setRecordOffset(m_nodeBuf, 0, kBtNodeDescSize);
                outCount = 0;
                for (std::uint16_t p = begin; p < end; ++p)
                {
                    std::array<std::uint8_t, kCatalogKeyMaxLength> kCopy{};
                    std::uint8_t dCopy[4];
                    std::uint16_t kL = 0;
                    std::uint16_t dL = 4;

                    if (p == idx)
                    {
                        if (keyLen > kCopy.size())
                        {
                            return kFsErrInvalid;
                        }
                        kL = keyLen;
                        std::memcpy(kCopy.data(), key, keyLen);
                        std::memcpy(dCopy, childData, 4);
                    }
                    else
                    {
                        const std::uint16_t srcIdx =
                            static_cast<std::uint16_t>(p < idx ? p : (p - 1));
                        const std::uint8_t *k = keyFromSource(srcIdx, kL);
                        const std::uint8_t *dat = dataFromSource(srcIdx, dL);
                        if (kL > kCopy.size() || dL < 4)
                        {
                            return kFsErrCorrupt;
                        }
                        std::memcpy(kCopy.data(), k, kL);
                        std::memcpy(dCopy, dat, 4);
                    }

                    if (capturePromote && outCount == 0)
                    {
                        promoteKeyLen = kL;
                        std::memcpy(promoteKey, kCopy.data(), kL);
                    }

                    const std::int32_t ir =
                        insertRecord(m_nodeBuf, outCount, kCopy.data(), kL, dCopy, 4);
                    if (ir != kFsOk)
                    {
                        return ir;
                    }
                    ++outCount;
                }
                return kFsOk;
            };

            std::uint16_t leftCount = 0;
            const std::int32_t fl = fillHalf(0, mid, leftCount, false);
            if (fl != kFsOk)
            {
                return fl;
            }
            const std::int32_t wl = writeNode(indexNum);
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
            if (freeSpace(m_nodeBuf) >= recSize + 2)
            {
                std::uint16_t idx = 0;
                bool found = false;
                (void)searchNode(key, keyLen, cmp, ctx, idx,
                                 found);  // never fails; output params only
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

                return writeHeader(m_header);
            }

            {
                const std::int32_t ef = ensureFreeNodes(1);
                if (ef != kFsOk)
                {
                    return ef;
                }
            }

            std::array<std::uint8_t, kCatalogKeyMaxLength> promoteKey{};
            std::uint16_t promoteKeyLen = 0;
            std::uint32_t newRight = 0;
            const std::int32_t sp = splitIndex(nodeNum, key, keyLen, childNode, cmp, ctx,
                                               promoteKey.data(), promoteKeyLen, newRight);
            if (sp != kFsOk)
            {
                return sp;
            }

            if (nodeNum == m_header.root)
            {
                {
                    const std::int32_t ef = ensureFreeNodes(1);
                    if (ef != kFsOk)
                    {
                        return ef;
                    }
                }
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

                NodeDesc oldRoot{};
                parseDesc(m_nodeBuf, oldRoot);
                const std::uint8_t newHeight =
                    static_cast<std::uint8_t>(oldRoot.height + 1);

                std::memset(m_nodeBuf, 0, m_header.nodeSize);
                NodeDesc nd{};
                nd.kind = kNodeIndex;
                nd.height = newHeight;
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
                m_header.depth = static_cast<std::uint16_t>(m_header.depth + 1);
                const std::int32_t wn = writeNode(newRoot);
                if (wn != kFsOk)
                {
                    return wn;
                }
                return writeHeader(m_header);
            }

            std::uint32_t parent = 0;
            std::uint16_t unused = 0;
            const std::int32_t fp = findParent(nodeNum, parent, unused);
            if (fp != kFsOk)
            {
                return fp;
            }
            return insertIntoIndex(parent, promoteKey.data(), promoteKeyLen, newRight, cmp, ctx);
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
            (void)searchNode(key, keyLen, cmp, ctx, idx, found);  // never fails; output params only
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

            // Leaf split always needs one new node; depth-1 also needs a new root.
            // Index parent may also need a split (+1) and possibly a new root (+1).
            std::uint32_t nodesNeeded = (m_header.depth <= 1) ? 2u : 1u;
            if (m_header.depth > 1)
            {
                std::uint32_t parent = 0;
                std::uint16_t parentIdx = 0;
                if (findParent(nodeNum, parent, parentIdx) == kFsOk)
                {
                    const std::int32_t pr = readNode(parent);
                    if (pr != kFsOk)
                    {
                        return pr;
                    }
                    const std::uint16_t maxNeed = recordBytes(m_header.maxKeyLength, 4);
                    if (freeSpace(m_nodeBuf) < maxNeed + 2)
                    {
                        nodesNeeded = (parent == m_header.root) ? 3u : 2u;
                    }
                }
            }

            if (m_fork == nullptr)
            {
                return kFsErrDiskFull;
            }
            if (m_header.freeNodes < nodesNeeded)
            {
                const std::int32_t ef = ensureFreeNodes(nodesNeeded);
                if (ef != kFsOk)
                {
                    return ef;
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

            std::uint32_t parent = 0;
            std::uint16_t unused = 0;
            const std::int32_t fp = findParent(nodeNum, parent, unused);
            if (fp != kFsOk)
            {
                return fp;
            }
            return insertIntoIndex(parent, promoteKey.data(), promoteKeyLen, newRight, cmp, ctx);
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

                // The free-node bitmap has no bit for node 1 yet -- without this,
                // allocateNode() sees it as still free and hands it right back out
                // to the very first split, clobbering the live root leaf.
                const std::int32_t sb = setNodeMapBit(1, true);
                if (sb != kFsOk)
                {
                    return sb;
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

        std::int32_t BTree::removeChildFromIndex(std::uint32_t parent, std::uint16_t childRecIndex)
        {
            const std::int32_t rc = readNode(parent);
            if (rc != kFsOk)
            {
                return rc;
            }
            NodeDesc d{};
            parseDesc(m_nodeBuf, d);
            if (d.kind != kNodeIndex || childRecIndex >= d.numRecords)
            {
                return kFsErrCorrupt;
            }
            const std::int32_t dr = deleteRecord(m_nodeBuf, childRecIndex);
            if (dr != kFsOk)
            {
                return dr;
            }
            return writeNode(parent);
        }

        std::int32_t BTree::unlinkAndFreeLeaf(std::uint32_t leafNum)
        {
            const std::int32_t rc = readNode(leafNum);
            if (rc != kFsOk)
            {
                return rc;
            }
            NodeDesc leaf{};
            parseDesc(m_nodeBuf, leaf);
            if (leaf.kind != kNodeLeaf || leaf.numRecords != 0)
            {
                return kFsErrInvalid;
            }

            const std::uint32_t prev = leaf.bLink;
            const std::uint32_t next = leaf.fLink;

            if (prev != 0)
            {
                const std::int32_t rp = readNode(prev);
                if (rp != kFsOk)
                {
                    return rp;
                }
                NodeDesc pd{};
                parseDesc(m_nodeBuf, pd);
                pd.fLink = next;
                writeDesc(m_nodeBuf, pd);
                const std::int32_t wp = writeNode(prev);
                if (wp != kFsOk)
                {
                    return wp;
                }
            }
            if (next != 0)
            {
                const std::int32_t rn = readNode(next);
                if (rn != kFsOk)
                {
                    return rn;
                }
                NodeDesc nd{};
                parseDesc(m_nodeBuf, nd);
                nd.bLink = prev;
                writeDesc(m_nodeBuf, nd);
                const std::int32_t wn = writeNode(next);
                if (wn != kFsOk)
                {
                    return wn;
                }
            }

            if (m_header.firstLeaf == leafNum)
            {
                m_header.firstLeaf = next;
            }
            if (m_header.lastLeaf == leafNum)
            {
                m_header.lastLeaf = prev;
            }

            std::uint32_t parent = 0;
            std::uint16_t childIdx = 0;
            const std::int32_t fp = findParent(leafNum, parent, childIdx);
            if (fp != kFsOk)
            {
                return fp;
            }

            const std::int32_t ri = removeChildFromIndex(parent, childIdx);
            if (ri != kFsOk)
            {
                return ri;
            }

            // An index node that just lost its last child cannot be left in the
            // tree: TN1150 B-trees never contain a childless non-root index node,
            // and a later search routing through it would hit numRecords==0 and
            // fail with kFsErrCorrupt. Walk upward, unlinking each level that
            // empties out from its own parent in turn, until we reach a level
            // that still has records or hit the root.
            std::uint32_t emptyNode = parent;
            for (std::uint8_t hops = 0; hops < kMaxSearchDepth; ++hops)
            {
                const std::int32_t rr = readNode(emptyNode);
                if (rr != kFsOk)
                {
                    return rr;
                }
                NodeDesc levelDesc{};
                parseDesc(m_nodeBuf, levelDesc);
                if (levelDesc.numRecords != 0 || emptyNode == m_header.root)
                {
                    break;
                }

                std::uint32_t gpParent = 0;
                std::uint16_t gpChildIdx = 0;
                const std::int32_t gfp = findParent(emptyNode, gpParent, gpChildIdx);
                if (gfp != kFsOk)
                {
                    return gfp;
                }
                const std::int32_t gri = removeChildFromIndex(gpParent, gpChildIdx);
                if (gri != kFsOk)
                {
                    return gri;
                }
                const std::int32_t gfr = freeNode(emptyNode);
                if (gfr != kFsOk)
                {
                    return gfr;
                }
                emptyNode = gpParent;
            }

            // If the root index now has a single leaf child, collapse to depth 1.
            // If it has none, the last surviving leaf under it was just reclaimed
            // too: the tree is legitimately empty, not corrupt.
            if (emptyNode == m_header.root)
            {
                const std::int32_t rr = readNode(emptyNode);
                if (rr != kFsOk)
                {
                    return rr;
                }
                NodeDesc rootDesc{};
                parseDesc(m_nodeBuf, rootDesc);
                if (rootDesc.numRecords == 1)
                {
                    std::uint16_t dataLen = 0;
                    const std::uint8_t *data = recordData(0, dataLen);
                    if (data == nullptr || dataLen < 4)
                    {
                        return kFsErrCorrupt;
                    }
                    const std::uint32_t sole = loadBe32(data);
                    const std::int32_t rl = readNode(sole);
                    if (rl != kFsOk)
                    {
                        return rl;
                    }
                    NodeDesc soleDesc{};
                    parseDesc(m_nodeBuf, soleDesc);
                    if (soleDesc.kind == kNodeLeaf)
                    {
                        const std::int32_t fr = freeNode(emptyNode);
                        if (fr != kFsOk)
                        {
                            return fr;
                        }
                        m_header.root = sole;
                        m_header.depth = 1;
                        m_header.firstLeaf = sole;
                        m_header.lastLeaf = sole;
                    }
                }
                else if (rootDesc.numRecords == 0)
                {
                    const std::int32_t fr = freeNode(emptyNode);
                    if (fr != kFsOk)
                    {
                        return fr;
                    }
                    m_header.root = 0;
                    m_header.depth = 0;
                    m_header.firstLeaf = 0;
                    m_header.lastLeaf = 0;
                }
            }

            return freeNode(leafNum);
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

            const std::int32_t dr = deleteRecord(m_nodeBuf, recIdx);
            if (dr != kFsOk)
            {
                return dr;
            }
            if (m_header.leafRecords > 0)
            {
                --m_header.leafRecords;
            }

            parseDesc(m_nodeBuf, d);
            const std::int32_t wn = writeNode(nodeNum);
            if (wn != kFsOk)
            {
                return wn;
            }

            // Reclaim empty leaves when the tree has an index (depth >= 2) and this
            // is not the sole remaining leaf.
            if (d.numRecords == 0 && m_header.depth >= 2 &&
                !(m_header.firstLeaf == nodeNum && m_header.lastLeaf == nodeNum))
            {
                const std::int32_t ul = unlinkAndFreeLeaf(nodeNum);
                if (ul != kFsOk)
                {
                    return ul;
                }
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

        std::int32_t BTree::nextRecord(std::uint32_t &nodeNum, std::uint16_t &recordIndex)
        {
            if (m_nodeBuf == nullptr || nodeNum == 0)
            {
                return kFsErrInvalid;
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
                return kFsErrCorrupt;
            }

            if (static_cast<std::uint32_t>(recordIndex) + 1u < d.numRecords)
            {
                ++recordIndex;
                return kFsOk;
            }

            if (d.fLink == 0)
            {
                return kFsErrNotFound;
            }

            nodeNum = d.fLink;
            recordIndex = 0;
            const std::int32_t rn = readNode(nodeNum);
            if (rn != kFsOk)
            {
                return rn;
            }
            parseDesc(m_nodeBuf, d);
            if (d.kind != kNodeLeaf || d.numRecords == 0)
            {
                return kFsErrCorrupt;
            }
            return kFsOk;
        }

    }  // namespace hfsplus
}  // namespace fs
