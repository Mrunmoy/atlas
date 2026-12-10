// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file allocation.hpp
/// @brief HFS+ allocation bitmap.

// Allocation bitmap over the HFS+ allocation file fork.
// One 4 KiB window is cached (covers 32768 allocation blocks / 128 MiB at 4 KiB
// blocks). Larger volumes page the bitmap from disk; there is no hard volume-size
// cap beyond what fits in the on-disk allocation file.
//
// Thread safety: none.

#include "atlas/hfsplus/block_io.hpp"
#include "atlas/hfsplus/compat_types.hpp"
#include "atlas/hfsplus/journal.hpp"
#include "atlas/hfsplus/on_disk.hpp"

#include <array>
#include <cstdint>

namespace atlas::hfsplus
{
/// @brief Kept for tests / callers that size small fixtures; not a mount limit.
static constexpr std::uint32_t k_max_bitmap_blocks = 65536;
/// @brief Bitmap window bytes (sized to k_max_allocation_block_size so every valid block_size
/// divides it).
static constexpr std::uint32_t k_bitmap_window_bytes = k_max_allocation_block_size;

/// @brief Bitmap of free and allocated blocks.
class allocation_bitmap
{
public:
    /// @brief Attach the bitmap to its fork.
    /// @param io Block device.
    /// @param fork Fork data.
    /// @param total_blocks Total allocation blocks.
    // ── lifetime ─────────────────────────────────────────────
    void bind(block_io* io, fork_data* fork, std::uint32_t total_blocks);

    /// @brief Use this journal to log metadata changes.
    /// @param journal Journal to log the change in.
    void set_journal(journal* journal)
    {
        m_journal = journal;
    }

    /// @brief Invalidate the window; does not preload the whole bitmap.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t load();
    /// @brief Flush a dirty window to the allocation fork.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t flush();
    /// @brief Drop a dirty cached window without writing it. Used after Journal::abort() so
    /// RAM-side set_bit/set_range work that never reached the journal is not later flushed as a
    /// silent home write.
    void discard_window();

    /// @brief Write zeros for every bitmap byte covering total_blocks (format path).
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t zero_all();

    /// @brief Find a run of free allocation blocks.
    /// @param count Number of items.
    /// @param hint Search hint.
    /// @param out_start First free block written on success.
    /// @return k_ok on success, or a negative error code.
    // ── bits ─────────────────────────────────────────────────
    [[nodiscard]] std::int32_t find_free(std::uint32_t count, std::uint32_t hint,
                                         std::uint32_t& out_start);
    /// @brief Find the first contiguous run of 1..max_count free blocks starting from hint.
    /// @param max_count Maximum blocks desired.
    /// @param hint Search hint.
    /// @param out_start First free block written on success.
    /// @param out_count Contiguous free block count written on success (1..max_count).
    /// @return k_fs_ok on success, or k_fs_err_disk_full if no free blocks exist.
    [[nodiscard]] std::int32_t find_free_partial(std::uint32_t max_count, std::uint32_t hint,
                                                 std::uint32_t& out_start,
                                                 std::uint32_t& out_count);
    /// @brief Mark a run of blocks allocated.
    /// @param start First allocation block.
    /// @param count Number of items.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t set_range(std::uint32_t start, std::uint32_t count);
    /// @brief Mark a run of blocks free.
    /// @param start First allocation block.
    /// @param count Number of items.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t clear_range(std::uint32_t start, std::uint32_t count);

    /// @brief True when the ABN bit is set (in use). False on I/O/window errors.
    /// @param abn Allocation block number.
    /// @return True when the block is allocated.
    [[nodiscard]] bool is_used(std::uint32_t abn);

    /// @brief Scans via the windowed cache (OK for tests / small volumes).
    /// @return How many allocation blocks are free.
    [[nodiscard]] std::uint32_t free_count();

    /// @brief Return the number of allocation blocks.
    /// @return The number of allocation blocks.
    std::uint32_t total_blocks() const
    {
        return m_total_blocks;
    }

private:
    /// @brief Load the bitmap window that contains this block.
    /// @param abn Allocation block number.
    /// @return k_ok on success, or a negative error code.
    // ── helpers ──────────────────────────────────────────────
    [[nodiscard]] std::int32_t ensure_window(std::uint32_t abn);
    /// @brief Write the dirty bitmap window.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t flush_window();
    /// @brief Report whether free.
    /// @param abn Allocation block number.
    /// @return True when it is free.
    [[nodiscard]] bool is_free(std::uint32_t abn);
    /// @brief Set or clear one allocation bit.
    /// @param abn Allocation block number.
    /// @param used True when the block or node is allocated.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t set_bit(std::uint32_t abn, bool used);

    block_io* m_io = nullptr;
    fork_data* m_fork = nullptr;
    journal* m_journal = nullptr;
    std::uint32_t m_total_blocks = 0;
    /// @brief fork byte offset / k_bitmap_window_bytes.
    std::uint32_t m_window_index = 0;
    bool m_window_valid = false;
    bool m_window_dirty = false;
    std::array<std::uint8_t, k_bitmap_window_bytes> m_window{};
};

} // namespace atlas::hfsplus
