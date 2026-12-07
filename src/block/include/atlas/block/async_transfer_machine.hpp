// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file async_transfer_machine.hpp
/// @brief Stackless, zero-allocation resumable bare-metal state machine for multi-chunk async block I/O.

#pragma once

#include "atlas/block/async_block_device.hpp"
#include "atlas/core/async_op.hpp"
#include "atlas/core/error.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

namespace atlas::block
{

/// Stackless, zero-allocation resumable state machine for multi-chunk bare-metal async block
/// transfers (read, write, and write+durable-sync).
///
/// Designed for single-threaded bare-metal superloops with zero RTOS and zero heap:
/// - Caller starts an operation with `start_read()` or `start_write(..., sync_after)`.
/// - On every superloop iteration, caller invokes `poll()`.
/// - `poll()` NEVER blocks or spins: when a DMA chunk or flush is in flight, it returns
///   `async_status::pending` immediately so unrelated tasks, sensors, and other storage state
///   machines continue executing on the same core.
/// - `request_cancel()` cancels cleanly at the earliest safe boundary (immediately if hardware
///   accepts `cancel(token)`, or between chunks if the active DMA burst cannot be aborted).
class async_block_transfer
{
public:
    async_block_transfer() noexcept = default;

    [[nodiscard]] core::error start_read(async_block_device& dev,
                                         uint64_t lba,
                                         uint32_t sector_count,
                                         std::span<uint8_t> out) noexcept
    {
        if (m_state != state::idle)
        {
            return core::error::busy;
        }
        const block_device_info bi = dev.info();
        if (bi.sector_size == 0U ||
            static_cast<uint64_t>(sector_count) * bi.sector_size > out.size())
        {
            return core::error::invalid_argument;
        }
        if (lba > bi.sector_count || static_cast<uint64_t>(sector_count) > bi.sector_count - lba)
        {
            return core::error::out_of_range;
        }
        m_dev = &dev;
        m_is_write = false;
        m_sync_after = false;
        m_lba = lba;
        m_remaining_sectors = sector_count;
        m_sector_size = bi.sector_size;
        m_max_chunk = (bi.max_transfer_sectors > 0U) ? bi.max_transfer_sectors : sector_count;
        m_read_buf = out;
        m_write_buf = {};
        m_byte_offset = 0U;
        m_cur_chunk_sectors = 0U;
        m_token = async_io_token{};
        m_cancel_requested = false;
        m_state = (sector_count == 0U) ? state::done_ok : state::submit_chunk;
        return core::error::ok;
    }

    [[nodiscard]] core::error start_write(async_block_device& dev,
                                          uint64_t lba,
                                          uint32_t sector_count,
                                          std::span<const uint8_t> data,
                                          bool durable_sync = false) noexcept
    {
        if (m_state != state::idle)
        {
            return core::error::busy;
        }
        const block_device_info bi = dev.info();
        if (bi.read_only)
        {
            return core::error::read_only;
        }
        if (bi.sector_size == 0U ||
            static_cast<uint64_t>(sector_count) * bi.sector_size > data.size())
        {
            return core::error::invalid_argument;
        }
        if (lba > bi.sector_count || static_cast<uint64_t>(sector_count) > bi.sector_count - lba)
        {
            return core::error::out_of_range;
        }
        m_dev = &dev;
        m_is_write = true;
        m_sync_after = durable_sync;
        m_lba = lba;
        m_remaining_sectors = sector_count;
        m_sector_size = bi.sector_size;
        m_max_chunk = (bi.max_transfer_sectors > 0U) ? bi.max_transfer_sectors : sector_count;
        m_read_buf = {};
        m_write_buf = data;
        m_byte_offset = 0U;
        m_cur_chunk_sectors = 0U;
        m_token = async_io_token{};
        m_cancel_requested = false;
        if (sector_count == 0U)
        {
            m_state = durable_sync ? state::submit_sync : state::done_ok;
        }
        else
        {
            m_state = state::submit_chunk;
        }
        return core::error::ok;
    }

    /// Request cancellation of the active transfer.
    /// If the transfer can be cancelled immediately without leaving DMA pointing at caller RAM,
    /// transitions immediately to `cancelled` and returns `core::error::ok`.
    /// Otherwise marks cancellation pending (returns `core::error::busy`); caller keeps calling
    /// `poll()` until `poll().is_done()` returns true (at the end of the active DMA burst).
    [[nodiscard]] core::error request_cancel() noexcept
    {
        if (m_state == state::idle || m_state == state::done_ok)
        {
            return core::error::invalid_argument;
        }
        m_cancel_requested = true;
        if (m_state == state::submit_chunk || m_state == state::submit_sync)
        {
            m_state = state::idle;
            return core::error::ok;
        }
        if (m_dev != nullptr && m_token.valid())
        {
            if (m_dev->cancel(m_token) == core::error::ok)
            {
                m_token = async_io_token{};
                m_state = state::idle;
                return core::error::ok;
            }
        }
        return core::error::busy;
    }

    /// Advance the state machine by one non-blocking step. Never blocks or spins.
    [[nodiscard]] core::async_result poll() noexcept
    {
        switch (m_state)
        {
            case state::idle:
                return core::async_result{core::async_status::idle, core::error::ok, 0U};

            case state::done_ok:
            {
                const std::size_t done_bytes = m_byte_offset;
                m_state = state::idle;
                return core::async_result{core::async_status::completed, core::error::ok,
                                          done_bytes};
            }

            case state::submit_chunk:
            {
                if (m_cancel_requested)
                {
                    m_state = state::idle;
                    return core::async_result{core::async_status::cancelled, core::error::cancelled,
                                              m_byte_offset};
                }
                if (!m_dev->is_present())
                {
                    m_state = state::idle;
                    return core::async_result{core::async_status::failed,
                                              core::error::device_removed, m_byte_offset};
                }
                const uint32_t chunk = std::min(m_remaining_sectors, m_max_chunk);
                const std::size_t chunk_bytes =
                    static_cast<std::size_t>(chunk) * static_cast<std::size_t>(m_sector_size);
                core::error serr = core::error::ok;
                if (m_is_write)
                {
                    serr = m_dev->submit_write(m_lba, chunk,
                                               m_write_buf.subspan(m_byte_offset, chunk_bytes),
                                               m_token);
                }
                else
                {
                    serr = m_dev->submit_read(m_lba, chunk,
                                              m_read_buf.subspan(m_byte_offset, chunk_bytes),
                                              m_token);
                }
                if (serr == core::error::busy || serr == core::error::queue_full)
                {
                    // Hardware queue temporarily full — yield back to bare-metal superloop!
                    return core::async_result{core::async_status::pending, core::error::ok,
                                              m_byte_offset};
                }
                if (serr != core::error::ok)
                {
                    m_state = state::idle;
                    return core::async_result{core::async_status::failed, serr, m_byte_offset};
                }
                m_cur_chunk_sectors = chunk;
                m_state = state::wait_chunk;
                return core::async_result{core::async_status::pending, core::error::ok,
                                          m_byte_offset};
            }

            case state::wait_chunk:
            {
                const core::async_result r = m_dev->poll(m_token);
                if (r.status == core::async_status::pending)
                {
                    return core::async_result{core::async_status::pending, core::error::ok,
                                              m_byte_offset};
                }
                m_token = async_io_token{};
                if (r.status == core::async_status::failed)
                {
                    m_state = state::idle;
                    return core::async_result{core::async_status::failed, r.err, m_byte_offset};
                }
                if (r.status == core::async_status::cancelled)
                {
                    m_state = state::idle;
                    return core::async_result{core::async_status::cancelled, core::error::cancelled,
                                              m_byte_offset};
                }
                // Chunk completed! Advance offsets.
                m_lba += m_cur_chunk_sectors;
                m_remaining_sectors -= m_cur_chunk_sectors;
                m_byte_offset += static_cast<std::size_t>(m_cur_chunk_sectors) *
                                 static_cast<std::size_t>(m_sector_size);
                if (m_cancel_requested)
                {
                    m_state = state::idle;
                    return core::async_result{core::async_status::cancelled, core::error::cancelled,
                                              m_byte_offset};
                }
                if (m_remaining_sectors > 0U)
                {
                    m_state = state::submit_chunk;
                    return core::async_result{core::async_status::pending, core::error::ok,
                                              m_byte_offset};
                }
                if (m_is_write && m_sync_after)
                {
                    m_state = state::submit_sync;
                    return core::async_result{core::async_status::pending, core::error::ok,
                                              m_byte_offset};
                }
                const std::size_t total = m_byte_offset;
                m_state = state::idle;
                return core::async_result{core::async_status::completed, core::error::ok, total};
            }

            case state::submit_sync:
            {
                if (m_cancel_requested)
                {
                    m_state = state::idle;
                    return core::async_result{core::async_status::cancelled, core::error::cancelled,
                                              m_byte_offset};
                }
                const core::error serr = m_dev->submit_sync(m_token);
                if (serr == core::error::busy || serr == core::error::queue_full)
                {
                    return core::async_result{core::async_status::pending, core::error::ok,
                                              m_byte_offset};
                }
                if (serr != core::error::ok)
                {
                    m_state = state::idle;
                    return core::async_result{core::async_status::failed, serr, m_byte_offset};
                }
                m_state = state::wait_sync;
                return core::async_result{core::async_status::pending, core::error::ok,
                                          m_byte_offset};
            }

            case state::wait_sync:
            {
                const core::async_result r = m_dev->poll(m_token);
                if (r.status == core::async_status::pending)
                {
                    return core::async_result{core::async_status::pending, core::error::ok,
                                              m_byte_offset};
                }
                m_token = async_io_token{};
                const std::size_t total = m_byte_offset;
                m_state = state::idle;
                if (r.status != core::async_status::completed)
                {
                    return core::async_result{r.status, r.err, total};
                }
                return core::async_result{core::async_status::completed, core::error::ok, total};
            }
        }
        m_state = state::idle;
        return core::async_result{core::async_status::failed, core::error::internal_error,
                                  m_byte_offset};
    }

    [[nodiscard]] bool is_active() const noexcept
    {
        return m_state != state::idle;
    }

private:
    enum class state : uint8_t
    {
        idle = 0U,
        submit_chunk = 1U,
        wait_chunk = 2U,
        submit_sync = 3U,
        wait_sync = 4U,
        done_ok = 5U,
    };

    async_block_device* m_dev{nullptr};
    bool m_is_write{false};
    bool m_sync_after{false};
    bool m_cancel_requested{false};
    uint64_t m_lba{0U};
    uint32_t m_remaining_sectors{0U};
    uint32_t m_sector_size{512U};
    uint32_t m_max_chunk{1U};
    uint32_t m_cur_chunk_sectors{0U};
    std::span<uint8_t> m_read_buf{};
    std::span<const uint8_t> m_write_buf{};
    std::size_t m_byte_offset{0U};
    async_io_token m_token{};
    state m_state{state::idle};
};

} // namespace atlas::block
