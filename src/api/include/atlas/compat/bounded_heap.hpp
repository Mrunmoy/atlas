// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file bounded_heap.hpp
/// @brief Optional caller-supplied bounded compatibility heap for Standard/Hybrid profiles (never
/// overrides global malloc/new).

#pragma once

#include "atlas/core/error.hpp"
#include "atlas/core/sync.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace atlas::compat
{

/// Usage & fragmentation telemetry for the optional bounded compatibility heap.
struct heap_stats
{
    std::size_t total_bytes{0U};
    std::size_t used_bytes{0U};
    std::size_t high_water_bytes{0U};
    std::size_t active_allocations{0U};
    std::size_t failed_allocations{0U};
};

/// Explicit, caller-owned, first-fit coalescing allocator over a caller-supplied byte arena.
/// Used by Standard/Hybrid compatibility layers with explicit memory budgets — never replaces
/// global operator new/malloc.
class bounded_heap
{
public:
    explicit bounded_heap(std::span<uint8_t> arena, core::mutex_interface* mtx = nullptr) noexcept
        : m_mtx(mtx)
    {
        reset(arena);
    }

    void reset(std::span<uint8_t> arena) noexcept
    {
        const core::scoped_lock guard(m_mtx);
        m_stats = heap_stats{};
        m_head = nullptr;
        if (arena.size() < sizeof(block_header) + k_align)
        {
            return;
        }
        const auto raw = reinterpret_cast<std::uintptr_t>(arena.data());
        const std::uintptr_t aligned = (raw + (k_align - 1U)) & ~(k_align - 1U);
        const std::size_t shift = static_cast<std::size_t>(aligned - raw);
        if (shift >= arena.size() || (arena.size() - shift) < sizeof(block_header) + k_align)
        {
            return;
        }
        const std::size_t usable = (arena.size() - shift) & ~(k_align - 1U);
        m_head = reinterpret_cast<block_header*>(aligned);
        m_head->size = usable - sizeof(block_header);
        m_head->free = true;
        m_head->next = nullptr;
        m_stats.total_bytes = m_head->size;
    }

    [[nodiscard]] void* allocate(std::size_t bytes) noexcept
    {
        if (bytes == 0U)
        {
            bytes = k_align;
        }
        const std::size_t req = (bytes + (k_align - 1U)) & ~(k_align - 1U);
        const core::scoped_lock guard(m_mtx);

        block_header* cur = m_head;
        while (cur != nullptr)
        {
            if (cur->free && cur->size >= req)
            {
                if (cur->size >= req + sizeof(block_header) + k_align)
                {
                    auto* next_blk = reinterpret_cast<block_header*>(
                        reinterpret_cast<uint8_t*>(cur) + sizeof(block_header) + req);
                    next_blk->size = cur->size - req - sizeof(block_header);
                    next_blk->free = true;
                    next_blk->next = cur->next;
                    cur->size = req;
                    cur->next = next_blk;
                }
                cur->free = false;
                m_stats.used_bytes += cur->size;
                if (m_stats.used_bytes > m_stats.high_water_bytes)
                {
                    m_stats.high_water_bytes = m_stats.used_bytes;
                }
                ++m_stats.active_allocations;
                return reinterpret_cast<uint8_t*>(cur) + sizeof(block_header);
            }
            cur = cur->next;
        }

        ++m_stats.failed_allocations;
        return nullptr;
    }

    void deallocate(void* ptr) noexcept
    {
        if (ptr == nullptr)
        {
            return;
        }
        const core::scoped_lock guard(m_mtx);
        auto* hdr =
            reinterpret_cast<block_header*>(static_cast<uint8_t*>(ptr) - sizeof(block_header));
        if (hdr->free)
        {
            return;
        }
        hdr->free = true;
        if (m_stats.used_bytes >= hdr->size)
        {
            m_stats.used_bytes -= hdr->size;
        }
        if (m_stats.active_allocations > 0U)
        {
            --m_stats.active_allocations;
        }

        // Coalesce adjacent free blocks
        block_header* cur = m_head;
        while (cur != nullptr && cur->next != nullptr)
        {
            if (cur->free && cur->next->free)
            {
                cur->size += sizeof(block_header) + cur->next->size;
                cur->next = cur->next->next;
            }
            else
            {
                cur = cur->next;
            }
        }
    }

    [[nodiscard]] heap_stats stats() const noexcept
    {
        const core::scoped_lock guard(m_mtx);
        return m_stats;
    }

private:
    static constexpr std::size_t k_align = alignof(std::max_align_t);

    struct alignas(std::max_align_t) block_header
    {
        std::size_t size{0U};
        block_header* next{nullptr};
        bool free{true};
    };

    block_header* m_head{nullptr};
    heap_stats m_stats{};
    mutable core::mutex_interface* m_mtx{nullptr};
};

} // namespace atlas::compat
