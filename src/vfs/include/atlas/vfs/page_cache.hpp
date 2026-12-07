// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file page_cache.hpp
/// @brief Optional caller-owned, zero-allocation VFS-level file-data page cache above volume_mutex.

#pragma once

#include "atlas/core/error.hpp"
#include "atlas/core/result.hpp"
#include "atlas/core/sync.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace atlas::vfs
{

/// Selectable VFS file-data cache policy.
enum class cache_policy : uint8_t
{
    /// Cache disabled; all I/O routes directly through the backend.
    disabled = 0U,
    /// Cache reads; writes go directly to backend and keep cached pages coherent.
    read_only = 1U,
    /// Cache reads and writes; writes synchronously persist to backend before returning.
    write_through = 2U,
    /// Cache reads and buffer writes in RAM; writes become durable on sync()/close()/unmount().
    write_back = 3U,
    /// Bypass cache for this mount/operation while maintaining coherence.
    bypass = 4U,
    /// Write-back with sequential streaming hint (evicts flushed sequential pages first).
    sequential_streaming = 5U,
};

/// Backpressure policy when all cache pages are dirty/pinned during a buffered write.
enum class cache_backpressure : uint8_t
{
    /// Return core::error::cache_full immediately without blocking on the backend.
    reject_when_full = 0U,
    /// Flush dirty pages through the backend to free capacity before accepting more writes.
    flush_when_full = 1U,
};

/// Explicit page slot lifecycle state.
enum class page_state : uint8_t
{
    empty = 0U,
    filling = 1U,
    clean = 2U,
    dirty = 3U,
    flushing = 4U,
    error_indeterminate = 5U,
};

/// Stable file-object page key (never path-string-only).
struct page_key
{
    uint32_t mount_gen{0U};
    uint64_t file_id{0U};
    uint64_t page_index{0U};

    [[nodiscard]] constexpr bool operator==(const page_key&) const noexcept = default;
};

/// Observable statistics for the VFS page cache.
struct page_cache_stats
{
    uint64_t read_hits{0U};
    uint64_t read_misses{0U};
    uint64_t write_hits{0U};
    uint64_t write_misses{0U};
    uint64_t writebacks{0U};
    uint64_t writeback_errors{0U};
    uint64_t evictions{0U};
    uint64_t backpressure_rejects{0U};
    uint64_t invalidations{0U};
    std::size_t dirty_pages{0U};
    std::size_t used_pages{0U};
    std::size_t capacity_pages{0U};
    std::size_t page_bytes{0U};
};

/// Result of attempting to read a single page from the cache.
struct cache_read_probe
{
    bool hit{false};
    bool need_fill{false};
    std::size_t slot_index{0U};
    uint64_t slot_gen{0U};
    std::size_t bytes_copied{0U};
    uint32_t valid_bytes{0U};
};

/// Result of preparing a single dirty page snapshot for lock-free backend writeback.
struct dirty_page_snapshot
{
    bool found{false};
    std::size_t slot_index{0U};
    uint64_t slot_gen{0U};
    page_key key{};
    uint64_t version{0U};
    uint32_t valid_bytes{0U};
};

/// Abstract caller-owned VFS file-data page cache interface (zero heap, non-virtual protected dtor).
///
/// Lock contract:
/// - Internal `cache_mtx` is a leaf lock relative to `vfs_table_mtx` and `volume_mutex`, and is
///   NEVER held across blocking backend I/O (`volume_mutex`).
class page_cache_interface
{
public:
    [[nodiscard]] virtual std::size_t page_size() const noexcept = 0;
    [[nodiscard]] virtual std::size_t max_pages() const noexcept = 0;
    [[nodiscard]] virtual cache_policy policy() const noexcept = 0;
    virtual void set_policy(cache_policy p) noexcept = 0;
    [[nodiscard]] virtual cache_backpressure backpressure() const noexcept = 0;
    virtual void set_backpressure(cache_backpressure bp) noexcept = 0;
    [[nodiscard]] virtual page_cache_stats stats() const noexcept = 0;

    /// Track/query cached logical file size for `(mount_gen, file_id)`.
    virtual void register_file_size(uint32_t mount_gen, uint64_t file_id, uint64_t size) noexcept = 0;
    [[nodiscard]] virtual bool get_file_size(uint32_t mount_gen,
                                             uint64_t file_id,
                                             uint64_t& out_size) const noexcept = 0;
    virtual void update_file_size_at_least(uint32_t mount_gen,
                                           uint64_t file_id,
                                           uint64_t min_size) noexcept = 0;

    /// Probe for a read of `[page_offset, page_offset + out.size())` within `key`.
    /// - If hit: copies bytes into `out` and sets `res.hit = true` (no backend I/O needed!).
    /// - If miss: reserves a `filling` slot and sets `res.need_fill = true` + `res.slot_index` + `res.slot_gen`.
    /// - If another thread is currently filling `key`: waits via `condvar_interface` then retries
    ///   (returns `core::error::busy` in single-threaded bare-metal mode where `mtx == nullptr`).
    /// - Returns `core::error::cache_full` if no clean victim exists to reserve for a fill.
    [[nodiscard]] virtual core::result<cache_read_probe> begin_read_page(
        page_key key,
        std::size_t page_offset,
        std::span<uint8_t> out) noexcept = 0;

    /// Complete a page fill previously reserved by `begin_read_page()`.
    /// Verifies `slot_gen` to prevent ABA corruption; respects `pending_invalidate`.
    virtual void complete_fill_page(std::size_t slot_index,
                                    uint64_t slot_gen,
                                    std::span<const uint8_t> filled_data,
                                    core::error fill_err) noexcept = 0;

    /// Buffer a write into `[page_offset, page_offset + data.size())` of `key` under `cache_mtx`.
    /// - If `is_full_page_overwrite` is true or the page is already cached, accepts the write without
    ///   requiring a prior backend read!
    /// - If the page is NOT cached and this is a partial write (`!is_full_page_overwrite`), returns
    ///   `core::error::not_found` so the caller can perform a read-modify-write fill first.
    /// - Returns `core::error::cache_full` when all slots are dirty/pinned.
    [[nodiscard]] virtual core::error write_page(page_key key,
                                                 std::size_t page_offset,
                                                 std::span<const uint8_t> data,
                                                 bool mark_dirty,
                                                 bool is_full_page_overwrite,
                                                 uint32_t min_valid_bytes) noexcept = 0;

    /// Update an already-cached page in place (used by write-through / read-only coherence).
    /// Does not allocate a new slot on miss; respects `error_indeterminate` and in-flight I/O.
    virtual void update_if_present(page_key key,
                                   std::size_t page_offset,
                                   std::span<const uint8_t> data,
                                   uint32_t min_valid_bytes) noexcept = 0;

    /// Snapshot the lowest-index dirty page for `(mount_gen, file_id)` into `snap_out`.
    /// Marks the slot `flushing` under `cache_mtx` and releases `cache_mtx` for lock-free I/O.
    /// If no `dirty` page matches but a matching page is currently `flushing`, waits via `condvar`
    /// so concurrent `sync()` callers never return early before durability is established!
    [[nodiscard]] virtual dirty_page_snapshot begin_flush_next_dirty(
        uint32_t mount_gen,
        bool filter_file_id,
        uint64_t file_id,
        std::span<uint8_t> snap_out) noexcept = 0;

    /// Finish a writeback started by `begin_flush_next_dirty()`.
    /// Verifies `slot_gen` (ABA-safe). If `io_err == ok`: marks `clean` ONLY if
    /// `slot.version == snap_version`; if a concurrent writer mutated the page during writeback
    /// (`slot.version != snap_version`), transitions `flushing -> dirty` so newer edits are flushed!
    virtual void complete_flush_page(std::size_t slot_index,
                                     uint64_t slot_gen,
                                     uint64_t snap_version,
                                     core::error io_err) noexcept = 0;

    /// Truncate cached pages for `(mount_gen, file_id)` to `new_size`: discards pages at/beyond
    /// `new_size` and zeroes the tail of any partial boundary page.
    virtual void truncate_file(uint32_t mount_gen, uint64_t file_id, uint64_t new_size) noexcept = 0;

    /// Invalidate all pages for `(mount_gen, file_id)`. If `mark_indeterminate_if_dirty` is true,
    /// counts discarded dirty pages as indeterminate errors.
    virtual std::size_t invalidate_file(uint32_t mount_gen,
                                        uint64_t file_id,
                                        bool mark_indeterminate_if_dirty = false) noexcept = 0;

    /// Invalidate all pages belonging to `mount_gen` (clean unmount, forced unmount, or removal).
    /// Returns the number of dirty pages discarded (0 on clean unmount after flush).
    virtual std::size_t invalidate_mount(uint32_t mount_gen,
                                         bool mark_indeterminate_if_dirty = false) noexcept = 0;

    /// Clear `error_indeterminate` state on a mount after explicit caller recovery.
    virtual void clear_errors(uint32_t mount_gen) noexcept = 0;

    /// Returns true if any page for `(mount_gen, file_id)` (or mount) is in `error_indeterminate`.
    [[nodiscard]] virtual bool has_errors(uint32_t mount_gen,
                                          bool filter_file_id = false,
                                          uint64_t file_id = 0U) const noexcept = 0;

    /// Returns true if any page for `mount_gen` is currently `dirty` or `flushing`.
    [[nodiscard]] virtual bool has_dirty_pages(uint32_t mount_gen) const noexcept = 0;

protected:
    ~page_cache_interface() = default;
};

/// Caller-owned, fixed-capacity, zero-allocation VFS file-data page cache.
///
/// Memory footprint: `MaxPages * (PageBytes + ~64) + MaxTrackedFiles * 24` bytes, all statically
/// sized inside the caller's object (zero heap allocation in Strict mode).
template <std::size_t MaxPages, std::size_t PageBytes = 512U, std::size_t MaxTrackedFiles = 32U>
class vfs_page_cache final : public page_cache_interface
{
    static_assert(MaxPages >= 1U, "vfs_page_cache requires at least 1 page");
    static_assert(PageBytes >= 64U && (PageBytes & (PageBytes - 1U)) == 0U,
                  "PageBytes must be a power of 2 >= 64");

public:
    explicit vfs_page_cache(cache_policy pol = cache_policy::write_back,
                            cache_backpressure bp = cache_backpressure::reject_when_full,
                            core::mutex_interface* mtx = nullptr,
                            core::condvar_interface* cv = nullptr) noexcept
        : m_policy(pol)
        , m_bp(bp)
        , m_mtx(mtx)
        , m_cv(cv)
    {
        m_stats.capacity_pages = MaxPages;
        m_stats.page_bytes = PageBytes;
    }

    vfs_page_cache(const vfs_page_cache&) = delete;
    vfs_page_cache& operator=(const vfs_page_cache&) = delete;

    [[nodiscard]] std::size_t page_size() const noexcept override { return PageBytes; }
    [[nodiscard]] std::size_t max_pages() const noexcept override { return MaxPages; }

    [[nodiscard]] cache_policy policy() const noexcept override
    {
        const core::scoped_lock g(m_mtx);
        return m_policy;
    }

    void set_policy(cache_policy p) noexcept override
    {
        const core::scoped_lock g(m_mtx);
        m_policy = p;
    }

    [[nodiscard]] cache_backpressure backpressure() const noexcept override
    {
        const core::scoped_lock g(m_mtx);
        return m_bp;
    }

    void set_backpressure(cache_backpressure bp) noexcept override
    {
        const core::scoped_lock g(m_mtx);
        m_bp = bp;
    }

    [[nodiscard]] page_cache_stats stats() const noexcept override
    {
        const core::scoped_lock g(m_mtx);
        page_cache_stats s = m_stats;
        std::size_t dirty = 0U;
        std::size_t used = 0U;
        for (const auto& p : m_pages)
        {
            if (p.state != page_state::empty)
            {
                ++used;
            }
            if (p.state == page_state::dirty || p.state == page_state::flushing ||
                p.state == page_state::error_indeterminate)
            {
                ++dirty;
            }
        }
        s.dirty_pages = dirty;
        s.used_pages = used;
        return s;
    }

    void register_file_size(uint32_t mount_gen, uint64_t file_id, uint64_t size) noexcept override
    {
        const core::scoped_lock g(m_mtx);
        for (auto& f : m_files)
        {
            if (f.in_use && f.mount_gen == mount_gen && f.file_id == file_id)
            {
                // Preserve larger dirty cached size if buffered writes already extended the file.
                if (size > f.logical_size)
                {
                    f.logical_size = size;
                }
                return;
            }
        }
        for (auto& f : m_files)
        {
            if (!f.in_use)
            {
                f.in_use = true;
                f.mount_gen = mount_gen;
                f.file_id = file_id;
                f.logical_size = size;
                return;
            }
        }
        // Evict oldest tracked file entry with no dirty pages if table is full.
        for (auto& f : m_files)
        {
            if (!has_dirty_locked(f.mount_gen, f.file_id))
            {
                f.in_use = true;
                f.mount_gen = mount_gen;
                f.file_id = file_id;
                f.logical_size = size;
                return;
            }
        }
    }

    [[nodiscard]] bool get_file_size(uint32_t mount_gen,
                                     uint64_t file_id,
                                     uint64_t& out_size) const noexcept override
    {
        const core::scoped_lock g(m_mtx);
        for (const auto& f : m_files)
        {
            if (f.in_use && f.mount_gen == mount_gen && f.file_id == file_id)
            {
                out_size = f.logical_size;
                return true;
            }
        }
        return false;
    }

    void update_file_size_at_least(uint32_t mount_gen,
                                   uint64_t file_id,
                                   uint64_t min_size) noexcept override
    {
        const core::scoped_lock g(m_mtx);
        for (auto& f : m_files)
        {
            if (f.in_use && f.mount_gen == mount_gen && f.file_id == file_id)
            {
                if (min_size > f.logical_size)
                {
                    f.logical_size = min_size;
                }
                return;
            }
        }
        for (auto& f : m_files)
        {
            if (!f.in_use)
            {
                f.in_use = true;
                f.mount_gen = mount_gen;
                f.file_id = file_id;
                f.logical_size = min_size;
                return;
            }
        }
    }

    [[nodiscard]] core::result<cache_read_probe> begin_read_page(
        page_key key,
        std::size_t page_offset,
        std::span<uint8_t> out) noexcept override
    {
        if (page_offset >= PageBytes)
        {
            return core::error::invalid_argument;
        }
        const core::scoped_lock g(m_mtx);
        for (;;)
        {
            const std::size_t idx = find_locked(key);
            if (idx != MaxPages)
            {
                page_slot& slot = m_pages[idx];
                if (slot.state == page_state::filling)
                {
                    if (!wait_locked())
                    {
                        return core::error::busy;
                    }
                    continue;
                }
                if (slot.state == page_state::error_indeterminate)
                {
                    return core::error::indeterminate_write;
                }
                slot.lru_tick = ++m_tick;
                ++m_stats.read_hits;
                std::size_t copied = 0U;
                if (page_offset < slot.valid_bytes)
                {
                    const std::size_t avail = static_cast<std::size_t>(slot.valid_bytes) - page_offset;
                    copied = (out.size() < avail) ? out.size() : avail;
                    if (copied > 0U)
                    {
                        std::memcpy(out.data(), slot.data.data() + page_offset, copied);
                    }
                }
                return cache_read_probe{
                    .hit = true,
                    .need_fill = false,
                    .slot_index = idx,
                    .slot_gen = slot.slot_gen,
                    .bytes_copied = copied,
                    .valid_bytes = slot.valid_bytes,
                };
            }

            // Cache miss: reserve a clean/empty victim slot in `filling` state.
            const std::size_t victim = select_victim_locked();
            if (victim == MaxPages)
            {
                ++m_stats.backpressure_rejects;
                return core::error::cache_full;
            }
            if (m_pages[victim].state == page_state::clean)
            {
                ++m_stats.evictions;
            }
            page_slot& slot = m_pages[victim];
            slot.key = key;
            slot.state = page_state::filling;
            slot.pending_invalidate = false;
            slot.slot_gen = ++m_next_slot_gen;
            slot.valid_bytes = 0U;
            slot.version = 0U;
            slot.lru_tick = ++m_tick;
            slot.sequential = (m_policy == cache_policy::sequential_streaming);
            ++m_stats.read_misses;
            return cache_read_probe{
                .hit = false,
                .need_fill = true,
                .slot_index = victim,
                .slot_gen = slot.slot_gen,
                .bytes_copied = 0U,
                .valid_bytes = 0U,
            };
        }
    }

    void complete_fill_page(std::size_t slot_index,
                            uint64_t slot_gen,
                            std::span<const uint8_t> filled_data,
                            core::error fill_err) noexcept override
    {
        const core::scoped_lock g(m_mtx);
        if (slot_index >= MaxPages)
        {
            return;
        }
        page_slot& slot = m_pages[slot_index];
        if (slot.state != page_state::filling || slot.slot_gen != slot_gen)
        {
            return;
        }
        if (fill_err != core::error::ok || slot.pending_invalidate)
        {
            slot.state = page_state::empty;
            slot.pending_invalidate = false;
            slot.valid_bytes = 0U;
            slot.key = page_key{};
            slot.slot_gen = ++m_next_slot_gen;
        }
        else
        {
            const std::size_t n = (filled_data.size() < PageBytes) ? filled_data.size() : PageBytes;
            if (n > 0U)
            {
                std::memcpy(slot.data.data(), filled_data.data(), n);
            }
            if (n < PageBytes)
            {
                std::memset(slot.data.data() + n, 0, PageBytes - n);
            }
            slot.valid_bytes = static_cast<uint32_t>(n);
            slot.state = page_state::clean;
            slot.lru_tick = ++m_tick;
        }
        if (m_cv != nullptr)
        {
            m_cv->notify_all();
        }
    }

    [[nodiscard]] core::error write_page(page_key key,
                                         std::size_t page_offset,
                                         std::span<const uint8_t> data,
                                         bool mark_dirty,
                                         bool is_full_page_overwrite,
                                         uint32_t min_valid_bytes) noexcept override
    {
        if (page_offset > PageBytes || data.size() > PageBytes - page_offset)
        {
            return core::error::invalid_argument;
        }
        const core::scoped_lock g(m_mtx);
        for (;;)
        {
            const std::size_t idx = find_locked(key);
            if (idx != MaxPages)
            {
                page_slot& slot = m_pages[idx];
                if (slot.state == page_state::filling)
                {
                    if (!wait_locked())
                    {
                        return core::error::busy;
                    }
                    continue;
                }
                if (slot.state == page_state::error_indeterminate)
                {
                    return core::error::indeterminate_write;
                }
                if (page_offset > slot.valid_bytes)
                {
                    std::memset(slot.data.data() + slot.valid_bytes, 0,
                                page_offset - slot.valid_bytes);
                }
                if (!data.empty())
                {
                    std::memcpy(slot.data.data() + page_offset, data.data(), data.size());
                }
                const uint32_t end_off = static_cast<uint32_t>(page_offset + data.size());
                slot.valid_bytes = std::max(slot.valid_bytes, std::max(end_off, min_valid_bytes));
                // Increment version ALWAYS on mutation so any concurrent writeback with an older
                // snapshot version will transition `flushing -> dirty` instead of `clean`!
                // CRITICAL: Keep `slot.state == page_state::flushing` if a writeback is currently
                // in flight so a second concurrent writeback cannot overtake the first!
                ++slot.version;
                if (mark_dirty)
                {
                    if (slot.state != page_state::flushing)
                    {
                        slot.state = page_state::dirty;
                    }
                }
                else if (is_full_page_overwrite && slot.state == page_state::dirty)
                {
                    slot.state = page_state::clean;
                }
                slot.lru_tick = ++m_tick;
                ++m_stats.write_hits;
                return core::error::ok;
            }

            if (!is_full_page_overwrite)
            {
                return core::error::not_found;
            }

            const std::size_t victim = select_victim_locked();
            if (victim == MaxPages)
            {
                ++m_stats.backpressure_rejects;
                return core::error::cache_full;
            }
            if (m_pages[victim].state == page_state::clean)
            {
                ++m_stats.evictions;
            }
            page_slot& slot = m_pages[victim];
            slot.key = key;
            slot.pending_invalidate = false;
            slot.slot_gen = ++m_next_slot_gen;
            std::memset(slot.data.data(), 0, PageBytes);
            if (!data.empty())
            {
                std::memcpy(slot.data.data() + page_offset, data.data(), data.size());
            }
            const uint32_t end_off = static_cast<uint32_t>(page_offset + data.size());
            slot.valid_bytes = std::max(end_off, min_valid_bytes);
            slot.version = 1U;
            slot.state = mark_dirty ? page_state::dirty : page_state::clean;
            slot.lru_tick = ++m_tick;
            slot.sequential = (m_policy == cache_policy::sequential_streaming);
            ++m_stats.write_misses;
            return core::error::ok;
        }
    }

    void update_if_present(page_key key,
                           std::size_t page_offset,
                           std::span<const uint8_t> data,
                           uint32_t min_valid_bytes) noexcept override
    {
        if (page_offset > PageBytes || data.size() > PageBytes - page_offset)
        {
            return;
        }
        const core::scoped_lock g(m_mtx);
        const std::size_t idx = find_locked(key);
        if (idx == MaxPages)
        {
            return;
        }
        page_slot& slot = m_pages[idx];
        if (slot.state == page_state::error_indeterminate)
        {
            return;
        }
        if (slot.state == page_state::filling || slot.state == page_state::flushing)
        {
            // Never recycle an in-flight slot directly (prevents ABA); defer invalidation to completion.
            slot.pending_invalidate = true;
            return;
        }
        if (page_offset > slot.valid_bytes)
        {
            std::memset(slot.data.data() + slot.valid_bytes, 0, page_offset - slot.valid_bytes);
        }
        if (!data.empty())
        {
            std::memcpy(slot.data.data() + page_offset, data.data(), data.size());
        }
        const uint32_t end_off = static_cast<uint32_t>(page_offset + data.size());
        slot.valid_bytes = std::max(slot.valid_bytes, std::max(end_off, min_valid_bytes));
        ++slot.version;
        slot.lru_tick = ++m_tick;
    }

    [[nodiscard]] dirty_page_snapshot begin_flush_next_dirty(
        uint32_t mount_gen,
        bool filter_file_id,
        uint64_t file_id,
        std::span<uint8_t> snap_out) noexcept override
    {
        dirty_page_snapshot snap{};
        if (snap_out.size() < PageBytes)
        {
            return snap;
        }
        const core::scoped_lock g(m_mtx);
        for (;;)
        {
            // Select lowest page_index dirty page for ordered sequential writeback.
            std::size_t best = MaxPages;
            bool any_flushing = false;
            for (std::size_t i = 0; i < MaxPages; ++i)
            {
                const page_slot& p = m_pages[i];
                if (p.key.mount_gen != mount_gen)
                {
                    continue;
                }
                if (filter_file_id && p.key.file_id != file_id)
                {
                    continue;
                }
                if (p.state == page_state::flushing)
                {
                    any_flushing = true;
                    continue;
                }
                if (p.state != page_state::dirty)
                {
                    continue;
                }
                if (best == MaxPages ||
                    p.key.file_id < m_pages[best].key.file_id ||
                    (p.key.file_id == m_pages[best].key.file_id &&
                     p.key.page_index < m_pages[best].key.page_index))
                {
                    best = i;
                }
            }
            if (best != MaxPages)
            {
                page_slot& slot = m_pages[best];
                std::memcpy(snap_out.data(), slot.data.data(), PageBytes);
                slot.state = page_state::flushing;
                snap.found = true;
                snap.slot_index = best;
                snap.slot_gen = slot.slot_gen;
                snap.key = slot.key;
                snap.version = slot.version;
                snap.valid_bytes = slot.valid_bytes;
                return snap;
            }
            // If another thread is currently flushing a matching page, wait until it finishes
            // so concurrent sync()/close() never returns before durability is established!
            if (any_flushing)
            {
                if (!wait_locked())
                {
                    return snap;
                }
                continue;
            }
            return snap;
        }
    }

    void complete_flush_page(std::size_t slot_index,
                             uint64_t slot_gen,
                             uint64_t snap_version,
                             core::error io_err) noexcept override
    {
        const core::scoped_lock g(m_mtx);
        if (slot_index >= MaxPages)
        {
            return;
        }
        page_slot& slot = m_pages[slot_index];
        if (slot.state != page_state::flushing || slot.slot_gen != slot_gen)
        {
            return;
        }
        if (io_err != core::error::ok)
        {
            slot.state = page_state::error_indeterminate;
            slot.pending_invalidate = false;
            ++m_stats.writeback_errors;
        }
        else
        {
            ++m_stats.writebacks;
            if (slot.pending_invalidate)
            {
                slot.state = page_state::empty;
                slot.pending_invalidate = false;
                slot.valid_bytes = 0U;
                slot.key = page_key{};
                slot.slot_gen = ++m_next_slot_gen;
            }
            else if (slot.version == snap_version)
            {
                slot.state = page_state::clean;
                if (slot.sequential)
                {
                    slot.lru_tick = 1U;
                }
            }
            else
            {
                // Concurrent writer mutated this page while writeback was in flight:
                // transition back to `dirty` so the newer data will be flushed!
                slot.state = page_state::dirty;
            }
        }
        if (m_cv != nullptr)
        {
            m_cv->notify_all();
        }
    }

    void truncate_file(uint32_t mount_gen, uint64_t file_id, uint64_t new_size) noexcept override
    {
        const core::scoped_lock g(m_mtx);
        for (auto& f : m_files)
        {
            if (f.in_use && f.mount_gen == mount_gen && f.file_id == file_id)
            {
                f.logical_size = new_size;
                break;
            }
        }
        const uint64_t boundary_page = new_size / PageBytes;
        const uint32_t boundary_rem = static_cast<uint32_t>(new_size % PageBytes);
        for (auto& p : m_pages)
        {
            if (p.state == page_state::empty || p.key.mount_gen != mount_gen ||
                p.key.file_id != file_id)
            {
                continue;
            }
            if (p.key.page_index > boundary_page ||
                (p.key.page_index == boundary_page && boundary_rem == 0U))
            {
                if (p.state == page_state::filling || p.state == page_state::flushing)
                {
                    p.pending_invalidate = true;
                }
                else
                {
                    p.state = page_state::empty;
                    p.valid_bytes = 0U;
                    p.key = page_key{};
                    p.slot_gen = ++m_next_slot_gen;
                }
                ++m_stats.invalidations;
            }
            else if (p.key.page_index == boundary_page && p.valid_bytes > boundary_rem)
            {
                if (p.state == page_state::filling || p.state == page_state::flushing)
                {
                    p.pending_invalidate = true;
                }
                else
                {
                    std::memset(p.data.data() + boundary_rem, 0, p.valid_bytes - boundary_rem);
                    p.valid_bytes = boundary_rem;
                    ++p.version;
                }
            }
        }
        if (m_cv != nullptr)
        {
            m_cv->notify_all();
        }
    }

    std::size_t invalidate_file(uint32_t mount_gen,
                                uint64_t file_id,
                                bool mark_indeterminate_if_dirty) noexcept override
    {
        const core::scoped_lock g(m_mtx);
        std::size_t dirty_discarded = 0U;
        for (auto& f : m_files)
        {
            if (f.in_use && f.mount_gen == mount_gen && f.file_id == file_id)
            {
                f.in_use = false;
            }
        }
        for (auto& p : m_pages)
        {
            if (p.state != page_state::empty && p.key.mount_gen == mount_gen &&
                p.key.file_id == file_id)
            {
                if (p.state == page_state::dirty || p.state == page_state::flushing)
                {
                    ++dirty_discarded;
                    if (mark_indeterminate_if_dirty)
                    {
                        ++m_stats.writeback_errors;
                    }
                }
                if (p.state == page_state::filling || p.state == page_state::flushing)
                {
                    p.pending_invalidate = true;
                }
                else
                {
                    p.state = page_state::empty;
                    p.valid_bytes = 0U;
                    p.key = page_key{};
                    p.slot_gen = ++m_next_slot_gen;
                }
                ++m_stats.invalidations;
            }
        }
        if (m_cv != nullptr)
        {
            m_cv->notify_all();
        }
        return dirty_discarded;
    }

    std::size_t invalidate_mount(uint32_t mount_gen,
                                 bool mark_indeterminate_if_dirty) noexcept override
    {
        const core::scoped_lock g(m_mtx);
        std::size_t dirty_discarded = 0U;
        for (auto& f : m_files)
        {
            if (f.in_use && f.mount_gen == mount_gen)
            {
                f.in_use = false;
            }
        }
        for (auto& p : m_pages)
        {
            if (p.state != page_state::empty && p.key.mount_gen == mount_gen)
            {
                if (p.state == page_state::dirty || p.state == page_state::flushing)
                {
                    ++dirty_discarded;
                    if (mark_indeterminate_if_dirty)
                    {
                        ++m_stats.writeback_errors;
                    }
                }
                if (p.state == page_state::filling || p.state == page_state::flushing)
                {
                    p.pending_invalidate = true;
                }
                else
                {
                    p.state = page_state::empty;
                    p.valid_bytes = 0U;
                    p.key = page_key{};
                    p.slot_gen = ++m_next_slot_gen;
                }
                ++m_stats.invalidations;
            }
        }
        if (m_cv != nullptr)
        {
            m_cv->notify_all();
        }
        return dirty_discarded;
    }

    void clear_errors(uint32_t mount_gen) noexcept override
    {
        const core::scoped_lock g(m_mtx);
        for (auto& f : m_files)
        {
            if (f.in_use && f.mount_gen == mount_gen)
            {
                f.in_use = false;
            }
        }
        for (auto& p : m_pages)
        {
            if (p.state == page_state::error_indeterminate && p.key.mount_gen == mount_gen)
            {
                p.state = page_state::empty;
                p.valid_bytes = 0U;
                p.key = page_key{};
                p.slot_gen = ++m_next_slot_gen;
            }
        }
        if (m_cv != nullptr)
        {
            m_cv->notify_all();
        }
    }

    [[nodiscard]] bool has_errors(uint32_t mount_gen,
                                  bool filter_file_id = false,
                                  uint64_t file_id = 0U) const noexcept override
    {
        const core::scoped_lock g(m_mtx);
        for (const auto& p : m_pages)
        {
            if (p.state == page_state::error_indeterminate && p.key.mount_gen == mount_gen &&
                (!filter_file_id || p.key.file_id == file_id))
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool has_dirty_pages(uint32_t mount_gen) const noexcept override
    {
        const core::scoped_lock g(m_mtx);
        for (const auto& p : m_pages)
        {
            if (p.key.mount_gen == mount_gen &&
                (p.state == page_state::dirty || p.state == page_state::flushing))
            {
                return true;
            }
        }
        return false;
    }

private:
    struct page_slot
    {
        page_key key{};
        page_state state{page_state::empty};
        bool pending_invalidate{false};
        uint64_t slot_gen{0U};
        uint32_t valid_bytes{0U};
        uint64_t version{0U};
        uint64_t lru_tick{0U};
        bool sequential{false};
        std::array<uint8_t, PageBytes> data{};
    };

    struct file_size_entry
    {
        bool in_use{false};
        uint32_t mount_gen{0U};
        uint64_t file_id{0U};
        uint64_t logical_size{0U};
    };

    [[nodiscard]] std::size_t find_locked(page_key key) const noexcept
    {
        for (std::size_t i = 0; i < MaxPages; ++i)
        {
            if (m_pages[i].state != page_state::empty && !m_pages[i].pending_invalidate &&
                m_pages[i].key == key)
            {
                return i;
            }
        }
        return MaxPages;
    }

    [[nodiscard]] bool has_dirty_locked(uint32_t mount_gen, uint64_t file_id) const noexcept
    {
        for (const auto& p : m_pages)
        {
            if ((p.state == page_state::dirty || p.state == page_state::flushing) &&
                p.key.mount_gen == mount_gen && p.key.file_id == file_id)
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::size_t select_victim_locked() const noexcept
    {
        for (std::size_t i = 0; i < MaxPages; ++i)
        {
            if (m_pages[i].state == page_state::empty)
            {
                return i;
            }
        }
        std::size_t best = MaxPages;
        for (std::size_t i = 0; i < MaxPages; ++i)
        {
            if (m_pages[i].state == page_state::clean)
            {
                if (best == MaxPages || m_pages[i].lru_tick < m_pages[best].lru_tick)
                {
                    best = i;
                }
            }
        }
        return best;
    }

    [[nodiscard]] bool wait_locked() noexcept
    {
        if (m_mtx == nullptr)
        {
            return false;
        }
        if (m_cv != nullptr)
        {
            m_cv->wait(*m_mtx);
            return true;
        }
        m_mtx->unlock();
        m_mtx->yield();
        m_mtx->lock();
        return true;
    }

    cache_policy m_policy{cache_policy::write_back};
    cache_backpressure m_bp{cache_backpressure::reject_when_full};
    core::mutex_interface* m_mtx{nullptr};
    core::condvar_interface* m_cv{nullptr};
    uint64_t m_tick{0U};
    uint64_t m_next_slot_gen{0U};
    page_cache_stats m_stats{};
    std::array<page_slot, MaxPages> m_pages{};
    std::array<file_size_entry, MaxTrackedFiles> m_files{};
};

} // namespace atlas::vfs
