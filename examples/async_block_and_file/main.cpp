// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
//
// Asynchronous block and extent-file I/O example:
// Demonstrates atlas::block::async_block_device, atlas::block::async_block_transfer
// (multi-chunk DMA + durable sync), and atlas::vfs::async_extent_file (multi-extent I/O + cancel).

#include "atlas/block/async_block_device.hpp"
#include "atlas/block/async_transfer_machine.hpp"
#include "atlas/vfs/async_file_io.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>

namespace
{

/// Deterministic, zero-allocation simulated async block device for host bare-metal superloops.
/// Models multi-tick DMA bursts and sync barriers without threads or blocking.
template <uint64_t SectorCount, uint32_t MaxChunkSectors = 2U>
class sim_async_block_device final : public atlas::block::async_block_device
{
public:
    static constexpr uint32_t k_sector_size = 512U;

    explicit sim_async_block_device(uint32_t ticks_per_op = 3U) noexcept
        : m_ticks_per_op(ticks_per_op)
    {
    }

    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        return atlas::block::block_device_info{
            .sector_count = SectorCount,
            .sector_size = k_sector_size,
            .physical_sector_size = k_sector_size,
            .dma_alignment_bytes = 4U,
            .max_transfer_sectors = MaxChunkSectors,
            .read_only = false,
            .supports_trim = false,
            .has_volatile_write_cache = true,
            .removable = false,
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
        if (lba > SectorCount || static_cast<uint64_t>(count) > SectorCount - lba ||
            out.size() < static_cast<std::size_t>(count) * k_sector_size)
        {
            return atlas::core::error::out_of_range;
        }
        m_active = true;
        m_op = op_kind::read;
        m_lba = lba;
        m_count = count;
        m_read_dst = out;
        m_ticks_remaining = m_ticks_per_op;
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
        if (lba > SectorCount || static_cast<uint64_t>(count) > SectorCount - lba ||
            data.size() < static_cast<std::size_t>(count) * k_sector_size)
        {
            return atlas::core::error::out_of_range;
        }
        m_active = true;
        m_op = op_kind::write;
        m_lba = lba;
        m_count = count;
        m_write_src = data;
        m_ticks_remaining = m_ticks_per_op;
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
        m_ticks_remaining = m_ticks_per_op;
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
            ++sync_completions;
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

    uint32_t sync_completions{0U};

private:
    enum class op_kind : uint8_t { none, read, write, sync };

    std::array<uint8_t, SectorCount * k_sector_size> m_storage{};
    uint32_t m_ticks_per_op{3U};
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

    // 64 sectors (32 KiB), max 2 sectors per DMA burst, 2 ticks per hardware op
    sim_async_block_device<64U, 2U> async_dev(2U);

    // ── Part 1: Multi-chunk async_block_transfer (write + durable sync + read) ──
    std::array<uint8_t, 5U * 512U> block_tx{};
    std::array<uint8_t, 5U * 512U> block_rx{};
    for (std::size_t i = 0U; i < block_tx.size(); ++i)
    {
        block_tx[i] = static_cast<uint8_t>((i * 13U + 5U) & 0xFFU);
    }

    atlas::block::async_block_transfer xfer;
    if (xfer.start_write(async_dev, 2U, 5U, block_tx, true) != error::ok)
    {
        std::fprintf(stderr, "start_write failed\n");
        return 1;
    }

    uint32_t block_write_polls = 0U;
    atlas::core::async_result res{};
    do
    {
        res = xfer.poll();
        ++block_write_polls;
        async_dev.tick();
    } while (res.status == async_status::pending);

    if (res.status != async_status::completed || res.err != error::ok ||
        res.bytes_transferred != block_tx.size())
    {
        std::fprintf(stderr, "async_block_transfer write failed\n");
        return 1;
    }

    if (xfer.start_read(async_dev, 2U, 5U, block_rx) != error::ok)
    {
        std::fprintf(stderr, "start_read failed\n");
        return 1;
    }
    do
    {
        res = xfer.poll();
        async_dev.tick();
    } while (res.status == async_status::pending);

    if (res.status != async_status::completed ||
        std::memcmp(block_tx.data(), block_rx.data(), block_tx.size()) != 0)
    {
        std::fprintf(stderr, "async_block_transfer read verification failed\n");
        return 1;
    }

    // ── Part 2: Resumable async_extent_file across two non-contiguous extents ──
    constexpr std::array<atlas::vfs::block_extent, 2U> k_extents = {{
        atlas::vfs::block_extent{.start_lba = 12U, .sector_count = 3U},
        atlas::vfs::block_extent{.start_lba = 32U, .sector_count = 3U},
    }};
    atlas::vfs::async_extent_file extent_file;
    if (extent_file.attach(async_dev, k_extents) != error::ok)
    {
        std::fprintf(stderr, "async_extent_file attach failed\n");
        return 1;
    }

    std::array<uint8_t, 6U * 512U> file_tx{};
    std::array<uint8_t, 6U * 512U> file_rx{};
    for (std::size_t i = 0U; i < file_tx.size(); ++i)
    {
        file_tx[i] = static_cast<uint8_t>((i * 29U + 11U) & 0xFFU);
    }

    if (extent_file.start_write(0U, file_tx, true) != error::ok)
    {
        std::fprintf(stderr, "extent_file.start_write failed\n");
        return 1;
    }
    uint32_t file_write_polls = 0U;
    do
    {
        res = extent_file.poll();
        ++file_write_polls;
        async_dev.tick();
    } while (res.status == async_status::pending);

    if (res.status != async_status::completed || res.bytes_transferred != file_tx.size())
    {
        std::fprintf(stderr, "extent_file write failed\n");
        return 1;
    }

    if (extent_file.start_read(0U, file_rx) != error::ok)
    {
        std::fprintf(stderr, "extent_file.start_read failed\n");
        return 1;
    }
    do
    {
        res = extent_file.poll();
        async_dev.tick();
    } while (res.status == async_status::pending);

    if (res.status != async_status::completed ||
        std::memcmp(file_tx.data(), file_rx.data(), file_tx.size()) != 0)
    {
        std::fprintf(stderr, "extent_file read verification failed\n");
        return 1;
    }

    // ── Part 3: Clean mid-transfer cancellation ──
    if (extent_file.start_read(0U, file_rx) != error::ok)
    {
        std::fprintf(stderr, "cancel test start_read failed\n");
        return 1;
    }
    (void)extent_file.poll(); // submits first DMA burst
    const error cancel_err = extent_file.request_cancel();
    if (cancel_err != error::ok)
    {
        std::fprintf(stderr, "expected immediate cancel on simulated device\n");
        return 1;
    }

    std::printf("[async_block_and_file] PASS: block_transfer(%u polls), extent_file(%u polls), "
                "syncs=%u, cancel=ok\n",
                block_write_polls, file_write_polls, async_dev.sync_completions);
    return 0;
}
