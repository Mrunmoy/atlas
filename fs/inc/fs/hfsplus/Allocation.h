#pragma once

// Allocation bitmap over the HFS+ allocation file fork.
// One 4 KiB window is cached (covers 32768 allocation blocks / 128 MiB at 4 KiB
// blocks). Larger volumes page the bitmap from disk; there is no hard volume-size
// cap beyond what fits in the on-disk allocation file.
//
// Thread safety: none.

#include "fs/Types.h"
#include "fs/hfsplus/BlockIo.h"
#include "fs/hfsplus/Journal.h"
#include "fs/hfsplus/OnDisk.h"

#include <array>
#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        // Kept for tests / callers that size small fixtures; not a mount limit.
        static constexpr std::uint32_t kMaxBitmapBlocks = 65536;
        static constexpr std::uint32_t kBitmapWindowBytes = kDefaultBlockSize;

        class AllocationBitmap
        {
        public:
            void bind(BlockIo *io, ForkData *fork, std::uint32_t totalBlocks);

            void setJournal(Journal *journal)
            {
                m_journal = journal;
            }

            // Invalidate the window; does not preload the whole bitmap.
            [[nodiscard]] std::int32_t load();
            // Flush a dirty window to the allocation fork.
            [[nodiscard]] std::int32_t flush();
            // Drop a dirty cached window without writing it. Used after
            // Journal::abort() so RAM-side setBit/setRange work that never
            // reached the journal is not later flushed as a silent home write.
            void discardWindow();

            // Write zeros for every bitmap byte covering totalBlocks (format path).
            [[nodiscard]] std::int32_t zeroAll();

            [[nodiscard]] std::int32_t findFree(std::uint32_t count, std::uint32_t hint,
                                                std::uint32_t &outStart);
            [[nodiscard]] std::int32_t setRange(std::uint32_t start, std::uint32_t count);
            [[nodiscard]] std::int32_t clearRange(std::uint32_t start, std::uint32_t count);

            // True when the ABN bit is set (in use). False on I/O/window errors.
            [[nodiscard]] bool isUsed(std::uint32_t abn);

            // Scans via the windowed cache (OK for tests / small volumes).
            std::uint32_t freeCount();

            std::uint32_t totalBlocks() const
            {
                return m_totalBlocks;
            }

        private:
            [[nodiscard]] std::int32_t ensureWindow(std::uint32_t abn);
            [[nodiscard]] std::int32_t flushWindow();
            [[nodiscard]] bool isFree(std::uint32_t abn);
            [[nodiscard]] std::int32_t setBit(std::uint32_t abn, bool used);

            BlockIo *m_io = nullptr;
            ForkData *m_fork = nullptr;
            Journal *m_journal = nullptr;
            std::uint32_t m_totalBlocks = 0;
            std::uint32_t m_windowIndex = 0;  // fork byte offset / kBitmapWindowBytes
            bool m_windowValid = false;
            bool m_windowDirty = false;
            std::array<std::uint8_t, kBitmapWindowBytes> m_window{};
        };

    }  // namespace hfsplus
}  // namespace fs
