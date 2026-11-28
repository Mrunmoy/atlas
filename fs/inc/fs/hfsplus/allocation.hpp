// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// Allocation bitmap over the HFS+ allocation file fork.
// One 4 KiB window is cached (covers 32768 allocation blocks / 128 MiB at 4 KiB
// blocks). Larger volumes page the bitmap from disk; there is no hard volume-size
// cap beyond what fits in the on-disk allocation file.
//
// Thread safety: none.

#include "fs/hfsplus/block_io.hpp"
#include "fs/hfsplus/journal.hpp"
#include "fs/hfsplus/on_disk.hpp"
#include "fs/types.hpp"

#include <array>
#include <cstdint>

namespace fs
{
namespace hfsplus
{
// Kept for tests / callers that size small fixtures; not a mount limit.
static constexpr std::uint32_t k_max_bitmap_blocks = 65536;
static constexpr std::uint32_t k_bitmap_window_bytes = k_default_block_size;

class allocation_bitmap
{
public:
    void bind(block_io* io, fork_data* fork, std::uint32_t total_blocks);

    void set_journal(journal* journal)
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
    void discard_window();

    // Write zeros for every bitmap byte covering totalBlocks (format path).
    [[nodiscard]] std::int32_t zero_all();

    [[nodiscard]] std::int32_t find_free(std::uint32_t count, std::uint32_t hint,
                                        std::uint32_t& out_start);
    [[nodiscard]] std::int32_t set_range(std::uint32_t start, std::uint32_t count);
    [[nodiscard]] std::int32_t clear_range(std::uint32_t start, std::uint32_t count);

    // True when the ABN bit is set (in use). False on I/O/window errors.
    [[nodiscard]] bool is_used(std::uint32_t abn);

    // Scans via the windowed cache (OK for tests / small volumes).
    std::uint32_t free_count();

    std::uint32_t total_blocks() const
    {
        return m_total_blocks;
    }

private:
    [[nodiscard]] std::int32_t ensure_window(std::uint32_t abn);
    [[nodiscard]] std::int32_t flush_window();
    [[nodiscard]] bool is_free(std::uint32_t abn);
    [[nodiscard]] std::int32_t set_bit(std::uint32_t abn, bool used);

    block_io* m_io = nullptr;
    fork_data* m_fork = nullptr;
    journal* m_journal = nullptr;
    std::uint32_t m_total_blocks = 0;
    std::uint32_t m_window_index = 0; // fork byte offset / kBitmapWindowBytes
    bool m_window_valid = false;
    bool m_window_dirty = false;
    std::array<std::uint8_t, k_bitmap_window_bytes> m_window{};
};

} // namespace hfsplus
} // namespace fs
