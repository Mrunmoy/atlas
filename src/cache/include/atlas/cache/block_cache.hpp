// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file block_cache.hpp
/// @brief Bounded, caller-owned block cache with write-through/write-back policies and durability barriers.

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/error.hpp"
#include "atlas/core/sync.hpp"
#include "atlas/core/time.hpp"
#include "atlas/observability/metrics.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace atlas::cache
{

/// Write caching policy.
enum class write_policy : uint8_t
{
    /// Writes bypass cache (or update cached line) and immediately write + sync to backend.
    write_through = 0U,
    /// Writes buffer in dirty cache lines until eviction or explicit sync() barrier.
    write_back = 1U,
};

/// Behaviour when all cache slots are dirty and a new sector must be cached.
enum class full_cache_policy : uint8_t
{
    /// Automatically flush the LRU dirty slot to make room.
    evict_and_writeback = 0U,
    /// Reject with core::error::cache_full (strict backpressure, zero silent data loss).
    reject_backpressure = 1U,
};

/// Explicit durability state of writes observed through the cache.
enum class durability_state : uint8_t
{
    /// All writes have been flushed and backend::sync() succeeded.
    durable = 0U,
    /// One or more dirty sectors reside in volatile RAM cache (not yet persistent).
    volatile_dirty = 1U,
    /// A writeback or sync failed; media durability cannot be established until recovered.
    indeterminate = 2U,
};

/// Cache configuration.
struct cache_config
{
    write_policy policy{write_policy::write_back};
    full_cache_policy on_full{full_cache_policy::evict_and_writeback};
};

/// Caller-owned, zero-allocation LRU sector cache decorating any atlas::block::block_device.
template <std::size_t SlotCount, uint32_t SectorSize = 512U>
class block_cache final : public block::block_device
{
public:
    static_assert(SlotCount > 0U, "block_cache SlotCount must be > 0");

    explicit block_cache(block::block_device& backend,
                         cache_config cfg = {},
                         observability::storage_metrics* metrics = nullptr,
                         const core::monotonic_clock* clk = nullptr,
                         core::mutex_interface* mtx = nullptr) noexcept
        : m_backend(backend)
        , m_cfg(cfg)
        , m_metrics(metrics)
        , m_clk(clk)
        , m_mtx(mtx)
    {
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        block::block_device_info bi = m_backend.info();
        if (m_cfg.policy == write_policy::write_back)
        {
            bi.has_volatile_write_cache = true;
        }
        return bi;
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_backend.is_present();
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba,
                                           uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        const core::scoped_lock guard(m_mtx);
        const observability::scoped_latency timer(m_clk, m_metrics, observability::layer_id::cache);

        if (m_backend.info().sector_size != SectorSize)
        {
            return m_backend.read_sectors(lba, count, out);
        }
        if (out.size() < static_cast<std::size_t>(count) * SectorSize)
        {
            return core::error::invalid_argument;
        }

        for (uint32_t i = 0; i < count; ++i)
        {
            const uint64_t cur_lba = lba + i;
            uint8_t* dst = out.data() + (static_cast<std::size_t>(i) * SectorSize);
            const std::size_t hit = find_slot(cur_lba);
            if (hit < SlotCount)
            {
                m_slots[hit].last_use = ++m_seq;
                std::memcpy(dst, m_slots[hit].data.data(), SectorSize);
                if (m_metrics != nullptr)
                {
                    m_metrics->cache_hits.fetch_add(1U, std::memory_order_relaxed);
                }
                continue;
            }

            if (m_metrics != nullptr)
            {
                m_metrics->cache_misses.fetch_add(1U, std::memory_order_relaxed);
            }

            const std::size_t victim = select_slot_for_fill();
            if (victim >= SlotCount)
            {
                // All slots dirty under reject_backpressure: read directly without evicting dirty data
                const core::error rerr =
                    m_backend.read_sectors(cur_lba, 1U, std::span<uint8_t>(dst, SectorSize));
                if (rerr != core::error::ok)
                {
                    return rerr;
                }
                continue;
            }

            const core::error ev_err = evict_slot_if_needed(victim);
            if (ev_err != core::error::ok)
            {
                return ev_err;
            }

            const core::error rerr = m_backend.read_sectors(cur_lba, 1U, m_slots[victim].data);
            if (rerr != core::error::ok)
            {
                return rerr;
            }
            m_slots[victim].valid = true;
            m_slots[victim].dirty = false;
            m_slots[victim].lba = cur_lba;
            m_slots[victim].last_use = ++m_seq;
            std::memcpy(dst, m_slots[victim].data.data(), SectorSize);
        }
        return core::error::ok;
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba,
                                            uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        const core::scoped_lock guard(m_mtx);
        const observability::scoped_latency timer(m_clk, m_metrics, observability::layer_id::cache);

        if (m_backend.info().sector_size != SectorSize)
        {
            return m_backend.write_sectors(lba, count, data);
        }
        if (data.size() < static_cast<std::size_t>(count) * SectorSize)
        {
            return core::error::invalid_argument;
        }
        if (m_backend.info().read_only)
        {
            return core::error::read_only;
        }

        for (uint32_t i = 0; i < count; ++i)
        {
            const uint64_t cur_lba = lba + i;
            const uint8_t* src = data.data() + (static_cast<std::size_t>(i) * SectorSize);
            std::size_t slot = find_slot(cur_lba);

            if (m_cfg.policy == write_policy::write_through)
            {
                const core::error werr = m_backend.write_sectors(
                    cur_lba, 1U, std::span<const uint8_t>(src, SectorSize));
                if (werr != core::error::ok)
                {
                    m_indeterminate = true;
                    if (m_metrics != nullptr)
                    {
                        m_metrics->indeterminate_writes.fetch_add(1U, std::memory_order_relaxed);
                    }
                    return werr;
                }
                if (slot < SlotCount)
                {
                    std::memcpy(m_slots[slot].data.data(), src, SectorSize);
                    m_slots[slot].last_use = ++m_seq;
                    m_slots[slot].dirty = false;
                }
                continue;
            }

            // write_back policy
            if (slot == SlotCount)
            {
                slot = select_slot_for_fill();
                if (slot >= SlotCount)
                {
                    if (m_metrics != nullptr)
                    {
                        m_metrics->cache_full_rejects.fetch_add(1U, std::memory_order_relaxed);
                    }
                    return core::error::cache_full;
                }
                const core::error ev_err = evict_slot_if_needed(slot);
                if (ev_err != core::error::ok)
                {
                    return ev_err;
                }
                m_slots[slot].valid = true;
                m_slots[slot].lba = cur_lba;
                m_slots[slot].dirty = false;
            }
            else if (m_metrics != nullptr)
            {
                m_metrics->cache_hits.fetch_add(1U, std::memory_order_relaxed);
            }

            std::memcpy(m_slots[slot].data.data(), src, SectorSize);
            m_slots[slot].last_use = ++m_seq;
            if (!m_slots[slot].dirty)
            {
                m_slots[slot].dirty = true;
                m_slots[slot].dirty_order = ++m_dirty_seq;
                ++m_dirty_count;
                if (m_metrics != nullptr)
                {
                    m_metrics->cache_dirty_current.store(m_dirty_count, std::memory_order_relaxed);
                    m_metrics->update_high_water(m_metrics->cache_dirty_high_water, m_dirty_count);
                }
            }
        }
        return core::error::ok;
    }

    /// Durability barrier: flush all dirty sectors in write order, then sync backend.
    [[nodiscard]] core::error sync() noexcept override
    {
        const core::scoped_lock guard(m_mtx);
        const observability::scoped_latency timer(m_clk, m_metrics, observability::layer_id::sync);

        // Flush dirty slots in FIFO dirty_order for deterministic write ordering
        while (m_dirty_count > 0U)
        {
            std::size_t oldest_dirty = SlotCount;
            uint64_t best_order = UINT64_MAX;
            for (std::size_t i = 0; i < SlotCount; ++i)
            {
                if (m_slots[i].valid && m_slots[i].dirty && m_slots[i].dirty_order < best_order)
                {
                    best_order = m_slots[i].dirty_order;
                    oldest_dirty = i;
                }
            }
            if (oldest_dirty == SlotCount)
            {
                break;
            }
            const core::error werr = flush_slot(oldest_dirty);
            if (werr != core::error::ok)
            {
                m_indeterminate = true;
                if (m_metrics != nullptr)
                {
                    m_metrics->indeterminate_writes.fetch_add(1U, std::memory_order_relaxed);
                }
                return werr;
            }
        }

        const core::error serr = m_backend.sync();
        if (serr != core::error::ok)
        {
            m_indeterminate = true;
            return serr;
        }
        m_indeterminate = false;
        return core::error::ok;
    }

    /// Invalidate all clean entries; fails with error::busy if dirty entries exist unless force_discard is true.
    [[nodiscard]] core::error invalidate_all(bool force_discard_dirty = false) noexcept
    {
        const core::scoped_lock guard(m_mtx);
        if (m_dirty_count > 0U && !force_discard_dirty)
        {
            return core::error::busy;
        }
        for (slot_t& s : m_slots)
        {
            s.valid = false;
            s.dirty = false;
        }
        m_dirty_count = 0U;
        if (force_discard_dirty)
        {
            m_indeterminate = false;
            if (m_metrics != nullptr)
            {
                m_metrics->recovery_events.fetch_add(1U, std::memory_order_relaxed);
                m_metrics->cache_dirty_current.store(0U, std::memory_order_relaxed);
            }
        }
        return core::error::ok;
    }

    [[nodiscard]] std::size_t dirty_count() const noexcept
    {
        const core::scoped_lock guard(m_mtx);
        return m_dirty_count;
    }

    [[nodiscard]] durability_state durability() const noexcept
    {
        const core::scoped_lock guard(m_mtx);
        if (m_indeterminate)
        {
            return durability_state::indeterminate;
        }
        return (m_dirty_count > 0U) ? durability_state::volatile_dirty : durability_state::durable;
    }

private:
    struct slot_t
    {
        uint64_t lba{0U};
        uint64_t last_use{0U};
        uint64_t dirty_order{0U};
        bool valid{false};
        bool dirty{false};
        std::array<uint8_t, SectorSize> data{};
    };

    [[nodiscard]] std::size_t find_slot(uint64_t lba) const noexcept
    {
        for (std::size_t i = 0; i < SlotCount; ++i)
        {
            if (m_slots[i].valid && m_slots[i].lba == lba)
            {
                return i;
            }
        }
        return SlotCount;
    }

    [[nodiscard]] std::size_t select_slot_for_fill() const noexcept
    {
        // Prefer invalid slot, then LRU clean slot, then LRU dirty slot (unless reject_backpressure)
        for (std::size_t i = 0; i < SlotCount; ++i)
        {
            if (!m_slots[i].valid)
            {
                return i;
            }
        }
        std::size_t best_clean = SlotCount;
        uint64_t best_clean_seq = UINT64_MAX;
        std::size_t best_dirty = SlotCount;
        uint64_t best_dirty_seq = UINT64_MAX;

        for (std::size_t i = 0; i < SlotCount; ++i)
        {
            if (!m_slots[i].dirty)
            {
                if (m_slots[i].last_use < best_clean_seq)
                {
                    best_clean_seq = m_slots[i].last_use;
                    best_clean = i;
                }
            }
            else if (m_slots[i].last_use < best_dirty_seq)
            {
                best_dirty_seq = m_slots[i].last_use;
                best_dirty = i;
            }
        }

        if (best_clean < SlotCount)
        {
            return best_clean;
        }
        return (m_cfg.on_full == full_cache_policy::evict_and_writeback) ? best_dirty : SlotCount;
    }

    [[nodiscard]] core::error flush_slot(std::size_t idx) noexcept
    {
        const core::error werr =
            m_backend.write_sectors(m_slots[idx].lba, 1U, m_slots[idx].data);
        if (werr != core::error::ok)
        {
            return werr;
        }
        m_slots[idx].dirty = false;
        if (m_dirty_count > 0U)
        {
            --m_dirty_count;
        }
        if (m_metrics != nullptr)
        {
            m_metrics->cache_writebacks.fetch_add(1U, std::memory_order_relaxed);
            m_metrics->cache_dirty_current.store(m_dirty_count, std::memory_order_relaxed);
        }
        return core::error::ok;
    }

    [[nodiscard]] core::error evict_slot_if_needed(std::size_t idx) noexcept
    {
        if (!m_slots[idx].valid)
        {
            return core::error::ok;
        }
        if (m_slots[idx].dirty)
        {
            const core::error ferr = flush_slot(idx);
            if (ferr != core::error::ok)
            {
                m_indeterminate = true;
                return ferr;
            }
        }
        m_slots[idx].valid = false;
        if (m_metrics != nullptr)
        {
            m_metrics->cache_evictions.fetch_add(1U, std::memory_order_relaxed);
        }
        return core::error::ok;
    }

    block::block_device& m_backend;
    cache_config m_cfg{};
    observability::storage_metrics* m_metrics{nullptr};
    const core::monotonic_clock* m_clk{nullptr};
    mutable core::mutex_interface* m_mtx{nullptr};

    std::array<slot_t, SlotCount> m_slots{};
    uint64_t m_seq{0U};
    uint64_t m_dirty_seq{0U};
    std::size_t m_dirty_count{0U};
    bool m_indeterminate{false};
};

} // namespace atlas::cache
