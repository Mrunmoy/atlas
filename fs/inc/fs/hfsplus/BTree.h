#pragma once

// HFS+ B-tree over a ForkData (TN1150 layout, 4096-byte nodes).
// Static node buffer supplied by caller; no heap.

#include "fs/Types.h"
#include "fs/hfsplus/BlockIo.h"
#include "fs/hfsplus/Journal.h"
#include "fs/hfsplus/OnDisk.h"

#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        static constexpr std::uint32_t kBtNodeDescSize = 14;
        static constexpr std::uint32_t kBtHeaderRecSize = 106;
        static constexpr std::uint32_t kBtUserDataRecSize = 128;
        static constexpr std::uint32_t kBtHeaderDataOffset = kBtNodeDescSize + kBtHeaderRecSize;
        static constexpr std::uint32_t kBtMapRecOffset = kBtHeaderDataOffset + kBtUserDataRecSize;
        // TN1150 header node always holds header record, user data record, map record.
        static constexpr std::uint16_t kBtHeaderNodeRecords = 3;

        struct BtHeader
        {
            std::uint16_t depth = 0;
            std::uint32_t root = 0;
            std::uint32_t leafRecords = 0;
            std::uint32_t firstLeaf = 0;
            std::uint32_t lastLeaf = 0;
            std::uint16_t nodeSize = kCatalogNodeSize;
            std::uint16_t maxKeyLength = kCatalogKeyMaxLength;
            std::uint32_t totalNodes = 0;
            std::uint32_t freeNodes = 0;
            std::uint32_t clumpSize = kCatalogNodeSize;
            std::uint8_t btreeType = kBtreeTypeHfs;
            std::uint8_t keyCompareType = 0xCF;
            std::uint32_t attributes = kBtBigKeysMask | kBtVariableIndexKeysMask;
        };

        class BTree
        {
        public:
            using KeyCompare = int (*)(const std::uint8_t *a, std::uint16_t aLen,
                                       const std::uint8_t *b, std::uint16_t bLen, void *ctx);

            void bind(BlockIo *io, ForkData *fork, std::uint8_t *nodeBuf);

            void setJournal(Journal *journal)
            {
                m_journal = journal;
            }

            std::int32_t readHeader(BtHeader &out);
            std::int32_t writeHeader(const BtHeader &hdr);

            std::int32_t search(const std::uint8_t *key, std::uint16_t keyLen, KeyCompare cmp,
                                void *ctx, std::uint32_t &nodeNum, std::uint16_t &recordIndex,
                                bool &found);

            std::int32_t readNode(std::uint32_t nodeNum);
            std::int32_t writeNode(std::uint32_t nodeNum);

            const std::uint8_t *recordKey(std::uint16_t index, std::uint16_t &keyLen) const;
            const std::uint8_t *recordData(std::uint16_t index, std::uint16_t &dataLen) const;

            std::int32_t insert(const std::uint8_t *key, std::uint16_t keyLen,
                                const std::uint8_t *data, std::uint16_t dataLen, KeyCompare cmp,
                                void *ctx);

            std::int32_t remove(const std::uint8_t *key, std::uint16_t keyLen, KeyCompare cmp,
                                void *ctx);

            std::int32_t replaceRecordData(const std::uint8_t *key, std::uint16_t keyLen,
                                           const std::uint8_t *data, std::uint16_t dataLen,
                                           KeyCompare cmp, void *ctx);

            // Advance (nodeNum, recordIndex) to the next record in the leaf chain.
            // Returns kFsErrNotFound past the last leaf record.
            std::int32_t nextRecord(std::uint32_t &nodeNum, std::uint16_t &recordIndex);

            std::uint32_t allocateNode();

            // Bytes a record occupies on disk: [keyLen u16][key][pad to even][data][pad].
            // TN1150 stores no data length; the data length is derived from the offset
            // of the following record.
            static std::uint16_t recordBytes(std::uint16_t keyLen, std::uint16_t dataLen);

            // Number of nodes the header node's map record can describe.
            static std::uint32_t mapRecordCapacity(std::uint16_t nodeSize);

        private:
            struct NodeDesc
            {
                std::uint32_t fLink = 0;
                std::uint32_t bLink = 0;
                std::uint8_t kind = 0;
                std::uint8_t height = 0;
                std::uint16_t numRecords = 0;
            };

            std::int32_t readNodeInternal(std::uint32_t nodeNum, std::uint8_t *buf);
            std::int32_t writeNodeInternal(std::uint32_t nodeNum, const std::uint8_t *buf);

            void parseDesc(const std::uint8_t *buf, NodeDesc &d) const;
            void writeDesc(std::uint8_t *buf, const NodeDesc &d) const;

            std::uint16_t recordOffset(const std::uint8_t *buf, std::uint16_t index) const;
            void setRecordOffset(std::uint8_t *buf, std::uint16_t index, std::uint16_t off) const;
            std::uint16_t recordDataOffset(const std::uint8_t *buf, std::uint16_t index) const;

            std::int32_t searchNode(const std::uint8_t *key, std::uint16_t keyLen, KeyCompare cmp,
                                    void *ctx, std::uint16_t &recordIndex, bool &found) const;

            std::int32_t insertIntoLeaf(std::uint32_t nodeNum, const std::uint8_t *key,
                                        std::uint16_t keyLen, const std::uint8_t *data,
                                        std::uint16_t dataLen, KeyCompare cmp, void *ctx);

            std::int32_t splitLeaf(std::uint32_t leafNum, const std::uint8_t *key,
                                   std::uint16_t keyLen, const std::uint8_t *data,
                                   std::uint16_t dataLen, KeyCompare cmp, void *ctx,
                                   std::uint8_t *promoteKey, std::uint16_t &promoteKeyLen,
                                   std::uint32_t &newRightNode);

            std::int32_t insertIntoIndex(std::uint32_t nodeNum, const std::uint8_t *key,
                                         std::uint16_t keyLen, std::uint32_t childNode,
                                         KeyCompare cmp, void *ctx);

            std::int32_t splitIndex(std::uint32_t indexNum, const std::uint8_t *key,
                                    std::uint16_t keyLen, std::uint32_t childNode, KeyCompare cmp,
                                    void *ctx, std::uint8_t *promoteKey,
                                    std::uint16_t &promoteKeyLen, std::uint32_t &newRightNode);

            std::int32_t findParent(std::uint32_t child, std::uint32_t &parentOut,
                                    std::uint16_t &childRecIndex);

            std::int32_t freeNode(std::uint32_t nodeNum);
            std::int32_t unlinkAndFreeLeaf(std::uint32_t leafNum);
            std::int32_t removeChildFromIndex(std::uint32_t parent, std::uint16_t childRecIndex);

            std::int32_t insertRecord(std::uint8_t *buf, std::uint16_t index,
                                      const std::uint8_t *key, std::uint16_t keyLen,
                                      const std::uint8_t *data, std::uint16_t dataLen);

            std::int32_t deleteRecord(std::uint8_t *buf, std::uint16_t index);

            std::uint16_t freeSpace(const std::uint8_t *buf) const;

            BlockIo *m_io = nullptr;
            ForkData *m_fork = nullptr;
            std::uint8_t *m_nodeBuf = nullptr;
            Journal *m_journal = nullptr;
            BtHeader m_header{};

            // Filled by search(): path from root to the landed leaf (inclusive).
            static constexpr std::uint8_t kMaxSearchDepth = 16;
            std::uint32_t m_pathNode[kMaxSearchDepth]{};
            std::uint16_t m_pathChildIdx[kMaxSearchDepth]{};
            std::uint8_t m_pathLen = 0;
        };

    }  // namespace hfsplus
}  // namespace fs
