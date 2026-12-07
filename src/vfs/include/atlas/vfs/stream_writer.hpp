// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file stream_writer.hpp
/// @brief Optional bounded, zero-allocation sequential streaming writer with caller-owned buffer leases and explicit backpressure.

#pragma once

#include "atlas/core/error.hpp"
#include "atlas/core/result.hpp"
#include "atlas/core/sync.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace atlas::vfs
{

/// Handle to a caller-owned zero-copy streaming buffer lease.
struct stream_buffer_lease
{
    uint16_t slot{UINT16_MAX};
    uint16_t generation{0U};
    std::span<uint8_t> buffer{};

    [[nodiscard]] constexpr bool valid() const noexcept
    {
        return slot != UINT16_MAX && !buffer.empty();
    }
};

/// Observable statistics for `sequential_stream_writer`.
struct stream_writer_stats
{
    uint64_t leases_acquired{0U};
    uint64_t leases_committed{0U};
    uint64_t leases_cancelled{0U};
    uint64_t leases_written{0U};
    uint64_t bytes_written{0U};
    uint64_t backpressure_rejects{0U};
    uint64_t write_errors{0U};
    std::size_t queued_leases{0U};
    std::size_t in_use_leases{0U};
    std::size_t capacity_leases{0U};
};

/// Caller-owned, fixed-capacity sequential streaming writer for continuous data acquisition.
///
/// Workflow (zero copy from producer into Atlas):
/// 1. Producer calls `acquire_lease()` -> receives a writable `stream_buffer_lease` or `error::queue_full`.
/// 2. Producer fills `lease.buffer.subspan(0, n)` directly (e.g. from DMA/ADC/sensor).
/// 3. Producer calls `commit_lease(lease, n)` (or `cancel_lease(lease)` to discard).
/// 4. Consumer/storage task calls `drain_one()` / `drain_all()` to write committed buffers sequentially
///    into the target VFS `file_handle`, then `flush_and_sync()` for a durability barrier.
///
/// Zero heap allocation, zero external repository dependencies, explicit buffer lifetimes.
template <typename VfsType, std::size_t MaxLeases = 8U, std::size_t BufferBytes = 512U>
class sequential_stream_writer
{
    static_assert(MaxLeases >= 1U, "sequential_stream_writer requires at least 1 lease");
    static_assert(BufferBytes >= 64U, "BufferBytes must be >= 64");

public:
    explicit sequential_stream_writer(VfsType& vfs,
                                      file_handle fh,
                                      core::mutex_interface* queue_mtx = nullptr,
                                      core::condvar_interface* queue_cv = nullptr) noexcept
        : m_vfs(vfs)
        , m_fh(fh)
        , m_mtx(queue_mtx)
        , m_cv(queue_cv)
    {
        m_stats.capacity_leases = MaxLeases;
    }

    sequential_stream_writer(const sequential_stream_writer&) = delete;
    sequential_stream_writer& operator=(const sequential_stream_writer&) = delete;

    /// Acquire a free buffer lease for zero-copy filling.
    /// Returns `core::error::queue_full` immediately when all caller-owned buffers are occupied.
    [[nodiscard]] core::result<stream_buffer_lease> acquire_lease() noexcept
    {
        const core::scoped_lock g(m_mtx);
        if (m_closed)
        {
            return core::error::cancelled;
        }
        for (uint16_t i = 0; i < MaxLeases; ++i)
        {
            if (m_slots[i].state == lease_state::free)
            {
                m_slots[i].state = lease_state::leased;
                m_slots[i].used_bytes = 0U;
                ++m_stats.leases_acquired;
                return stream_buffer_lease{
                    .slot = i,
                    .generation = m_slots[i].generation,
                    .buffer = std::span<uint8_t>(m_slots[i].data.data(), BufferBytes),
                };
            }
        }
        ++m_stats.backpressure_rejects;
        return core::error::queue_full;
    }

    /// Commit a filled buffer lease into the bounded FIFO write queue.
    [[nodiscard]] core::error commit_lease(stream_buffer_lease& lease,
                                           std::size_t used_bytes) noexcept
    {
        if (used_bytes > BufferBytes)
        {
            return core::error::invalid_argument;
        }
        const core::scoped_lock g(m_mtx);
        if (lease.slot >= MaxLeases || m_slots[lease.slot].state != lease_state::leased ||
            m_slots[lease.slot].generation != lease.generation)
        {
            return core::error::invalid_argument;
        }
        if (m_closed)
        {
            release_slot_locked(lease.slot);
            lease = stream_buffer_lease{};
            return core::error::cancelled;
        }
        if (used_bytes == 0U)
        {
            release_slot_locked(lease.slot);
            lease = stream_buffer_lease{};
            return core::error::ok;
        }
        if (m_q_count >= MaxLeases)
        {
            return core::error::queue_full;
        }
        m_slots[lease.slot].state = lease_state::queued;
        m_slots[lease.slot].used_bytes = used_bytes;
        m_queue[m_q_tail] = lease.slot;
        m_q_tail = (m_q_tail + 1U) % MaxLeases;
        ++m_q_count;
        ++m_stats.leases_committed;
        lease = stream_buffer_lease{};
        if (m_cv != nullptr)
        {
            m_cv->notify_all();
        }
        return core::error::ok;
    }

    /// Return an uncommitted lease cleanly to the free pool without writing.
    [[nodiscard]] core::error cancel_lease(stream_buffer_lease& lease) noexcept
    {
        const core::scoped_lock g(m_mtx);
        if (lease.slot >= MaxLeases || m_slots[lease.slot].state != lease_state::leased ||
            m_slots[lease.slot].generation != lease.generation)
        {
            return core::error::invalid_argument;
        }
        release_slot_locked(lease.slot);
        ++m_stats.leases_cancelled;
        lease = stream_buffer_lease{};
        if (m_cv != nullptr)
        {
            m_cv->notify_all();
        }
        return core::error::ok;
    }

    /// Drain at most one queued lease to the VFS without holding `m_mtx` across I/O.
    /// On `cache_full` or partial write, preserves the unwritten remainder at the head of the
    /// queue rather than silently discarding committed stream data.
    /// Returns `true` if a lease made progress, `false` if the queue was empty.
    [[nodiscard]] core::result<bool> drain_one() noexcept
    {
        uint16_t slot_idx = UINT16_MAX;
        std::size_t offset = 0U;
        std::size_t rem = 0U;
        {
            const core::scoped_lock g(m_mtx);
            if (m_q_count == 0U || m_writing_count > 0U)
            {
                return false;
            }
            slot_idx = m_queue[m_q_head];
            m_q_head = (m_q_head + 1U) % MaxLeases;
            --m_q_count;
            m_slots[slot_idx].state = lease_state::writing;
            ++m_writing_count;
            offset = m_slots[slot_idx].written_offset;
            rem = m_slots[slot_idx].used_bytes - offset;
        }

        const auto wres = m_vfs.write(
            m_fh, std::span<const uint8_t>(m_slots[slot_idx].data.data() + offset, rem));

        {
            const core::scoped_lock g(m_mtx);
            if (m_writing_count > 0U)
            {
                --m_writing_count;
            }
            if (!wres.has_value())
            {
                if (wres.err() == core::error::cache_full || wres.err() == core::error::busy)
                {
                    // Re-queue at head so committed stream data is NEVER dropped on backpressure!
                    m_q_head = (m_q_head + MaxLeases - 1U) % MaxLeases;
                    m_queue[m_q_head] = slot_idx;
                    ++m_q_count;
                    m_slots[slot_idx].state = lease_state::queued;
                    if (m_cv != nullptr)
                    {
                        m_cv->notify_all();
                    }
                    return wres.err();
                }
                ++m_stats.write_errors;
                release_slot_locked(slot_idx);
                if (m_cv != nullptr)
                {
                    m_cv->notify_all();
                }
                return wres.err();
            }
            m_stats.bytes_written += wres.value();
            if (wres.value() < rem)
            {
                // Partial write: preserve unwritten tail at head of queue.
                m_slots[slot_idx].written_offset = offset + wres.value();
                m_q_head = (m_q_head + MaxLeases - 1U) % MaxLeases;
                m_queue[m_q_head] = slot_idx;
                ++m_q_count;
                m_slots[slot_idx].state = lease_state::queued;
                if (m_cv != nullptr)
                {
                    m_cv->notify_all();
                }
                return true;
            }
            ++m_stats.leases_written;
            release_slot_locked(slot_idx);
            if (m_cv != nullptr)
            {
                m_cv->notify_all();
            }
        }
        return true;
    }

    /// Drain all currently queued leases sequentially to the VFS.
    [[nodiscard]] core::error drain_all() noexcept
    {
        for (;;)
        {
            auto r = drain_one();
            if (!r.has_value())
            {
                return r.err();
            }
            if (!r.value())
            {
                return core::error::ok;
            }
        }
    }

    /// Drain all queued leases, wait for any active in-flight write, AND execute `vfs.sync(fh)`.
    [[nodiscard]] core::error flush_and_sync() noexcept
    {
        for (;;)
        {
            const core::error derr = drain_all();
            if (derr != core::error::ok)
            {
                return derr;
            }
            const core::scoped_lock g(m_mtx);
            if (m_q_count == 0U && m_writing_count == 0U)
            {
                break;
            }
            if (m_cv != nullptr && m_mtx != nullptr)
            {
                m_cv->wait(*m_mtx);
            }
            else if (m_mtx != nullptr)
            {
                m_mtx->unlock();
                m_mtx->yield();
                m_mtx->lock();
            }
            else
            {
                return core::error::busy;
            }
        }
        return m_vfs.sync(m_fh);
    }

    /// Cancel all queued (not-yet-written) leases and prevent new acquisitions.
    void cancel_all() noexcept
    {
        const core::scoped_lock g(m_mtx);
        m_closed = true;
        while (m_q_count > 0U)
        {
            const uint16_t slot_idx = m_queue[m_q_head];
            m_q_head = (m_q_head + 1U) % MaxLeases;
            --m_q_count;
            release_slot_locked(slot_idx);
            ++m_stats.leases_cancelled;
        }
        if (m_cv != nullptr)
        {
            m_cv->notify_all();
        }
    }

    [[nodiscard]] stream_writer_stats stats() const noexcept
    {
        const core::scoped_lock g(m_mtx);
        stream_writer_stats s = m_stats;
        s.queued_leases = m_q_count;
        std::size_t used = 0U;
        for (const auto& sl : m_slots)
        {
            if (sl.state != lease_state::free)
            {
                ++used;
            }
        }
        s.in_use_leases = used;
        return s;
    }

private:
    enum class lease_state : uint8_t
    {
        free = 0U,
        leased = 1U,
        queued = 2U,
        writing = 3U,
    };

    struct lease_slot
    {
        lease_state state{lease_state::free};
        uint16_t generation{1U};
        std::size_t used_bytes{0U};
        std::size_t written_offset{0U};
        std::array<uint8_t, BufferBytes> data{};
    };

    void release_slot_locked(uint16_t idx) noexcept
    {
        m_slots[idx].state = lease_state::free;
        m_slots[idx].used_bytes = 0U;
        m_slots[idx].written_offset = 0U;
        ++m_slots[idx].generation;
    }

    VfsType& m_vfs;
    file_handle m_fh{};
    mutable core::mutex_interface* m_mtx{nullptr};
    core::condvar_interface* m_cv{nullptr};
    bool m_closed{false};
    std::array<lease_slot, MaxLeases> m_slots{};
    std::array<uint16_t, MaxLeases> m_queue{};
    std::size_t m_q_head{0U};
    std::size_t m_q_tail{0U};
    std::size_t m_q_count{0U};
    std::size_t m_writing_count{0U};
    stream_writer_stats m_stats{};
};

} // namespace atlas::vfs
