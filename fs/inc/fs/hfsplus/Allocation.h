#pragma once

// Allocation bitmap over the HFS+ allocation file fork.
// Static 8192-block (1 KiB) bitmap buffer; no heap.

#include "fs/Types.h"
#include "fs/hfsplus/BlockIo.h"
#include "fs/hfsplus/OnDisk.h"

#include <array>
#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        static constexpr std::uint32_t kMaxBitmapBlocks = 8192;
        static constexpr std::uint32_t kBitmapBytes = kMaxBitmapBlocks / 8;

        class AllocationBitmap
        {
        public:
            void bind(BlockIo *io, ForkData *fork, std::uint32_t totalBlocks);

            std::int32_t load();
            std::int32_t flush();

            std::int32_t findFree(std::uint32_t count, std::uint32_t hint, std::uint32_t &outStart);
            std::int32_t setRange(std::uint32_t start, std::uint32_t count);
            std::int32_t clearRange(std::uint32_t start, std::uint32_t count);

            std::uint32_t freeCount() const;
            std::uint32_t totalBlocks() const
            {
                return m_totalBlocks;
            }

        private:
            bool isFree(std::uint32_t abn) const;
            void setBit(std::uint32_t abn, bool used);

            BlockIo *m_io = nullptr;
            ForkData *m_fork = nullptr;
            std::uint32_t m_totalBlocks = 0;
            std::array<std::uint8_t, kBitmapBytes> m_bits{};
        };

    }  // namespace hfsplus
}  // namespace fs
