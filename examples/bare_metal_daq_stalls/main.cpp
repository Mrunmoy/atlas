// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
//
// Bare-metal DAQ recording under prolonged storage stalls:
// Demonstrates async_bare_metal_daq_recorder with bounded ring buffering, explicit queue_full
// backpressure, overrun reporting, cancellation, safe shutdown, and an unrelated second device
// remaining operational during a prolonged storage stall on the same single-threaded superloop.

#include "atlas/block/async_block_device.hpp"
#include "atlas/vfs/async_file_io.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>

namespace
{

/// Simulated async block device supporting injectable prolonged DMA stalls.
template <uint64_t SectorCount>
class stallable_async_device final : public atlas::block::async_block_device
{
public:
    static constexpr uint32_t k_sector_size = 512U;

    explicit stallable_async_device(uint32_t normal_ticks = 2U) noexcept
        : m_normal_ticks(normal_ticks)
    {
    }

    void inject_next_stall(uint32_t stall_ticks) noexcept { m_next_stall_ticks = stall_ticks; }

    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        return atlas::block::block_device_info{
            .sector_count = SectorCount,
            .sector_size = k_sector_size,
            .physical_sector_size = k_sector_size,
            .dma_alignment_bytes = 4U,
            .max_transfer_sectors = 4U,
            .has_volatile_write_cache = true,
        };
    }

    [[nodiscard]] atlas::core::error submit_read(uint64_t lba,
                                                 uint32_t count,
                                                 std::span<uint8_t> out,
                                                 atlas::block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return atlas::core::error::busy;
        }
        m_active = true;
        m_op = op_kind::read;
        m_lba = lba;
        m_count = count;
        m_read_dst = out;
        m_ticks_remaining = take_latency();
        m_token_id = ++m_next_token;
        out_token = atlas::block::async_io_token{m_token_id};
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error submit_write(uint64_t lba,
                                                  uint32_t count,
                                                  std::span<const uint8_t> data,
                                                  atlas::block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return atlas::core::error::busy;
        }
        m_active = true;
        m_op = op_kind::write;
        m_lba = lba;
        m_count = count;
        m_write_src = data;
        m_ticks_remaining = take_latency();
        m_token_id = ++m_next_token;
        out_token = atlas::block::async_io_token{m_token_id};
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error submit_sync(atlas::block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return atlas::core::error::busy;
        }
        m_active = true;
        m_op = op_kind::sync;
        m_ticks_remaining = m_normal_ticks;
        m_token_id = ++m_next_token;
        out_token = atlas::block::async_io_token{m_token_id};
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::async_result poll(atlas::block::async_io_token token) noexcept override
    {
        if (!m_active || token.id != m_token_id)
        {
            return atlas::core::async_result{atlas::core::async_status::failed,
                                             atlas::core::error::invalid_argument, 0U};
        }
        if (m_ticks_remaining > 0U)
        {
            return atlas::core::async_result{atlas::core::async_status::pending,
                                             atlas::core::error::ok, 0U};
        }
        std::size_t bytes = 0U;
        if (m_op == op_kind::read)
        {
            bytes = static_cast<std::size_t>(m_count) * k_sector_size;
            std::memcpy(m_read_dst.data(), m_storage.data() + m_lba * k_sector_size, bytes);
        }
        else if (m_op == op_kind::write)
        {
            bytes = static_cast<std::size_t>(m_count) * k_sector_size;
            std::memcpy(m_storage.data() + m_lba * k_sector_size, m_write_src.data(), bytes);
        }
        else if (m_op == op_kind::sync)
        {
            ++sync_count;
        }
        m_active = false;
        return atlas::core::async_result{atlas::core::async_status::completed,
                                         atlas::core::error::ok, bytes};
    }

    [[nodiscard]] atlas::core::error cancel(atlas::block::async_io_token token) noexcept override
    {
        if (!m_active || token.id != m_token_id)
        {
            return atlas::core::error::invalid_argument;
        }
        m_active = false;
        return atlas::core::error::ok;
    }

    void tick() noexcept
    {
        if (m_active && m_ticks_remaining > 0U)
        {
            --m_ticks_remaining;
        }
    }

    [[nodiscard]] bool is_stalled() const noexcept { return m_active && m_ticks_remaining > 0U; }

    uint32_t sync_count{0U};

private:
    enum class op_kind : uint8_t { none, read, write, sync };

    [[nodiscard]] uint32_t take_latency() noexcept
    {
        if (m_next_stall_ticks > 0U)
        {
            const uint32_t s = m_next_stall_ticks;
            m_next_stall_ticks = 0U;
            return s;
        }
        return m_normal_ticks;
    }

    std::array<uint8_t, SectorCount * k_sector_size> m_storage{};
    uint32_t m_normal_ticks{2U};
    uint32_t m_next_stall_ticks{0U};
    bool m_active{false};
    op_kind m_op{op_kind::none};
    uint64_t m_lba{0U};
    uint32_t m_count{0U};
    std::span<uint8_t> m_read_dst{};
    std::span<const uint8_t> m_write_src{};
    uint32_t m_ticks_remaining{0U};
    uint32_t m_token_id{0U};
    uint32_t m_next_token{0U};
};

} // namespace

int main()
{
    using atlas::core::async_status;
    using atlas::core::error;

    // Primary DAQ storage device (e.g. SD card) + unrelated secondary device (e.g. NOR/FRAM)
    stallable_async_device<64U> daq_dev(2U);
    stallable_async_device<16U> aux_dev(1U);

    constexpr std::array<atlas::vfs::block_extent, 1U> k_daq_extents = {{
        atlas::vfs::block_extent{.start_lba = 0U, .sector_count = 64U},
    }};
    constexpr std::array<atlas::vfs::block_extent, 1U> k_aux_extents = {{
        atlas::vfs::block_extent{.start_lba = 0U, .sector_count = 8U},
    }};

    // Bounded 4-frame ring buffer (4 x 512 B = 2 KiB static RAM)
    atlas::vfs::async_bare_metal_daq_recorder<4U, 512U> recorder;
    if (recorder.attach(daq_dev, k_daq_extents) != error::ok)
    {
        std::fprintf(stderr, "recorder.attach failed\n");
        return 1;
    }
    recorder.set_max_batch_frames(1U);

    atlas::vfs::async_extent_file aux_file;
    if (aux_file.attach(aux_dev, k_aux_extents) != error::ok)
    {
        std::fprintf(stderr, "aux_file.attach failed\n");
        return 1;
    }

    // Inject a prolonged 25-tick storage stall on the first DAQ write
    daq_dev.inject_next_stall(25U);

    // Prepare an unrelated write on aux_dev to run WHILE daq_dev is stalled
    std::array<uint8_t, 512U> aux_tx{};
    std::array<uint8_t, 512U> aux_rx{};
    aux_tx.fill(0x5AU);
    bool aux_write_started = false;
    bool aux_write_done_during_stall = false;
    bool aux_read_done_during_stall = false;

    uint32_t queue_full_events = 0U;
    uint32_t seq = 0U;

    // Bare-metal superloop: produce 7 frames during the stall (4 fit in ring, 3 hit queue_full)
    for (uint32_t tick = 0U; tick < 30U; ++tick)
    {
        if (tick < 7U)
        {
            atlas::vfs::async_bare_metal_daq_recorder<4U, 512U>::frame_lease lease{};
            const error lerr = recorder.acquire_frame_lease(lease);
            if (lerr == error::ok)
            {
                lease.data[0] = static_cast<uint8_t>(seq & 0xFFU);
                lease.data[1] = 0xDAU;
                (void)recorder.commit_frame_lease(lease);
                ++seq;
            }
            else if (lerr == error::queue_full)
            {
                ++queue_full_events;
            }
        }

        // Advance DAQ recorder (non-blocking — yields immediately while daq_dev is stalled)
        (void)recorder.poll();

        // While DAQ storage is stalled, start and complete I/O on unrelated aux_dev!
        if (daq_dev.is_stalled() && !aux_write_started)
        {
            if (aux_file.start_write(0U, aux_tx, true) == error::ok)
            {
                aux_write_started = true;
            }
        }
        if (aux_write_started && !aux_write_done_during_stall)
        {
            const auto ares = aux_file.poll();
            if (ares.status == async_status::completed && daq_dev.is_stalled())
            {
                aux_write_done_during_stall = true;
                (void)aux_file.start_read(0U, aux_rx);
            }
        }
        else if (aux_write_done_during_stall && !aux_read_done_during_stall)
        {
            const auto ares = aux_file.poll();
            if (ares.status == async_status::completed && daq_dev.is_stalled())
            {
                aux_read_done_during_stall =
                    (std::memcmp(aux_tx.data(), aux_rx.data(), aux_tx.size()) == 0);
            }
        }

        daq_dev.tick();
        aux_dev.tick();
    }

    if (queue_full_events == 0U || !aux_write_done_during_stall || !aux_read_done_during_stall)
    {
        std::fprintf(stderr, "expected backpressure and unrelated device progress during stall\n");
        return 1;
    }

    // Drain remaining frames after the stall clears, then demonstrate cancellation & safe shutdown
    for (uint32_t tick = 0U; tick < 40U && !recorder.is_idle(); ++tick)
    {
        (void)recorder.poll();
        daq_dev.tick();
    }

    // Push one more frame, start DMA, cancel cleanly, then push a final frame + safe shutdown sync
    std::array<uint8_t, 512U> cancel_frame{};
    cancel_frame.fill(0xCCU);
    if (recorder.push_frame(cancel_frame) != error::ok)
    {
        std::fprintf(stderr, "push_frame for cancel test failed\n");
        return 1;
    }
    (void)recorder.poll(); // starts DMA batch
    if (recorder.request_cancel() != error::ok)
    {
        std::fprintf(stderr, "recorder.request_cancel failed\n");
        return 1;
    }

    // Safe shutdown: request durable sync and drain until recorder.is_idle()
    recorder.request_sync();
    for (uint32_t tick = 0U; tick < 40U && !recorder.is_idle(); ++tick)
    {
        (void)recorder.poll();
        daq_dev.tick();
    }

    const auto stats = recorder.stats();
    if (!recorder.is_idle() || stats.dropped_frames != queue_full_events || daq_dev.sync_count == 0U)
    {
        std::fprintf(stderr, "safe shutdown verification failed\n");
        return 1;
    }

    std::printf("[bare_metal_daq_stalls] PASS: committed=%llu written=%llu dropped=%llu "
                "high_watermark=%zu/%zu aux_ok_during_stall=yes syncs=%u\n",
                static_cast<unsigned long long>(stats.committed_frames),
                static_cast<unsigned long long>(stats.written_frames),
                static_cast<unsigned long long>(stats.dropped_frames),
                stats.high_watermark_frames,
                stats.capacity_frames,
                daq_dev.sync_count);
    return 0;
}
