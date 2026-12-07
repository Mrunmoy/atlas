// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file async_file_io.hpp
/// @brief Stackless, zero-allocation resumable bare-metal async extent-file and DAQ recorder.

#pragma once

#include "atlas/block/async_block_device.hpp"
#include "atlas/block/async_transfer_machine.hpp"
#include "atlas/core/async_op.hpp"
#include "atlas/core/error.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace atlas::vfs
{

/// Contiguous physical block extent belonging to an extent-mapped file.
struct block_extent
{
    uint64_t start_lba{0U};
    uint32_t sector_count{0U};
};

/// Stackless, zero-allocation resumable bare-metal asynchronous file I/O state machine.
///
/// Operates over an `atlas::block::async_block_device` and a caller-owned extent map
/// (`std::span<const block_extent>`), delegating per-extent DMA chunking and durable sync to
/// `atlas::block::async_block_transfer`.
///
/// Guarantees:
/// - Zero dynamic memory allocation, zero exceptions, zero RTTI, zero OS threads/mutexes.
/// - `poll()` NEVER blocks or spins; it yields `async_status::pending` immediately while DMA
///   bursts or device syncs are in flight, and walks across multiple non-contiguous extents.
/// - Caller retains ownership of extent map and I/O buffers until `poll().is_done()` returns true
///   or `request_cancel()` returns `core::error::ok`.
class async_extent_file
{
public:
    async_extent_file() noexcept = default;

    async_extent_file(block::async_block_device& dev,
                      std::span<const block_extent> extents) noexcept
    {
        m_attach_err = attach(dev, extents);
    }

    /// Bind this state machine to an async block device and caller-owned extent table.
    [[nodiscard]] core::error attach(block::async_block_device& dev,
                                     std::span<const block_extent> extents) noexcept
    {
        if (m_state != state::idle)
        {
            return core::error::busy;
        }
        const block::block_device_info bi = dev.info();
        if (bi.sector_size == 0U)
        {
            m_dev = nullptr;
            m_extents = {};
            m_total_sectors = 0U;
            m_sector_size = 0U;
            m_attach_err = core::error::invalid_argument;
            return m_attach_err;
        }

        uint64_t total_sec = 0U;
        for (const block_extent& ext : extents)
        {
            if (ext.start_lba > bi.sector_count ||
                static_cast<uint64_t>(ext.sector_count) > bi.sector_count - ext.start_lba)
            {
                m_dev = nullptr;
                m_extents = {};
                m_total_sectors = 0U;
                m_sector_size = 0U;
                m_attach_err = core::error::out_of_range;
                return m_attach_err;
            }
            if (total_sec > UINT64_MAX - static_cast<uint64_t>(ext.sector_count))
            {
                m_dev = nullptr;
                m_extents = {};
                m_total_sectors = 0U;
                m_sector_size = 0U;
                m_attach_err = core::error::out_of_range;
                return m_attach_err;
            }
            total_sec += static_cast<uint64_t>(ext.sector_count);
        }

        m_dev = &dev;
        m_extents = extents;
        m_sector_size = bi.sector_size;
        m_total_sectors = total_sec;
        m_attach_err = core::error::ok;
        return core::error::ok;
    }

    /// Start a resumable asynchronous read at sector-aligned `offset_bytes` into `out_buf`.
    [[nodiscard]] core::error start_read(uint64_t offset_bytes,
                                         std::span<uint8_t> out_buf) noexcept
    {
        if (m_state != state::idle)
        {
            return core::error::busy;
        }
        if (m_attach_err != core::error::ok)
        {
            return m_attach_err;
        }
        if (m_dev == nullptr || m_sector_size == 0U)
        {
            return core::error::invalid_argument;
        }
        if ((offset_bytes % static_cast<uint64_t>(m_sector_size)) != 0U ||
            (out_buf.size() % static_cast<std::size_t>(m_sector_size)) != 0U)
        {
            return core::error::alignment_error;
        }

        const uint64_t start_sector = offset_bytes / static_cast<uint64_t>(m_sector_size);
        const uint64_t req_sectors =
            static_cast<uint64_t>(out_buf.size()) / static_cast<uint64_t>(m_sector_size);
        if (start_sector > m_total_sectors || req_sectors > m_total_sectors - start_sector)
        {
            return core::error::out_of_range;
        }

        m_is_write = false;
        m_durable_sync = false;
        m_cancel_requested = false;
        m_read_buf = out_buf;
        m_write_buf = {};
        m_bytes_transferred = 0U;
        m_remaining_sectors = req_sectors;
        m_cur_extent_sectors = 0U;

        if (req_sectors == 0U)
        {
            m_state = state::done_ok;
            return core::error::ok;
        }

        if (!locate_extent(start_sector))
        {
            return core::error::out_of_range;
        }
        m_state = state::start_extent;
        return core::error::ok;
    }

    /// Start a resumable asynchronous write at sector-aligned `offset_bytes` from `data`.
    /// When `durable_sync` is true, issues a device flush barrier after the final extent finishes.
    [[nodiscard]] core::error start_write(uint64_t offset_bytes,
                                          std::span<const uint8_t> data,
                                          bool durable_sync = false) noexcept
    {
        if (m_state != state::idle)
        {
            return core::error::busy;
        }
        if (m_attach_err != core::error::ok)
        {
            return m_attach_err;
        }
        if (m_dev == nullptr || m_sector_size == 0U)
        {
            return core::error::invalid_argument;
        }
        if (m_dev->info().read_only)
        {
            return core::error::read_only;
        }
        if ((offset_bytes % static_cast<uint64_t>(m_sector_size)) != 0U ||
            (data.size() % static_cast<std::size_t>(m_sector_size)) != 0U)
        {
            return core::error::alignment_error;
        }

        const uint64_t start_sector = offset_bytes / static_cast<uint64_t>(m_sector_size);
        const uint64_t req_sectors =
            static_cast<uint64_t>(data.size()) / static_cast<uint64_t>(m_sector_size);
        if (start_sector > m_total_sectors || req_sectors > m_total_sectors - start_sector)
        {
            return core::error::out_of_range;
        }

        m_is_write = true;
        m_durable_sync = durable_sync;
        m_cancel_requested = false;
        m_read_buf = {};
        m_write_buf = data;
        m_bytes_transferred = 0U;
        m_remaining_sectors = req_sectors;
        m_cur_extent_sectors = 0U;

        if (req_sectors == 0U)
        {
            m_state = durable_sync ? state::start_sync : state::done_ok;
            return core::error::ok;
        }

        if (!locate_extent(start_sector))
        {
            return core::error::out_of_range;
        }
        m_state = state::start_extent;
        return core::error::ok;
    }

    /// Start a standalone durable flush barrier on the underlying async block device.
    [[nodiscard]] core::error start_sync() noexcept
    {
        return start_write(0U, std::span<const uint8_t>{}, true);
    }

    /// Request cancellation of the active file transfer.
    /// Returns `core::error::ok` if cancelled immediately with no DMA pointing at caller RAM,
    /// or `core::error::busy` if a hardware DMA burst is active (caller must continue calling
    /// `poll()` until `poll().is_done()` returns true).
    [[nodiscard]] core::error request_cancel() noexcept
    {
        if (m_state == state::idle || m_state == state::done_ok)
        {
            return core::error::invalid_argument;
        }
        m_cancel_requested = true;
        if (m_state == state::start_extent || m_state == state::start_sync)
        {
            m_state = state::idle;
            return core::error::ok;
        }
        if (m_xfer.is_active())
        {
            if (m_xfer.request_cancel() == core::error::ok)
            {
                m_state = state::idle;
                return core::error::ok;
            }
        }
        return core::error::busy;
    }

    /// Advance the resumable file I/O state machine by one non-blocking step.
    [[nodiscard]] core::async_result poll() noexcept
    {
        switch (m_state)
        {
            case state::idle:
                return core::async_result{core::async_status::idle, core::error::ok, 0U};

            case state::done_ok:
            {
                const std::size_t done = m_bytes_transferred;
                m_state = state::idle;
                return core::async_result{core::async_status::completed, core::error::ok, done};
            }

            case state::start_sync:
            {
                if (m_cancel_requested)
                {
                    m_state = state::idle;
                    return core::async_result{core::async_status::cancelled, core::error::cancelled,
                                              m_bytes_transferred};
                }
                const core::error serr =
                    m_xfer.start_write(*m_dev, 0U, 0U, std::span<const uint8_t>{}, true);
                if (serr != core::error::ok)
                {
                    m_state = state::idle;
                    return core::async_result{core::async_status::failed, serr,
                                              m_bytes_transferred};
                }
                m_cur_extent_sectors = 0U;
                m_state = state::poll_extent;
                return poll_extent_step();
            }

            case state::start_extent:
            {
                if (m_cancel_requested)
                {
                    m_state = state::idle;
                    return core::async_result{core::async_status::cancelled, core::error::cancelled,
                                              m_bytes_transferred};
                }
                while (m_extent_idx < m_extents.size() &&
                       m_extents[m_extent_idx].sector_count == 0U)
                {
                    ++m_extent_idx;
                    m_extent_sector_off = 0U;
                }
                if (m_extent_idx >= m_extents.size())
                {
                    m_state = state::idle;
                    return core::async_result{core::async_status::failed, core::error::out_of_range,
                                              m_bytes_transferred};
                }

                const block_extent& ext = m_extents[m_extent_idx];
                const uint32_t avail_in_ext = ext.sector_count - m_extent_sector_off;
                const uint32_t to_transfer = static_cast<uint32_t>(
                    std::min<uint64_t>(m_remaining_sectors, static_cast<uint64_t>(avail_in_ext)));
                const uint64_t lba = ext.start_lba + static_cast<uint64_t>(m_extent_sector_off);
                const bool is_last_extent =
                    (static_cast<uint64_t>(to_transfer) == m_remaining_sectors);
                const bool sync_this_extent = m_is_write && m_durable_sync && is_last_extent;
                const std::size_t slice_bytes =
                    static_cast<std::size_t>(to_transfer) * static_cast<std::size_t>(m_sector_size);

                core::error serr = core::error::ok;
                if (m_is_write)
                {
                    serr = m_xfer.start_write(
                        *m_dev, lba, to_transfer,
                        m_write_buf.subspan(m_bytes_transferred, slice_bytes), sync_this_extent);
                }
                else
                {
                    serr = m_xfer.start_read(*m_dev, lba, to_transfer,
                                             m_read_buf.subspan(m_bytes_transferred, slice_bytes));
                }
                if (serr != core::error::ok)
                {
                    m_state = state::idle;
                    return core::async_result{core::async_status::failed, serr,
                                              m_bytes_transferred};
                }
                m_cur_extent_sectors = to_transfer;
                m_state = state::poll_extent;
                return poll_extent_step();
            }

            case state::poll_extent:
                return poll_extent_step();
        }

        m_state = state::idle;
        return core::async_result{core::async_status::failed, core::error::internal_error,
                                  m_bytes_transferred};
    }

    [[nodiscard]] bool is_active() const noexcept
    {
        return m_state != state::idle;
    }

    [[nodiscard]] uint64_t total_sectors() const noexcept
    {
        return m_total_sectors;
    }

    [[nodiscard]] uint32_t sector_size() const noexcept
    {
        return m_sector_size;
    }

    [[nodiscard]] uint64_t capacity_bytes() const noexcept
    {
        return m_total_sectors * static_cast<uint64_t>(m_sector_size);
    }

    [[nodiscard]] std::size_t extent_count() const noexcept
    {
        return m_extents.size();
    }

private:
    enum class state : uint8_t
    {
        idle = 0U,
        start_extent = 1U,
        poll_extent = 2U,
        start_sync = 3U,
        done_ok = 4U,
    };

    [[nodiscard]] bool locate_extent(uint64_t start_sector) noexcept
    {
        uint64_t cum = 0U;
        for (std::size_t i = 0U; i < m_extents.size(); ++i)
        {
            const uint64_t cnt = static_cast<uint64_t>(m_extents[i].sector_count);
            if (cnt == 0U)
            {
                continue;
            }
            if (start_sector < cum + cnt)
            {
                m_extent_idx = i;
                m_extent_sector_off = static_cast<uint32_t>(start_sector - cum);
                return true;
            }
            cum += cnt;
        }
        return false;
    }

    [[nodiscard]] core::async_result poll_extent_step() noexcept
    {
        const core::async_result r = m_xfer.poll();
        if (r.status == core::async_status::pending)
        {
            return core::async_result{core::async_status::pending, core::error::ok,
                                      m_bytes_transferred + r.bytes_transferred};
        }
        if (r.status == core::async_status::failed)
        {
            const std::size_t total = m_bytes_transferred + r.bytes_transferred;
            m_state = state::idle;
            return core::async_result{core::async_status::failed, r.err, total};
        }
        if (r.status == core::async_status::cancelled)
        {
            const std::size_t total = m_bytes_transferred + r.bytes_transferred;
            m_state = state::idle;
            return core::async_result{core::async_status::cancelled, core::error::cancelled, total};
        }

        // Current extent (or standalone sync) completed.
        m_bytes_transferred += r.bytes_transferred;
        if (m_cur_extent_sectors > 0U)
        {
            m_remaining_sectors -= static_cast<uint64_t>(m_cur_extent_sectors);
            m_extent_sector_off += m_cur_extent_sectors;
            if (m_extent_sector_off >= m_extents[m_extent_idx].sector_count)
            {
                ++m_extent_idx;
                m_extent_sector_off = 0U;
            }
            m_cur_extent_sectors = 0U;
        }

        if (m_cancel_requested)
        {
            m_state = state::idle;
            return core::async_result{core::async_status::cancelled, core::error::cancelled,
                                      m_bytes_transferred};
        }

        if (m_remaining_sectors > 0U)
        {
            m_state = state::start_extent;
            return core::async_result{core::async_status::pending, core::error::ok,
                                      m_bytes_transferred};
        }

        const std::size_t total = m_bytes_transferred;
        m_state = state::idle;
        return core::async_result{core::async_status::completed, core::error::ok, total};
    }

    block::async_block_device* m_dev{nullptr};
    std::span<const block_extent> m_extents{};
    block::async_block_transfer m_xfer{};
    uint32_t m_sector_size{0U};
    uint64_t m_total_sectors{0U};
    core::error m_attach_err{core::error::invalid_argument};

    bool m_is_write{false};
    bool m_durable_sync{false};
    bool m_cancel_requested{false};
    std::span<uint8_t> m_read_buf{};
    std::span<const uint8_t> m_write_buf{};
    std::size_t m_bytes_transferred{0U};
    uint64_t m_remaining_sectors{0U};
    std::size_t m_extent_idx{0U};
    uint32_t m_extent_sector_off{0U};
    uint32_t m_cur_extent_sectors{0U};
    state m_state{state::idle};
};

/// Telemetry snapshot for `async_bare_metal_daq_recorder`.
struct daq_recorder_stats
{
    uint64_t committed_frames{0U};
    uint64_t written_frames{0U};
    uint64_t dropped_frames{0U};
    uint64_t bytes_written{0U};
    std::size_t queued_frames{0U};
    std::size_t high_watermark_frames{0U};
    std::size_t capacity_frames{0U};
    core::error last_error{core::error::ok};
};

/// Single-threaded, zero-allocation, zero-RTOS bare-metal DAQ ring-buffer recorder.
///
/// Accepts continuous sensor frames via zero-copy leases (`acquire_frame_lease()` +
/// `commit_frame_lease()`) directly into a caller-owned static ring buffer, while `poll()`
/// continuously drains contiguous runs of committed frames through `async_extent_file` without
/// ever blocking or spinning — even across multi-second SD/eMMC/NVMe DMA stalls.
///
/// @tparam MaxFrames  Fixed number of frame slots in the caller-owned ring buffer (>= 2).
/// @tparam FrameBytes Size of each sensor frame in bytes (must be a multiple of device sector_size).
template <std::size_t MaxFrames, std::size_t FrameBytes>
class async_bare_metal_daq_recorder
{
    static_assert(MaxFrames >= 2U, "MaxFrames must be at least 2");
    static_assert(FrameBytes > 0U, "FrameBytes must be non-zero");

public:
    /// Zero-copy writable lease into the next available ring slot.
    struct frame_lease
    {
        std::span<uint8_t> data{};
        std::size_t slot_index{0U};

        [[nodiscard]] constexpr bool valid() const noexcept
        {
            return !data.empty();
        }
    };

    async_bare_metal_daq_recorder() noexcept = default;
    async_bare_metal_daq_recorder(const async_bare_metal_daq_recorder&) = delete;
    async_bare_metal_daq_recorder& operator=(const async_bare_metal_daq_recorder&) = delete;

    /// Attach the recorder to an async block device and pre-allocated extent map.
    [[nodiscard]] core::error attach(block::async_block_device& dev,
                                     std::span<const block_extent> extents,
                                     uint64_t initial_offset_bytes = 0U) noexcept
    {
        if (m_file.is_active())
        {
            return core::error::busy;
        }
        const block::block_device_info bi = dev.info();
        if (bi.sector_size == 0U)
        {
            return core::error::invalid_argument;
        }
        if ((FrameBytes % static_cast<std::size_t>(bi.sector_size)) != 0U ||
            (initial_offset_bytes % static_cast<uint64_t>(bi.sector_size)) != 0U)
        {
            return core::error::alignment_error;
        }
        const core::error aerr = m_file.attach(dev, extents);
        if (aerr != core::error::ok)
        {
            return aerr;
        }
        if (initial_offset_bytes > m_file.capacity_bytes())
        {
            return core::error::out_of_range;
        }

        m_attached = true;
        m_head = 0U;
        m_tail = 0U;
        m_queued_frames = 0U;
        m_inflight_frames = 0U;
        m_inflight_sync = false;
        m_lease_active = false;
        m_sync_requested = false;
        m_write_offset = initial_offset_bytes;
        m_committed_frames = 0U;
        m_written_frames = 0U;
        m_dropped_frames = 0U;
        m_bytes_written = 0U;
        m_high_watermark = 0U;
        m_last_error = core::error::ok;
        return core::error::ok;
    }

    /// Acquire a zero-copy writable lease for the next sensor frame.
    /// Returns `core::error::queue_full` (and increments `dropped_frames`) if the ring is saturated.
    [[nodiscard]] core::error acquire_frame_lease(frame_lease& out_lease) noexcept
    {
        out_lease = frame_lease{};
        if (!m_attached)
        {
            return core::error::invalid_argument;
        }
        if (m_lease_active)
        {
            return core::error::busy;
        }
        if (m_queued_frames >= MaxFrames)
        {
            ++m_dropped_frames;
            return core::error::queue_full;
        }
        m_lease_active = true;
        out_lease.slot_index = m_tail;
        out_lease.data = std::span<uint8_t>(slot_ptr(m_tail), FrameBytes);
        return core::error::ok;
    }

    /// Commit a previously acquired zero-copy frame lease into the pending DMA drain queue.
    [[nodiscard]] core::error commit_frame_lease(const frame_lease& lease) noexcept
    {
        if (!m_lease_active || lease.slot_index != m_tail ||
            lease.data.data() != slot_ptr(m_tail) || lease.data.size() != FrameBytes)
        {
            return core::error::invalid_argument;
        }
        m_lease_active = false;
        m_tail = (m_tail + 1U) % MaxFrames;
        ++m_queued_frames;
        ++m_committed_frames;
        if (m_queued_frames > m_high_watermark)
        {
            m_high_watermark = m_queued_frames;
        }
        return core::error::ok;
    }

    /// Abort an uncommitted lease without advancing the ring tail.
    void abort_frame_lease(const frame_lease& lease) noexcept
    {
        if (m_lease_active && lease.slot_index == m_tail && lease.data.data() == slot_ptr(m_tail))
        {
            m_lease_active = false;
        }
    }

    /// Convenience helper that copies a full `FrameBytes` frame into a lease and commits it.
    [[nodiscard]] core::error push_frame(std::span<const uint8_t> frame_data) noexcept
    {
        if (frame_data.size() != FrameBytes)
        {
            return core::error::invalid_argument;
        }
        frame_lease lease{};
        const core::error err = acquire_frame_lease(lease);
        if (err != core::error::ok)
        {
            return err;
        }
        std::memcpy(lease.data.data(), frame_data.data(), FrameBytes);
        return commit_frame_lease(lease);
    }

    /// Request a durable flush barrier once all currently queued frames have been written.
    void request_sync() noexcept
    {
        m_sync_requested = true;
    }

    /// Configure whether every submitted contiguous batch issues a durable sync barrier.
    void set_sync_every_batch(bool enabled) noexcept
    {
        m_sync_every_batch = enabled;
    }

    /// Limit maximum frames submitted in a single `async_extent_file::start_write()` batch.
    void set_max_batch_frames(std::size_t max_frames) noexcept
    {
        m_max_batch_frames = (max_frames == 0U) ? MaxFrames : std::min(max_frames, MaxFrames);
    }

    /// Request cancellation of the currently active DMA write batch.
    [[nodiscard]] core::error request_cancel() noexcept
    {
        if (!m_file.is_active())
        {
            return core::error::invalid_argument;
        }
        const core::error cerr = m_file.request_cancel();
        if (cerr == core::error::ok)
        {
            m_inflight_frames = 0U;
            m_inflight_sync = false;
            m_sync_requested = false;
        }
        return cerr;
    }

    /// Advance the recorder by one non-blocking bare-metal superloop step. Never blocks or spins.
    [[nodiscard]] core::async_result poll() noexcept
    {
        if (!m_attached)
        {
            return core::async_result{core::async_status::idle, core::error::ok, 0U};
        }

        if (m_file.is_active())
        {
            return handle_file_poll(m_file.poll());
        }

        if (m_queued_frames > 0U)
        {
            const std::size_t contiguous = std::min(m_queued_frames, MaxFrames - m_head);
            std::size_t batch = std::min(contiguous, m_max_batch_frames);

            const uint64_t avail_bytes = (m_write_offset <= m_file.capacity_bytes())
                                             ? (m_file.capacity_bytes() - m_write_offset)
                                             : 0U;
            const std::size_t max_fit =
                static_cast<std::size_t>(avail_bytes / static_cast<uint64_t>(FrameBytes));
            if (max_fit == 0U)
            {
                m_last_error = core::error::no_space;
                return core::async_result{core::async_status::failed, core::error::no_space,
                                          static_cast<std::size_t>(m_bytes_written)};
            }
            batch = std::min(batch, max_fit);

            const bool do_sync = m_sync_every_batch || (m_sync_requested && batch == m_queued_frames);
            const std::span<const uint8_t> batch_span(slot_ptr(m_head), batch * FrameBytes);
            const core::error serr = m_file.start_write(m_write_offset, batch_span, do_sync);
            if (serr != core::error::ok)
            {
                m_last_error = serr;
                return core::async_result{core::async_status::failed, serr,
                                          static_cast<std::size_t>(m_bytes_written)};
            }
            m_inflight_frames = batch;
            m_inflight_sync = do_sync;
            return handle_file_poll(m_file.poll());
        }

        if (m_sync_requested)
        {
            const core::error serr = m_file.start_sync();
            if (serr != core::error::ok)
            {
                m_last_error = serr;
                m_sync_requested = false;
                return core::async_result{core::async_status::failed, serr,
                                          static_cast<std::size_t>(m_bytes_written)};
            }
            m_inflight_frames = 0U;
            m_inflight_sync = true;
            return handle_file_poll(m_file.poll());
        }

        return core::async_result{core::async_status::idle, core::error::ok,
                                  static_cast<std::size_t>(m_bytes_written)};
    }

    [[nodiscard]] bool is_active() const noexcept
    {
        return m_file.is_active();
    }

    [[nodiscard]] bool is_idle() const noexcept
    {
        return !m_file.is_active() && m_queued_frames == 0U && !m_sync_requested;
    }

    [[nodiscard]] uint64_t write_offset_bytes() const noexcept
    {
        return m_write_offset;
    }

    [[nodiscard]] daq_recorder_stats stats() const noexcept
    {
        return daq_recorder_stats{
            m_committed_frames,
            m_written_frames,
            m_dropped_frames,
            m_bytes_written,
            m_queued_frames,
            m_high_watermark,
            MaxFrames,
            m_last_error,
        };
    }

    [[nodiscard]] const async_extent_file& file() const noexcept
    {
        return m_file;
    }

private:
    [[nodiscard]] uint8_t* slot_ptr(std::size_t slot_idx) noexcept
    {
        return m_storage.data() + (slot_idx * FrameBytes);
    }

    [[nodiscard]] core::async_result handle_file_poll(core::async_result r) noexcept
    {
        if (r.status == core::async_status::pending)
        {
            return core::async_result{core::async_status::pending, core::error::ok,
                                      static_cast<std::size_t>(m_bytes_written)};
        }
        if (r.status == core::async_status::failed)
        {
            m_inflight_frames = 0U;
            m_inflight_sync = false;
            m_sync_requested = false;
            m_last_error = r.err;
            return core::async_result{core::async_status::failed, r.err,
                                      static_cast<std::size_t>(m_bytes_written)};
        }
        if (r.status == core::async_status::cancelled)
        {
            m_inflight_frames = 0U;
            m_inflight_sync = false;
            m_sync_requested = false;
            return core::async_result{core::async_status::cancelled, core::error::cancelled,
                                      static_cast<std::size_t>(m_bytes_written)};
        }

        // Batch write or sync completed cleanly!
        if (m_inflight_frames > 0U)
        {
            m_head = (m_head + m_inflight_frames) % MaxFrames;
            m_queued_frames -= m_inflight_frames;
            m_written_frames += static_cast<uint64_t>(m_inflight_frames);
            m_write_offset += static_cast<uint64_t>(m_inflight_frames) *
                              static_cast<uint64_t>(FrameBytes);
            m_bytes_written += static_cast<uint64_t>(r.bytes_transferred);
            m_inflight_frames = 0U;
        }
        if (m_inflight_sync)
        {
            m_inflight_sync = false;
            m_sync_requested = false;
        }

        if (m_queued_frames == 0U && !m_sync_requested)
        {
            return core::async_result{core::async_status::completed, core::error::ok,
                                      static_cast<std::size_t>(m_bytes_written)};
        }
        return core::async_result{core::async_status::pending, core::error::ok,
                                  static_cast<std::size_t>(m_bytes_written)};
    }

    async_extent_file m_file{};
    alignas(64) std::array<uint8_t, MaxFrames * FrameBytes> m_storage{};

    bool m_attached{false};
    bool m_lease_active{false};
    bool m_sync_requested{false};
    bool m_sync_every_batch{false};
    bool m_inflight_sync{false};

    std::size_t m_head{0U};
    std::size_t m_tail{0U};
    std::size_t m_queued_frames{0U};
    std::size_t m_inflight_frames{0U};
    std::size_t m_max_batch_frames{MaxFrames};
    std::size_t m_high_watermark{0U};

    uint64_t m_write_offset{0U};
    uint64_t m_committed_frames{0U};
    uint64_t m_written_frames{0U};
    uint64_t m_dropped_frames{0U};
    uint64_t m_bytes_written{0U};
    core::error m_last_error{core::error::ok};
};

} // namespace atlas::vfs
