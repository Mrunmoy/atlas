// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/allocation.hpp"

#include "atlas/hfsplus/extents.hpp"

#include <algorithm>
#include <cstring>

namespace atlas::hfsplus
{

// ── lifetime ─────────────────────────────────────────────────
void allocation_bitmap::bind(block_io* io, fork_data* fork, std::uint32_t total_blocks)
{
    m_io = io;
    m_fork = fork;
    m_journal = nullptr;
    m_total_blocks = total_blocks;
    m_window_index = 0;
    m_window_valid = false;
    m_window_dirty = false;
    m_window.fill(0);
}

std::int32_t allocation_bitmap::load()
{
    if (m_io == nullptr || m_fork == nullptr)
    {
        return k_fs_err_invalid;
    }

    const std::uint32_t bytes_needed = (m_total_blocks + 7) / 8;
    const std::uint64_t fork_bytes =
        static_cast<std::uint64_t>(m_fork->total_blocks) * m_io->block_size();
    if (fork_bytes < bytes_needed)
    {
        return k_fs_err_corrupt;
    }

    const std::int32_t fr = flush_window();
    if (fr != k_fs_ok)
    {
        return fr;
    }
    m_window_valid = false;
    m_window_dirty = false;
    return k_fs_ok;
}

std::int32_t allocation_bitmap::flush()
{
    return flush_window();
}

void allocation_bitmap::discard_window()
{
    m_window_valid = false;
    m_window_dirty = false;
}

std::int32_t allocation_bitmap::zero_all()
{
    if (m_io == nullptr || m_fork == nullptr)
    {
        return k_fs_err_invalid;
    }

    const std::uint32_t bytes_needed = (m_total_blocks + 7) / 8;
    const std::uint32_t block_size = m_io->block_size();
    const std::uint32_t blocks_needed = (bytes_needed + block_size - 1) / block_size;
    if (m_fork->total_blocks < blocks_needed)
    {
        return k_fs_err_no_space;
    }

    m_fork->logical_size = static_cast<std::uint64_t>(m_fork->total_blocks) * block_size;

    std::array<std::uint8_t, k_default_block_size> zero{};
    std::uint64_t off = 0;
    while (off < bytes_needed)
    {
        std::uint32_t n = k_default_block_size;
        if (off + n > bytes_needed)
        {
            n = static_cast<std::uint32_t>(bytes_needed - off);
        }
        const std::int32_t wr = extent_map::write_fork(*m_io, *m_fork, off, zero.data(), n);
        if (wr != k_fs_ok)
        {
            return wr;
        }
        off += n;
    }

    m_window_valid = false;
    m_window_dirty = false;
    return k_fs_ok;
}

// ── bits ─────────────────────────────────────────────────────
std::int32_t allocation_bitmap::find_free(std::uint32_t count, std::uint32_t hint,
                                          std::uint32_t& out_start)
{
    if (count == 0 || m_total_blocks == 0)
    {
        return k_fs_err_invalid;
    }

    if (hint >= m_total_blocks)
    {
        hint = 0;
    }

    for (std::uint32_t start = hint; start + count <= m_total_blocks; ++start)
    {
        bool ok = true;
        for (std::uint32_t i = 0; i < count; ++i)
        {
            if (!is_free(start + i))
            {
                ok = false;
                break;
            }
        }
        if (ok)
        {
            out_start = start;
            return k_fs_ok;
        }
    }

    for (std::uint32_t start = 0; start < hint && start + count <= m_total_blocks; ++start)
    {
        bool ok = true;
        for (std::uint32_t i = 0; i < count; ++i)
        {
            if (!is_free(start + i))
            {
                ok = false;
                break;
            }
        }
        if (ok)
        {
            out_start = start;
            return k_fs_ok;
        }
    }

    return k_fs_err_disk_full;
}

std::int32_t allocation_bitmap::find_free_partial(std::uint32_t max_count, std::uint32_t hint,
                                                  std::uint32_t& out_start,
                                                  std::uint32_t& out_count)
{
    if (max_count == 0 || m_total_blocks == 0)
    {
        return k_fs_err_invalid;
    }

    if (hint >= m_total_blocks)
    {
        hint = 0;
    }

    auto scan_range = [this, max_count, &out_start, &out_count](std::uint32_t begin,
                                                                std::uint32_t end) -> bool
    {
        for (std::uint32_t s = begin; s < end; ++s)
        {
            if (is_free(s))
            {
                std::uint32_t run = 1;
                while (run < max_count && s + run < m_total_blocks && is_free(s + run))
                {
                    ++run;
                }
                out_start = s;
                out_count = run;
                return true;
            }
        }
        return false;
    };

    if (scan_range(hint, m_total_blocks) || scan_range(0, hint))
    {
        return k_fs_ok;
    }
    return k_fs_err_disk_full;
}

std::int32_t allocation_bitmap::set_range(std::uint32_t start, std::uint32_t count)
{
    if (count > m_total_blocks || start > m_total_blocks - count)
    {
        return k_fs_err_invalid;
    }

    for (std::uint32_t i = 0; i < count; ++i)
    {
        const std::int32_t rc = set_bit(start + i, true);
        if (rc != k_fs_ok)
        {
            return rc;
        }
    }
    return k_fs_ok;
}

std::int32_t allocation_bitmap::clear_range(std::uint32_t start, std::uint32_t count)
{
    if (count > m_total_blocks || start > m_total_blocks - count)
    {
        return k_fs_err_invalid;
    }

    for (std::uint32_t i = 0; i < count; ++i)
    {
        const std::int32_t rc = set_bit(start + i, false);
        if (rc != k_fs_ok)
        {
            return rc;
        }
    }
    return k_fs_ok;
}

bool allocation_bitmap::is_used(std::uint32_t abn)
{
    if (abn >= m_total_blocks || ensure_window(abn) != k_fs_ok)
    {
        return false;
    }
    return !is_free(abn);
}

std::uint32_t allocation_bitmap::free_count()
{
    std::uint32_t used = 0;
    for (std::uint32_t abn = 0; abn < m_total_blocks; ++abn)
    {
        if (!is_free(abn))
        {
            ++used;
        }
    }
    return m_total_blocks - used;
}

// ── helpers ──────────────────────────────────────────────────
std::int32_t allocation_bitmap::ensure_window(std::uint32_t abn)
{
    if (m_io == nullptr || m_fork == nullptr || abn >= m_total_blocks)
    {
        return k_fs_err_invalid;
    }

    const std::uint32_t byte = abn / 8;
    const std::uint32_t index = byte / k_bitmap_window_bytes;
    if (m_window_valid && index == m_window_index)
    {
        return k_fs_ok;
    }

    const std::int32_t fr = flush_window();
    if (fr != k_fs_ok)
    {
        return fr;
    }

    m_window.fill(0);
    const std::uint64_t off = static_cast<std::uint64_t>(index) * k_bitmap_window_bytes;
    const std::uint32_t bytes_needed = (m_total_blocks + 7) / 8;
    if (off < bytes_needed)
    {
        std::uint32_t to_read = k_bitmap_window_bytes;
        if (off + to_read > bytes_needed)
        {
            to_read = static_cast<std::uint32_t>(bytes_needed - off);
        }
        const std::int32_t rr =
            extent_map::read_fork(*m_io, *m_fork, off, m_window.data(), to_read);
        if (rr != k_fs_ok)
        {
            m_window_valid = false;
            return rr;
        }

        if (m_journal != nullptr && m_journal->enabled() && m_journal->in_transaction())
        {
            const std::uint32_t block_size = m_io->block_size();
            if (block_size == 0 || (k_bitmap_window_bytes % block_size) != 0)
            {
                m_window_valid = false;
                return k_fs_err_corrupt;
            }
            // Overlay journaled home blocks that intersect the bytes we
            // read. The final allocation-file window may be shorter than
            // one device block (to_read % block_size != 0); that is normal.
            const std::uint32_t blocks_per_window = k_bitmap_window_bytes / block_size;
            const std::uint32_t first_logical = static_cast<std::uint32_t>(off / block_size);
            for (std::uint32_t i = 0; i < blocks_per_window; ++i)
            {
                if (i * block_size >= to_read)
                {
                    break;
                }
                std::uint32_t phys = 0;
                const std::int32_t er = extent_map::resolve(*m_fork, first_logical + i, phys);
                if (er != k_fs_ok)
                {
                    m_window_valid = false;
                    return er;
                }
                bool found = false;
                const std::int32_t lr =
                    m_journal->read_logged_block(phys, m_window.data() + i * block_size, found);
                if (lr != k_fs_ok)
                {
                    m_window_valid = false;
                    return lr;
                }
            }
        }
    }

    m_window_index = index;
    m_window_valid = true;
    m_window_dirty = false;
    return k_fs_ok;
}

std::int32_t allocation_bitmap::flush_window()
{
    if (!m_window_valid || !m_window_dirty)
    {
        return k_fs_ok;
    }
    if (m_io == nullptr || m_fork == nullptr)
    {
        return k_fs_err_invalid;
    }

    const std::uint32_t block_size = m_io->block_size();
    if (block_size == 0 || (k_bitmap_window_bytes % block_size) != 0)
    {
        return k_fs_err_corrupt;
    }

    const std::uint64_t off = static_cast<std::uint64_t>(m_window_index) * k_bitmap_window_bytes;
    const std::uint64_t fork_bytes = static_cast<std::uint64_t>(m_fork->total_blocks) * block_size;
    if (off >= fork_bytes)
    {
        return k_fs_err_corrupt;
    }
    const std::uint32_t to_write = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(k_bitmap_window_bytes, fork_bytes - off));

    if (m_journal != nullptr && m_journal->enabled() && m_journal->in_transaction())
    {
        const std::uint32_t blocks_to_log = (to_write + block_size - 1) / block_size;
        const std::uint32_t first_logical = static_cast<std::uint32_t>(off / block_size);
        for (std::uint32_t i = 0; i < blocks_to_log; ++i)
        {
            std::uint32_t phys = 0;
            const std::int32_t rr = extent_map::resolve(*m_fork, first_logical + i, phys);
            if (rr != k_fs_ok)
            {
                return rr;
            }
            const std::int32_t lr =
                m_journal->log_block(phys, m_window.data() + i * block_size, block_size);
            if (lr != k_fs_ok)
            {
                return lr;
            }
        }
        // Defer home-fork writes until Journal::commit(); RAM window stays
        // authoritative for subsequent lookups in this transaction.
        m_window_dirty = false;
        return k_fs_ok;
    }

    const std::int32_t rc = extent_map::write_fork(*m_io, *m_fork, off, m_window.data(), to_write);
    if (rc != k_fs_ok)
    {
        return rc;
    }
    m_window_dirty = false;
    return k_fs_ok;
}

bool allocation_bitmap::is_free(std::uint32_t abn)
{
    if (ensure_window(abn) != k_fs_ok)
    {
        return false;
    }

    const std::uint32_t byte = abn / 8;
    const std::uint32_t local = byte - m_window_index * k_bitmap_window_bytes;
    const std::uint8_t mask = static_cast<std::uint8_t>(1u << (7 - (abn % 8)));
    return (m_window[local] & mask) == 0;
}

std::int32_t allocation_bitmap::set_bit(std::uint32_t abn, bool used)
{
    const std::int32_t er = ensure_window(abn);
    if (er != k_fs_ok)
    {
        return er;
    }

    const std::uint32_t byte = abn / 8;
    const std::uint32_t local = byte - m_window_index * k_bitmap_window_bytes;
    const std::uint8_t mask = static_cast<std::uint8_t>(1u << (7 - (abn % 8)));
    if (used)
    {
        m_window[local] |= mask;
    }
    else
    {
        m_window[local] &= static_cast<std::uint8_t>(~mask);
    }
    m_window_dirty = true;
    return k_fs_ok;
}

} // namespace atlas::hfsplus
