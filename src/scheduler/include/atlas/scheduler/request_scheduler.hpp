// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file request_scheduler.hpp
/// @brief Optional bounded async storage request scheduler with priority, anti-starvation aging, deadlines, and safe cancellation.

#pragma once

#include "atlas/core/error.hpp"
#include "atlas/core/result.hpp"
#include "atlas/core/sync.hpp"
#include "atlas/core/time.hpp"
#include "atlas/observability/metrics.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace atlas::scheduler
{

/// Request priority levels (higher value = higher priority).
enum class priority : uint8_t
{
    background = 0U,
    normal = 1U,
    high = 2U,
    critical = 3U,
};

/// Asynchronous request operation type.
enum class op_kind : uint8_t
{
    read = 0U,
    write = 1U,
    sync = 2U,
};

/// Request lifecycle state.
enum class request_state : uint8_t
{
    free = 0U,
    queued = 1U,
    in_flight = 2U,
    completed = 3U,
    cancelled = 4U,
    timed_out = 5U,
};

/// Opaque generational request identifier.
struct request_id
{
    uint16_t slot{UINT16_MAX};
    uint16_t generation{0U};

    [[nodiscard]] constexpr bool valid() const noexcept
    {
        return slot != UINT16_MAX;
    }
};

/// Completion status returned once a request finishes.
struct completion_result
{
    request_state state{request_state::free};
    core::error err{core::error::ok};
    std::size_t bytes_transferred{0U};
};

/// Completion callback signature (invoked from the pump/worker context, never under scheduler lock).
using completion_callback = void (*)(void* user_ctx, request_id id, completion_result res) noexcept;

/// Optional bounded asynchronous request scheduler executing VFS operations via cooperative `step_one()`
/// or an OS-adapter worker thread.
///
/// Honest concurrency & buffer-ownership contract:
/// - Executing a blocking filesystem backend via `step_one()` on a worker thread offloads callers
///   from waiting, but does NOT make a blocking filesystem internally non-blocking.
/// - For safe caller timeouts/cancellation without use-after-free, writes <= BounceBytes are copied
///   into scheduler-owned bounce storage; caller-supplied zero-copy read buffers must remain valid
///   until `poll()` returns a terminal state or `cancel()` succeeds before dispatch.
template <typename VfsType, std::size_t MaxRequests = 16U, std::size_t BounceBytes = 512U>
class request_scheduler
{
public:
    request_scheduler(VfsType& vfs,
                      core::mutex_interface* queue_mtx = nullptr,
                      const core::monotonic_clock* clk = nullptr,
                      observability::storage_metrics* metrics = nullptr,
                      uint64_t aging_threshold_us = 50000U) noexcept
        : m_vfs(vfs)
        , m_mtx(queue_mtx)
        , m_clk(clk)
        , m_metrics(metrics)
        , m_aging_threshold_us(aging_threshold_us)
    {
    }

    [[nodiscard]] core::result<request_id> submit_read(vfs::file_handle fh,
                                                       std::span<uint8_t> out_buf,
                                                       priority prio = priority::normal,
                                                       uint64_t deadline_us = 0U,
                                                       completion_callback cb = nullptr,
                                                       void* user_ctx = nullptr) noexcept
    {
        return submit_common(op_kind::read, fh, out_buf, {}, prio, deadline_us, cb, user_ctx);
    }

    [[nodiscard]] core::result<request_id> submit_write(vfs::file_handle fh,
                                                        std::span<const uint8_t> data,
                                                        priority prio = priority::normal,
                                                        uint64_t deadline_us = 0U,
                                                        completion_callback cb = nullptr,
                                                        void* user_ctx = nullptr) noexcept
    {
        return submit_common(op_kind::write, fh, {}, data, prio, deadline_us, cb, user_ctx);
    }

    [[nodiscard]] core::result<request_id> submit_sync(vfs::file_handle fh,
                                                       priority prio = priority::high,
                                                       uint64_t deadline_us = 0U,
                                                       completion_callback cb = nullptr,
                                                       void* user_ctx = nullptr) noexcept
    {
        return submit_common(op_kind::sync, fh, {}, {}, prio, deadline_us, cb, user_ctx);
    }

    /// Cancel a queued request immediately, or flag an in-flight request as cancel-requested.
    /// Returns `ok` if cancelled before dispatch, `busy` if already in-flight (still running on worker).
    [[nodiscard]] core::error cancel(request_id id) noexcept
    {
        completion_callback cb = nullptr;
        void* ctx = nullptr;
        {
            const core::scoped_lock guard(m_mtx);
            if (!valid_id_locked(id))
            {
                return core::error::invalid_argument;
            }
            req_slot& s = m_slots[id.slot];
            if (s.state == request_state::queued)
            {
                s.state = request_state::cancelled;
                s.result = completion_result{.state = request_state::cancelled,
                                             .err = core::error::cancelled,
                                             .bytes_transferred = 0U};
                decrement_pending_locked(s.byte_len);
                cb = s.cb;
                ctx = s.user_ctx;
                if (m_metrics != nullptr)
                {
                    m_metrics->cancellations.fetch_add(1U, std::memory_order_relaxed);
                }
            }
            else if (s.state == request_state::in_flight)
            {
                s.cancel_requested = true;
                return core::error::busy;
            }
            else
            {
                return core::error::invalid_argument;
            }
        }
        if (cb != nullptr)
        {
            cb(ctx, id,
               completion_result{.state = request_state::cancelled,
                                 .err = core::error::cancelled,
                                 .bytes_transferred = 0U});
        }
        return core::error::ok;
    }

    /// Poll request state; if terminal and `consume == true`, releases the slot back to the pool.
    [[nodiscard]] core::result<completion_result> poll(request_id id,
                                                       bool consume = true) noexcept
    {
        const core::scoped_lock guard(m_mtx);
        if (!valid_id_locked(id))
        {
            return core::error::invalid_argument;
        }
        req_slot& s = m_slots[id.slot];
        const completion_result res = s.result;
        const bool terminal = (s.state == request_state::completed ||
                               s.state == request_state::cancelled ||
                               s.state == request_state::timed_out);
        if (terminal && consume)
        {
            s.state = request_state::free;
            ++s.generation;
        }
        return res;
    }

    /// Execute one highest-priority (with anti-starvation aging) queued request.
    /// Returns `true` if a request was processed, `false` if the queue was empty.
    [[nodiscard]] bool step_one() noexcept
    {
        std::size_t chosen = MaxRequests;
        request_id id{};
        op_kind kind = op_kind::read;
        vfs::file_handle fh{};
        std::span<uint8_t> read_dst{};
        std::span<const uint8_t> write_src{};
        bool expired = false;
        completion_callback cb = nullptr;
        void* user_ctx = nullptr;
        std::size_t byte_len = 0U;

        const uint64_t now = (m_clk != nullptr) ? m_clk->now_us() : 0U;

        {
            const core::scoped_lock guard(m_mtx);
            int best_score = -1;
            uint64_t best_seq = UINT64_MAX;

            auto compute_score = [&](const req_slot& slot) noexcept -> int {
                int sc = static_cast<int>(slot.prio);
                if (m_clk != nullptr && m_aging_threshold_us > 0U && now > slot.submit_us &&
                    (now - slot.submit_us) >= m_aging_threshold_us)
                {
                    sc += 2;
                }
                return sc;
            };

            auto same_handle = [](vfs::file_handle a, vfs::file_handle b) noexcept -> bool {
                return a.slot == b.slot && a.generation == b.generation;
            };

            for (std::size_t i = 0; i < MaxRequests; ++i)
            {
                const req_slot& s = m_slots[i];
                if (s.state != request_state::queued)
                {
                    continue;
                }
                // Enforce strict per-handle dependency ordering (write->write, write->read,
                // read->write, write->sync, etc.): a request cannot overtake any older queued
                // or in-flight request targeting the same file_handle.
                bool blocked_by_older = false;
                int inherited_score = compute_score(s);
                for (std::size_t j = 0; j < MaxRequests; ++j)
                {
                    if (j == i)
                    {
                        continue;
                    }
                    const req_slot& other = m_slots[j];
                    if ((other.state != request_state::queued &&
                         other.state != request_state::in_flight) ||
                        !same_handle(other.fh, s.fh))
                    {
                        continue;
                    }
                    if (other.seq < s.seq)
                    {
                        blocked_by_older = true;
                        break;
                    }
                    // Priority inheritance: boost the head of a handle's dependency chain
                    // to the highest effective priority waiting behind it.
                    if (other.state == request_state::queued)
                    {
                        const int dep_score = compute_score(other);
                        if (dep_score > inherited_score)
                        {
                            inherited_score = dep_score;
                        }
                    }
                }
                if (blocked_by_older)
                {
                    continue;
                }
                if (inherited_score > best_score ||
                    (inherited_score == best_score && s.seq < best_seq))
                {
                    best_score = inherited_score;
                    best_seq = s.seq;
                    chosen = i;
                }
            }

            if (chosen >= MaxRequests)
            {
                return false;
            }

            req_slot& s = m_slots[chosen];
            id = request_id{.slot = static_cast<uint16_t>(chosen), .generation = s.generation};
            kind = s.kind;
            fh = s.fh;
            cb = s.cb;
            user_ctx = s.user_ctx;
            byte_len = s.byte_len;

            if (s.deadline_us > 0U && m_clk != nullptr && now > s.deadline_us)
            {
                expired = true;
                s.state = request_state::timed_out;
                s.result = completion_result{.state = request_state::timed_out,
                                             .err = core::error::timeout,
                                             .bytes_transferred = 0U};
                decrement_pending_locked(byte_len);
                if (m_metrics != nullptr)
                {
                    m_metrics->timeouts.fetch_add(1U, std::memory_order_relaxed);
                }
            }
            else
            {
                s.state = request_state::in_flight;
                s.result.state = request_state::in_flight;
                read_dst = s.read_dst;
                write_src = s.uses_bounce
                                ? std::span<const uint8_t>(s.bounce.data(), s.byte_len)
                                : s.write_src;
            }
        }

        if (expired)
        {
            if (cb != nullptr)
            {
                cb(user_ctx, id,
                   completion_result{.state = request_state::timed_out,
                                     .err = core::error::timeout,
                                     .bytes_transferred = 0U});
            }
            return true;
        }

        // Execute VFS operation outside scheduler lock
        completion_result done{.state = request_state::completed,
                               .err = core::error::ok,
                               .bytes_transferred = 0U};
        {
            const observability::scoped_latency stimer(
                m_clk, m_metrics, observability::layer_id::scheduler);
            if (kind == op_kind::read)
            {
                auto r = m_vfs.read(fh, read_dst);
                if (r.has_value())
                {
                    done.bytes_transferred = r.value();
                }
                else
                {
                    done.err = r.err();
                }
            }
            else if (kind == op_kind::write)
            {
                auto w = m_vfs.write(fh, write_src);
                if (w.has_value())
                {
                    done.bytes_transferred = w.value();
                }
                else
                {
                    done.err = w.err();
                }
            }
            else
            {
                done.err = m_vfs.sync(fh);
            }
        }

        {
            const core::scoped_lock guard(m_mtx);
            req_slot& s = m_slots[chosen];
            s.state = request_state::completed;
            s.result = done;
            decrement_pending_locked(byte_len);
        }

        if (cb != nullptr)
        {
            cb(user_ctx, id, done);
        }
        return true;
    }

    [[nodiscard]] std::size_t pending_count() const noexcept
    {
        const core::scoped_lock guard(m_mtx);
        return m_pending_count;
    }

private:
    struct req_slot
    {
        request_state state{request_state::free};
        uint16_t generation{1U};
        uint64_t seq{0U};
        uint64_t submit_us{0U};
        uint64_t deadline_us{0U};
        priority prio{priority::normal};
        op_kind kind{op_kind::read};
        vfs::file_handle fh{};
        std::span<uint8_t> read_dst{};
        std::span<const uint8_t> write_src{};
        std::size_t byte_len{0U};
        bool uses_bounce{false};
        bool cancel_requested{false};
        std::array<uint8_t, BounceBytes> bounce{};
        completion_callback cb{nullptr};
        void* user_ctx{nullptr};
        completion_result result{};
    };

    [[nodiscard]] bool valid_id_locked(request_id id) const noexcept
    {
        return id.slot < MaxRequests && m_slots[id.slot].state != request_state::free &&
               m_slots[id.slot].generation == id.generation;
    }

    void decrement_pending_locked(std::size_t bytes) noexcept
    {
        if (m_pending_count > 0U)
        {
            --m_pending_count;
        }
        if (m_pending_bytes >= bytes)
        {
            m_pending_bytes -= bytes;
        }
        if (m_metrics != nullptr)
        {
            m_metrics->queue_pending_requests.store(m_pending_count, std::memory_order_relaxed);
            m_metrics->queue_pending_bytes.store(m_pending_bytes, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] core::result<request_id> submit_common(op_kind kind,
                                                         vfs::file_handle fh,
                                                         std::span<uint8_t> read_dst,
                                                         std::span<const uint8_t> write_src,
                                                         priority prio,
                                                         uint64_t deadline_us,
                                                         completion_callback cb,
                                                         void* user_ctx) noexcept
    {
        const core::scoped_lock guard(m_mtx);
        uint16_t slot_idx = UINT16_MAX;
        for (uint16_t i = 0; i < MaxRequests; ++i)
        {
            if (m_slots[i].state == request_state::free)
            {
                slot_idx = i;
                break;
            }
        }
        if (slot_idx == UINT16_MAX)
        {
            if (m_metrics != nullptr)
            {
                m_metrics->queue_rejects.fetch_add(1U, std::memory_order_relaxed);
            }
            return core::error::queue_full;
        }

        req_slot& s = m_slots[slot_idx];
        s.state = request_state::queued;
        s.seq = ++m_seq;
        s.submit_us = (m_clk != nullptr) ? m_clk->now_us() : 0U;
        s.deadline_us = deadline_us;
        s.prio = prio;
        s.kind = kind;
        s.fh = fh;
        s.read_dst = read_dst;
        s.write_src = write_src;
        s.cancel_requested = false;
        s.cb = cb;
        s.user_ctx = user_ctx;
        s.result = completion_result{.state = request_state::queued,
                                     .err = core::error::ok,
                                     .bytes_transferred = 0U};

        if (kind == op_kind::write)
        {
            s.byte_len = write_src.size();
            if (write_src.size() <= BounceBytes)
            {
                if (!write_src.empty())
                {
                    std::memcpy(s.bounce.data(), write_src.data(), write_src.size());
                }
                s.uses_bounce = true;
            }
            else
            {
                s.uses_bounce = false;
            }
        }
        else if (kind == op_kind::read)
        {
            s.byte_len = read_dst.size();
            s.uses_bounce = false;
        }
        else
        {
            s.byte_len = 0U;
            s.uses_bounce = false;
        }

        ++m_pending_count;
        m_pending_bytes += s.byte_len;
        if (m_metrics != nullptr)
        {
            m_metrics->queue_pending_requests.store(m_pending_count, std::memory_order_relaxed);
            m_metrics->queue_pending_bytes.store(m_pending_bytes, std::memory_order_relaxed);
            m_metrics->update_high_water(m_metrics->queue_high_water, m_pending_count);
        }

        return request_id{.slot = slot_idx, .generation = s.generation};
    }

    VfsType& m_vfs;
    mutable core::mutex_interface* m_mtx{nullptr};
    const core::monotonic_clock* m_clk{nullptr};
    observability::storage_metrics* m_metrics{nullptr};
    uint64_t m_aging_threshold_us{50000U};
    std::array<req_slot, MaxRequests> m_slots{};
    uint64_t m_seq{0U};
    std::size_t m_pending_count{0U};
    std::size_t m_pending_bytes{0U};
};

} // namespace atlas::scheduler
