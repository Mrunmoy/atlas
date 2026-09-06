#pragma once

// Fork extent resolution and byte-range I/O via BlockIo.
// v1: inline 8 extents only. Overflow B-tree is not implemented; callers must
// reject forks whose totalBlocks exceed the inline extent coverage.

#include "fs/Types.h"
#include "fs/hfsplus/BlockIo.h"
#include "fs/hfsplus/OnDisk.h"

#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        class BTree;

        class ExtentMap
        {
        public:
            // Reserved for a future extents-overflow B-tree. Currently a no-op;
            // resolve() never consults it.
            void bindOverflowTree(BTree *tree)
            {
                m_overflowTree = tree;
            }

            static std::int32_t resolve(const ForkData &fork, std::uint32_t logicalBlock,
                                        std::uint32_t &physicalAbn);

            static std::int32_t readFork(BlockIo &io, const ForkData &fork,
                                         std::uint64_t byteOffset, std::uint8_t *buf,
                                         std::uint32_t len);

            static std::int32_t writeFork(BlockIo &io, ForkData &fork, std::uint64_t byteOffset,
                                          const std::uint8_t *buf, std::uint32_t len);

            static std::int32_t appendExtent(ForkData &fork, std::uint32_t startAbn,
                                             std::uint32_t blockCount);

        private:
            BTree *m_overflowTree = nullptr;
        };

    }  // namespace hfsplus
}  // namespace fs
