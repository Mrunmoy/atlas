// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file test_daq_streaming.cpp
/// @brief Realistic 150+ KB/s DAQ streaming acceptance tests with repeated 2.5s stalls AND
///        genuinely resumable single-threaded bare-metal async storage superloop verification.

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/block/async_block_device.hpp"
#include "atlas/block/async_transfer_machine.hpp"
#include "atlas/core/crc.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/page_cache.hpp"
#include "atlas/vfs/stream_writer.hpp"
#include "atlas/vfs/vfs.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

namespace atlas::acceptance
{

namespace
{

using steady_clock = std::chrono::steady_clock;

/// Block device wrapper that can inject repeated wall-clock write stalls on demand.
class multi_stall_block_device final : public block::block_device
{
public:
    explicit multi_stall_block_device(block::block_device& inner) noexcept
        : m_inner(inner)
    {
    }

    void arm_write_stall(uint32_t stall_ms) noexcept
    {
        m_stall_ms.store(stall_ms, std::memory_order_release);
        m_armed.store(true, std::memory_order_release);
    }

    uint32_t stalls_executed() const noexcept
    {
        return m_stalls_done.load(std::memory_order_acquire);
    }

    block::block_device_info info() const noexcept override
    {
        return m_inner.info();
    }

    core::error read_sectors(uint64_t lba, uint32_t count, std::span<uint8_t> out) noexcept override
    {
        return m_inner.read_sectors(lba, count, out);
    }

    core::error write_sectors(uint64_t lba, uint32_t count,
                              std::span<const uint8_t> data) noexcept override
    {
        bool expected = true;
        if (m_armed.compare_exchange_strong(expected, false, std::memory_order_acq_rel))
        {
            const uint32_t ms = m_stall_ms.load(std::memory_order_acquire);
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            m_stalls_done.fetch_add(1U, std::memory_order_release);
        }
        return m_inner.write_sectors(lba, count, data);
    }

    core::error sync() noexcept override
    {
        return m_inner.sync();
    }

private:
    block::block_device& m_inner;
    std::atomic<bool> m_armed{false};
    std::atomic<uint32_t> m_stall_ms{0U};
    std::atomic<uint32_t> m_stalls_done{0U};
};

void build_daq_frame(std::span<uint8_t> buf, uint32_t seq) noexcept
{
    std::memcpy(buf.data(), &seq, sizeof(seq));
    for (std::size_t i = 4U; i + 4U < buf.size(); ++i)
    {
        buf[i] = static_cast<uint8_t>((seq * 31U + i * 17U) & 0xFFU);
    }
    const uint32_t crc = core::crc32_ieee(buf.subspan(0U, buf.size() - 4U));
    std::memcpy(buf.data() + buf.size() - 4U, &crc, sizeof(crc));
}

bool verify_daq_frame(std::span<const uint8_t> buf, uint32_t& out_seq) noexcept
{
    if (buf.size() < 8U)
    {
        return false;
    }
    std::memcpy(&out_seq, buf.data(), sizeof(out_seq));
    uint32_t stored_crc = 0U;
    std::memcpy(&stored_crc, buf.data() + buf.size() - 4U, sizeof(stored_crc));
    const uint32_t calc_crc = core::crc32_ieee(buf.subspan(0U, buf.size() - 4U));
    return stored_crc == calc_crc;
}

TEST(DaqStreamingAcceptance, Continuous150KBpsWithRepeated2Point5SecondStallsZeroDropAndIntegrity)
{
    constexpr std::size_t k_frame_bytes = 1024U;
    constexpr uint32_t k_rate_frames_per_s = 160U; // 160 KiB/s > 150 KB/s requirement
    constexpr uint32_t k_total_frames = 960U;      // 6.0 seconds of continuous DAQ = 960 KiB
    constexpr uint32_t k_stall_ms = 2500U;         // Two repeated 2.5-second stalls!
    // Buffer capacity: 512 x 1024 B = 512 KiB (> 160 KiB/s * 2.5s = 400 KiB required to absorb
    // stall)
    constexpr std::size_t k_buffer_leases = 512U;

    std::vector<uint8_t> raw_mem(16384U * 512U, 0U); // 8 MiB volume
    sim::span_ram_block_device ram_disk(raw_mem);
    multi_stall_block_device stall_disk(ram_disk);
    auto arena = std::make_unique<hfsplus::hfsplus_arena>();
    auto hfs = std::make_unique<hfsplus::hfsplus_backend>(stall_disk, *arena, false);
    ASSERT_EQ(hfs->format(partition::destructive_authorization::authorize()), core::error::ok);

    adapters::posix_mutex tbl_mtx;
    adapters::posix_mutex vol_mtx;
    adapters::posix_mutex pc_mtx;
    adapters::posix_condvar pc_cv;
    adapters::posix_mutex q_mtx;
    adapters::posix_condvar q_cv;

    auto pcache = std::make_unique<vfs::vfs_page_cache<32U, 1024U>>(
        vfs::cache_policy::sequential_streaming, vfs::cache_backpressure::flush_when_full, &pc_mtx,
        &pc_cv);
    vfs::vfs_instance<2U, 8U, 4U> vfs(&tbl_mtx);
    ASSERT_EQ(vfs.mount("/daq", *hfs,
                        vfs::mount_options{.volume_mutex = &vol_mtx, .page_cache = pcache.get()}),
              core::error::ok);

    auto fh = vfs.open("/daq/stream_160kbps.bin",
                       fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(fh.has_value());

    using writer_t = vfs::sequential_stream_writer<decltype(vfs), k_buffer_leases, k_frame_bytes>;
    auto writer = std::make_unique<writer_t>(vfs, fh.value(), &q_mtx, &q_cv);

    std::atomic<bool> producer_done{false};
    std::atomic<std::size_t> peak_queued{0U};
    std::atomic<uint32_t> consumer_errors{0U};

    const auto t0 = steady_clock::now();

    // Consumer / storage worker thread drains queued leases continuously to HFS+.
    std::thread consumer(
        [&]()
        {
            while (!producer_done.load(std::memory_order_acquire) ||
                   writer->stats().queued_leases > 0U)
            {
                const std::size_t q = writer->stats().queued_leases;
                std::size_t prev = peak_queued.load(std::memory_order_relaxed);
                while (q > prev && !peak_queued.compare_exchange_weak(prev, q))
                {
                }
                auto r = writer->drain_one();
                if (!r.has_value())
                {
                    consumer_errors.fetch_add(1U, std::memory_order_relaxed);
                    break;
                }
                if (!r.value())
                {
                    std::this_thread::sleep_for(std::chrono::microseconds(250));
                }
            }
        });

    // Producer runs at paced 160 KiB/s (6.25 ms per 1 KiB frame) and injects TWO 2.5s stalls!
    uint32_t seq = 0U;
    uint32_t dropped = 0U;
    for (uint32_t f = 0; f < k_total_frames; ++f)
    {
        if (f == 40U || f == 520U)
        {
            stall_disk.arm_write_stall(k_stall_ms);
        }
        const auto target_time =
            t0 + std::chrono::microseconds((static_cast<uint64_t>(f) * 1000000ULL) /
                                           k_rate_frames_per_s);
        std::this_thread::sleep_until(target_time);

        auto lease = writer->acquire_lease();
        if (!lease.has_value())
        {
            ++dropped;
            continue;
        }
        build_daq_frame(lease.value().buffer, seq++);
        ASSERT_EQ(writer->commit_lease(lease.value(), k_frame_bytes), core::error::ok);
    }

    producer_done.store(true, std::memory_order_release);
    consumer.join();

    ASSERT_EQ(consumer_errors.load(), 0U);
    ASSERT_EQ(writer->flush_and_sync(), core::error::ok);
    const double elapsed_s = std::chrono::duration<double>(steady_clock::now() - t0).count();

    // Force fresh read from HFS+ storage (invalidate page cache) and verify EVERY frame
    // byte-for-byte!
    (void)pcache->invalidate_mount(1U, false);
    ASSERT_EQ(vfs.seek(fh.value(), 0, fs::seek_origin::set).value(), 0U);
    std::array<uint8_t, k_frame_bytes> verify_buf{};
    for (uint32_t expected_seq = 0; expected_seq < seq; ++expected_seq)
    {
        auto r = vfs.read(fh.value(), verify_buf);
        ASSERT_TRUE(r.has_value());
        ASSERT_EQ(r.value(), k_frame_bytes);
        uint32_t actual_seq = UINT32_MAX;
        ASSERT_TRUE(verify_daq_frame(verify_buf, actual_seq));
        ASSERT_EQ(actual_seq, expected_seq);
    }

    const auto st = writer->stats();
    const double throughput_kbs = (static_cast<double>(st.bytes_written) / 1024.0) / elapsed_s;
    std::printf("\n[DAQ STREAMING 160 KiB/s + 2x 2.5s STALL REPORT]\n"
                "  Frames produced / verified : %u / %u (dropped=%u, backpressure=%llu)\n"
                "  Total persisted bytes      : %llu B (%.1f KiB/s sustained)\n"
                "  2.5s stalls absorbed       : %u (peak queue=%zu / %zu leases)\n"
                "  Caller-owned stream buffer : %zu KiB\n\n",
                seq, k_total_frames, dropped,
                static_cast<unsigned long long>(st.backpressure_rejects),
                static_cast<unsigned long long>(st.bytes_written), throughput_kbs,
                stall_disk.stalls_executed(), peak_queued.load(), k_buffer_leases,
                (k_buffer_leases * k_frame_bytes) / 1024U);

    EXPECT_EQ(dropped, 0U);
    EXPECT_EQ(st.backpressure_rejects, 0U);
    EXPECT_EQ(stall_disk.stalls_executed(), 2U);
    EXPECT_EQ(st.bytes_written, static_cast<uint64_t>(k_total_frames) * k_frame_bytes);
    EXPECT_GE(throughput_kbs, 145.0);

    ASSERT_EQ(vfs.close(fh.value()), core::error::ok);
    ASSERT_EQ(vfs.unmount("/daq"), core::error::ok);
}

TEST(DaqStreamingAcceptance, UndersizedBufferProducesPredictableBackpressureAndRecoversCleanly)
{
    constexpr std::size_t k_frame_bytes = 1024U;
    constexpr std::size_t k_small_leases = 8U; // 8 KiB buffer << 160 KiB/s * 0.25s (40 KiB)

    std::vector<uint8_t> raw_mem(4096U * 512U, 0U);
    sim::span_ram_block_device ram_disk(raw_mem);
    multi_stall_block_device stall_disk(ram_disk);
    auto arena = std::make_unique<hfsplus::hfsplus_arena>();
    auto hfs = std::make_unique<hfsplus::hfsplus_backend>(stall_disk, *arena, false);
    ASSERT_EQ(hfs->format(partition::destructive_authorization::authorize()), core::error::ok);

    adapters::posix_mutex tbl_mtx;
    adapters::posix_mutex vol_mtx;
    adapters::posix_mutex q_mtx;
    vfs::vfs_instance<2U, 8U, 4U> vfs(&tbl_mtx);
    ASSERT_EQ(vfs.mount("/daq", *hfs, vfs::mount_options{.volume_mutex = &vol_mtx}),
              core::error::ok);

    auto fh = vfs.open("/daq/bp.bin",
                       fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(fh.has_value());

    vfs::sequential_stream_writer<decltype(vfs), k_small_leases, k_frame_bytes> writer(
        vfs, fh.value(), &q_mtx);

    std::atomic<bool> done{false};
    stall_disk.arm_write_stall(250U);

    std::thread consumer(
        [&]()
        {
            while (!done.load(std::memory_order_acquire) || writer.stats().queued_leases > 0U)
            {
                auto r = writer.drain_one();
                if (!r.has_value() || !r.value())
                {
                    std::this_thread::sleep_for(std::chrono::microseconds(250));
                }
            }
        });

    uint32_t accepted_seq = 0U;
    uint32_t rejected = 0U;
    for (uint32_t i = 0; i < 60U; ++i)
    {
        auto lease = writer.acquire_lease();
        if (!lease.has_value())
        {
            EXPECT_EQ(lease.err(), core::error::queue_full);
            ++rejected;
        }
        else
        {
            build_daq_frame(lease.value().buffer, accepted_seq++);
            ASSERT_EQ(writer.commit_lease(lease.value(), k_frame_bytes), core::error::ok);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(6));
    }

    done.store(true, std::memory_order_release);
    consumer.join();
    ASSERT_EQ(writer.flush_and_sync(), core::error::ok);

    EXPECT_GT(rejected, 0U);
    EXPECT_GT(accepted_seq, 10U);

    // Every single accepted frame MUST pass CRC32 + monotonic sequence verification!
    ASSERT_EQ(vfs.seek(fh.value(), 0, fs::seek_origin::set).value(), 0U);
    std::array<uint8_t, k_frame_bytes> rb{};
    for (uint32_t s = 0; s < accepted_seq; ++s)
    {
        ASSERT_EQ(vfs.read(fh.value(), rb).value(), k_frame_bytes);
        uint32_t got_seq = UINT32_MAX;
        ASSERT_TRUE(verify_daq_frame(rb, got_seq));
        ASSERT_EQ(got_seq, s);
    }

    ASSERT_EQ(vfs.close(fh.value()), core::error::ok);
    ASSERT_EQ(vfs.unmount("/daq"), core::error::ok);
}

// ── Priority 3: Genuinely Resumable Single-Threaded Bare-Metal Async Execution ──

/// Deterministic DMA/ISR-driven `async_block_device` simulator (zero OS threads, driven purely
/// by virtual clock ticks in a single-threaded bare-metal superloop).
template <std::size_t NumSectors>
class sim_dma_async_block_device final : public block::async_block_device
{
public:
    explicit sim_dma_async_block_device(uint32_t max_chunk_sectors,
                                        uint64_t dma_latency_us) noexcept
        : m_max_chunk(max_chunk_sectors)
        , m_default_latency_us(dma_latency_us)
    {
    }

    void set_now_us(uint64_t now_us) noexcept
    {
        m_now_us = now_us;
    }
    void arm_next_stall_us(uint64_t stall_us) noexcept
    {
        m_next_stall_us = stall_us;
    }

    block::block_device_info info() const noexcept override
    {
        block::block_device_info bi{};
        bi.sector_count = NumSectors;
        bi.sector_size = 512U;
        bi.physical_sector_size = 512U;
        bi.dma_alignment_bytes = 4U;
        bi.max_transfer_sectors = m_max_chunk;
        return bi;
    }

    core::error submit_read(uint64_t lba, uint32_t count, std::span<uint8_t> out,
                            block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return core::error::busy;
        }
        m_active = true;
        m_kind = op_kind::read;
        m_lba = lba;
        m_count = count;
        m_read_dst = out;
        m_token_id = ++m_next_token;
        m_done_us = m_now_us + consume_latency_us();
        out_token = block::async_io_token{m_token_id};
        return core::error::ok;
    }

    core::error submit_write(uint64_t lba, uint32_t count, std::span<const uint8_t> data,
                             block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return core::error::busy;
        }
        m_active = true;
        m_kind = op_kind::write;
        m_lba = lba;
        m_count = count;
        m_write_src = data;
        m_token_id = ++m_next_token;
        m_done_us = m_now_us + consume_latency_us();
        out_token = block::async_io_token{m_token_id};
        return core::error::ok;
    }

    core::error submit_sync(block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return core::error::busy;
        }
        m_active = true;
        m_kind = op_kind::sync;
        m_token_id = ++m_next_token;
        m_done_us = m_now_us + m_default_latency_us;
        out_token = block::async_io_token{m_token_id};
        return core::error::ok;
    }

    core::async_result poll(block::async_io_token token) noexcept override
    {
        if (!m_active || token.id != m_token_id)
        {
            return core::async_result{core::async_status::failed, core::error::invalid_argument,
                                      0U};
        }
        if (m_now_us < m_done_us)
        {
            return core::async_result{core::async_status::pending, core::error::ok, 0U};
        }
        m_active = false;
        const std::size_t bytes = static_cast<std::size_t>(m_count) * 512U;
        if (m_kind == op_kind::read)
        {
            std::memcpy(m_read_dst.data(), m_storage.data() + m_lba * 512U, bytes);
            return core::async_result{core::async_status::completed, core::error::ok, bytes};
        }
        if (m_kind == op_kind::write)
        {
            std::memcpy(m_storage.data() + m_lba * 512U, m_write_src.data(), bytes);
            return core::async_result{core::async_status::completed, core::error::ok, bytes};
        }
        return core::async_result{core::async_status::completed, core::error::ok, 0U};
    }

    core::error cancel(block::async_io_token token) noexcept override
    {
        if (!m_active || token.id != m_token_id)
        {
            return core::error::invalid_argument;
        }
        // Simulate real DMA hardware that cannot abort mid-burst once started -> caller polls
        // active chunk to completion, then state machine cancels cleanly before next chunk.
        return core::error::busy;
    }

    std::span<const uint8_t> raw_storage() const noexcept
    {
        return m_storage;
    }

private:
    enum class op_kind : uint8_t
    {
        read,
        write,
        sync,
    };

    uint64_t consume_latency_us() noexcept
    {
        if (m_next_stall_us > 0U)
        {
            const uint64_t s = m_next_stall_us;
            m_next_stall_us = 0U;
            return s;
        }
        return m_default_latency_us;
    }

    uint32_t m_max_chunk{4U};
    uint64_t m_default_latency_us{100U};
    uint64_t m_next_stall_us{0U};
    uint64_t m_now_us{0U};
    uint64_t m_done_us{0U};
    bool m_active{false};
    op_kind m_kind{op_kind::read};
    uint64_t m_lba{0U};
    uint32_t m_count{0U};
    std::span<uint8_t> m_read_dst{};
    std::span<const uint8_t> m_write_src{};
    uint32_t m_token_id{0U};
    uint32_t m_next_token{0U};
    std::array<uint8_t, NumSectors * 512U> m_storage{};
};

TEST(ResumableBareMetalAsync, SingleThreadedSuperloopNeverBlocksDuring2Point5SecondDmaStall)
{
    // ZERO threads, ZERO RTOS, ZERO mutexes — pure single-threaded bare-metal superloop!
    sim_dma_async_block_device<64U> dev_a(4U, 200U); // max 4 sectors/DMA burst
    sim_dma_async_block_device<64U> dev_b(4U, 100U);

    // Arm a 2,500,000 us (2.5-second!) DMA stall on Device A's first transfer burst.
    dev_a.arm_next_stall_us(2500000ULL);

    std::array<uint8_t, 16U * 512U> payload_a{};
    for (std::size_t i = 0; i < payload_a.size(); ++i)
    {
        payload_a[i] = static_cast<uint8_t>((i * 7U + 0xA1U) & 0xFFU);
    }

    block::async_block_transfer xfer_a;
    ASSERT_EQ(xfer_a.start_write(dev_a, 8U, 16U, payload_a, /*durable_sync=*/true),
              core::error::ok);

    block::async_block_transfer xfer_b;
    std::array<uint8_t, 512U> buf_b{};
    buf_b.fill(0x5BU);

    uint64_t sim_us = 0U;
    uint32_t superloop_ticks = 0U;
    uint32_t dev_b_completed = 0U;
    uint32_t dev_a_pending_polls = 0U;
    bool a_done = false;

    // Single-threaded 1 kHz (1000 us/tick) bare-metal superloop:
    while (!a_done && sim_us < 5000000ULL)
    {
        dev_a.set_now_us(sim_us);
        dev_b.set_now_us(sim_us);
        ++superloop_ticks;

        // 1. Poll stalled Device A state machine (MUST return immediately, never block!)
        const core::async_result ra = xfer_a.poll();
        if (ra.status == core::async_status::pending)
        {
            ++dev_a_pending_polls;
        }
        else if (ra.status == core::async_status::completed)
        {
            EXPECT_EQ(ra.bytes_transferred, payload_a.size());
            a_done = true;
        }
        else
        {
            FAIL() << "Unexpected async failure on Device A";
        }

        // 2. Drive independent Device B state machine on the SAME single thread!
        if (!xfer_b.is_active() && dev_b_completed < 50U)
        {
            ASSERT_EQ(xfer_b.start_write(dev_b, dev_b_completed % 32U, 1U, buf_b, false),
                      core::error::ok);
        }
        if (xfer_b.is_active())
        {
            const core::async_result rb = xfer_b.poll();
            if (rb.status == core::async_status::completed)
            {
                ++dev_b_completed;
            }
        }

        sim_us += 1000ULL; // Advance 1 ms (1 kHz bare-metal control tick)
    }

    EXPECT_TRUE(a_done);
    EXPECT_GE(superloop_ticks, 2500U);     // >2,500 control ticks ran unimpeded during 2.5s stall!
    EXPECT_GE(dev_a_pending_polls, 2500U); // Resumable state machine yielded cleanly every tick!
    EXPECT_EQ(dev_b_completed, 50U); // All 50 independent Device B transfers completed mid-stall!

    // Verify exact byte-for-byte persistence of all 16 sectors written across 4 resumed DMA chunks.
    EXPECT_EQ(
        std::memcmp(dev_a.raw_storage().data() + 8U * 512U, payload_a.data(), payload_a.size()), 0);

    // Also verify deterministic mid-transfer cancellation between DMA chunks!
    dev_a.set_now_us(0U);
    block::async_block_transfer cancel_xfer;
    ASSERT_EQ(cancel_xfer.start_write(dev_a, 0U, 16U, payload_a, false), core::error::ok);
    EXPECT_EQ(cancel_xfer.poll().status,
              core::async_status::pending);                     // submits chunk 0 (4 sectors)
    EXPECT_EQ(cancel_xfer.request_cancel(), core::error::busy); // DMA burst active
    dev_a.set_now_us(500U);                                     // chunk 0 finishes
    const core::async_result rc = cancel_xfer.poll();
    EXPECT_EQ(rc.status, core::async_status::cancelled);
    EXPECT_EQ(rc.err, core::error::cancelled);
    EXPECT_EQ(rc.bytes_transferred, 4U * 512U); // Stopped cleanly after chunk 0!
}

} // namespace

} // namespace atlas::acceptance
