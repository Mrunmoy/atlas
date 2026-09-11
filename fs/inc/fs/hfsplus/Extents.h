#pragma once

// Fork extent resolution and byte-range I/O via BlockIo.
// Inline 8 extents first; when those fill, records go in the extents overflow
// B-tree (TN1150). Catalog/allocation forks stay inline-only via the static APIs.

#include "fs/Types.h"
#include "fs/hfsplus/BlockIo.h"
#include "fs/hfsplus/OnDisk.h"

#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        class BTree;

        static constexpr std::uint8_t kForkTypeData = 0x00;
        static constexpr std::uint8_t kForkTypeResource = 0xFF;
        static constexpr std::uint16_t kExtentOverflowRecordSize = 64;  // 8 extents

        class ExtentMap
        {
        public:
            void bindOverflowTree(BTree *tree)
            {
                m_overflowTree = tree;
            }

            // Inline-only resolve (catalog / extents / allocation forks).
            [[nodiscard]] static std::int32_t
            resolve(const ForkData &fork, std::uint32_t logicalBlock, std::uint32_t &physicalAbn);

            // Inline first, then overflow B-tree for (fileId, forkType).
            [[nodiscard]] std::int32_t resolveFork(const ForkData &fork, std::uint32_t fileId,
                                                   std::uint8_t forkType,
                                                   std::uint32_t logicalBlock,
                                                   std::uint32_t &physicalAbn);

            [[nodiscard]] static std::int32_t readFork(BlockIo &io, const ForkData &fork,
                                                       std::uint64_t byteOffset, std::uint8_t *buf,
                                                       std::uint32_t len);

            [[nodiscard]] static std::int32_t writeFork(BlockIo &io, ForkData &fork,
                                                        std::uint64_t byteOffset,
                                                        const std::uint8_t *buf, std::uint32_t len);

            [[nodiscard]] std::int32_t readForkData(BlockIo &io, const ForkData &fork,
                                                    std::uint32_t fileId, std::uint8_t forkType,
                                                    std::uint64_t byteOffset, std::uint8_t *buf,
                                                    std::uint32_t len);

            [[nodiscard]] std::int32_t writeForkData(BlockIo &io, ForkData &fork,
                                                     std::uint32_t fileId, std::uint8_t forkType,
                                                     std::uint64_t byteOffset,
                                                     const std::uint8_t *buf, std::uint32_t len);

            // Inline-only append (no overflow). Returns kFsErrNoSpace when full.
            [[nodiscard]] static std::int32_t appendExtent(ForkData &fork, std::uint32_t startAbn,
                                                           std::uint32_t blockCount);

            // Inline first; on full slots, insert/update overflow for fileId.
            [[nodiscard]] std::int32_t appendExtentForFile(ForkData &fork, std::uint32_t fileId,
                                                           std::uint8_t forkType,
                                                           std::uint32_t startAbn,
                                                           std::uint32_t blockCount);

            // Free every overflow extent record for this file fork (bitmap clear is
            // caller's job via returned ranges — this clears tree records and returns
            // blocks through the provided callback path in the volume).
            [[nodiscard]] std::int32_t forEachOverflowExtent(
                std::uint32_t fileId, std::uint8_t forkType,
                bool (*visit)(std::uint32_t startAbn, std::uint32_t blockCount, void *ctx),
                void *ctx);

            [[nodiscard]] std::int32_t removeOverflowForFile(std::uint32_t fileId,
                                                             std::uint8_t forkType);

            // TN1150 bad-block file: overflow extents keyed by kCnBadBlockFile (no catalog).
            // key.startBlock == physical ABN (sparse identity).
            [[nodiscard]] std::int32_t addBadBlockExtent(std::uint32_t startAbn,
                                                         std::uint32_t blockCount);

            static std::uint16_t encodeExtentKey(std::uint8_t forkType, std::uint32_t fileId,
                                                 std::uint32_t startBlock, std::uint8_t *out,
                                                 std::uint16_t outMax);

            static int extentKeyCompare(const std::uint8_t *a, std::uint16_t aLen,
                                        const std::uint8_t *b, std::uint16_t bLen, void *ctx);

        private:
            [[nodiscard]] std::int32_t lookupOverflowRecord(std::uint32_t fileId,
                                                            std::uint8_t forkType,
                                                            std::uint32_t logicalBlock,
                                                            std::uint32_t &nodeNum,
                                                            std::uint16_t &recIndex, bool &found,
                                                            std::uint32_t &recStartBlock);

            [[nodiscard]] std::int32_t appendOverflow(ForkData &fork, std::uint32_t fileId,
                                                      std::uint8_t forkType, std::uint32_t startAbn,
                                                      std::uint32_t blockCount);

            BTree *m_overflowTree = nullptr;
        };

    }  // namespace hfsplus
}  // namespace fs
