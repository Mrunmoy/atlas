// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/core/crc.hpp"
#include "atlas/vfs/async_file_io.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

namespace atlas::vfs
{

namespace
{

/// Deterministic single-threaded DMA/ISR-driven `async_block_device` simulator.
/// Zero OS threads, zero mutexes — driven purely by virtual clock ticks in a bare-metal superloop.
class sim_async_dma_device final : public block::async_block_device
{
public:
    sim_async_dma_device(std::span<uint8_t> backing, uint32_t sector_size = 512U,
                         uint32_t max_chunk_sectors = 4U, uint64_t dma_latency_us = 200U) noexcept
        : m_backing(backing)
        , m_sector_size(sector_size)
        , m_max_chunk(max_chunk_sectors)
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
    void set_present(bool present) noexcept
    {
        m_present = present;
    }
    void set_read_only(bool ro) noexcept
    {
        m_read_only = ro;
    }
    void set_cancel_immediate(bool immediate) noexcept
    {
        m_cancel_immediate = immediate;
    }

    /// Fail the Nth upcoming poll completion (1 = very next DMA completion).
    void inject_poll_error_on_op(uint32_t op_number, core::error err) noexcept
    {
        m_fail_op_countdown = op_number;
        m_fail_err = err;
    }

    /// Return `queue_full` once on the next `submit_*()` call to exercise retry/yield.
    void inject_transient_queue_full_once() noexcept
    {
        m_transient_queue_full = true;
    }

    [[nodiscard]] uint32_t sync_count() const noexcept
    {
        return m_sync_count;
    }
    [[nodiscard]] uint32_t submit_write_count() const noexcept
    {
        return m_submit_write_count;
    }
    [[nodiscard]] uint32_t submit_read_count() const noexcept
    {
        return m_submit_read_count;
    }
    [[nodiscard]] uint32_t stalls_triggered() const noexcept
    {
        return m_stalls_triggered;
    }

    block::block_device_info info() const noexcept override
    {
        block::block_device_info bi{};
        bi.sector_count =
            (m_sector_size > 0U) ? (static_cast<uint64_t>(m_backing.size()) / m_sector_size) : 0U;
        bi.sector_size = m_sector_size;
        bi.physical_sector_size = m_sector_size;
        bi.dma_alignment_bytes = 4U;
        bi.max_transfer_sectors = m_max_chunk;
        bi.read_only = m_read_only;
        return bi;
    }

    bool is_present() const noexcept override
    {
        return m_present;
    }

    core::error submit_read(uint64_t lba, uint32_t count, std::span<uint8_t> out,
                            block::async_io_token& out_token) noexcept override
    {
        if (!m_present)
        {
            return core::error::device_removed;
        }
        if (m_transient_queue_full)
        {
            m_transient_queue_full = false;
            return core::error::queue_full;
        }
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
        ++m_submit_read_count;
        out_token = block::async_io_token{m_token_id};
        return core::error::ok;
    }

    core::error submit_write(uint64_t lba, uint32_t count, std::span<const uint8_t> data,
                             block::async_io_token& out_token) noexcept override
    {
        if (!m_present)
        {
            return core::error::device_removed;
        }
        if (m_read_only)
        {
            return core::error::read_only;
        }
        if (m_transient_queue_full)
        {
            m_transient_queue_full = false;
            return core::error::queue_full;
        }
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
        ++m_submit_write_count;
        out_token = block::async_io_token{m_token_id};
        return core::error::ok;
    }

    core::error submit_sync(block::async_io_token& out_token) noexcept override
    {
        if (!m_present)
        {
            return core::error::device_removed;
        }
        if (m_active)
        {
            return core::error::busy;
        }
        m_active = true;
        m_kind = op_kind::sync;
        m_count = 0U;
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

        if (!m_present)
        {
            return core::async_result{core::async_status::failed, core::error::device_removed, 0U};
        }

        if (m_fail_op_countdown > 0U)
        {
            --m_fail_op_countdown;
            if (m_fail_op_countdown == 0U)
            {
                return core::async_result{core::async_status::failed, m_fail_err, 0U};
            }
        }

        const std::size_t bytes =
            static_cast<std::size_t>(m_count) * static_cast<std::size_t>(m_sector_size);
        const std::size_t byte_off =
            static_cast<std::size_t>(m_lba) * static_cast<std::size_t>(m_sector_size);
        if (m_kind == op_kind::read)
        {
            std::memcpy(m_read_dst.data(), m_backing.data() + byte_off, bytes);
            return core::async_result{core::async_status::completed, core::error::ok, bytes};
        }
        if (m_kind == op_kind::write)
        {
            std::memcpy(m_backing.data() + byte_off, m_write_src.data(), bytes);
            return core::async_result{core::async_status::completed, core::error::ok, bytes};
        }
        ++m_sync_count;
        return core::async_result{core::async_status::completed, core::error::ok, 0U};
    }

    core::error cancel(block::async_io_token token) noexcept override
    {
        if (!m_active || token.id != m_token_id)
        {
            return core::error::invalid_argument;
        }
        if (m_cancel_immediate)
        {
            m_active = false;
            return core::error::ok;
        }
        return core::error::busy;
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
            ++m_stalls_triggered;
            return s;
        }
        return m_default_latency_us;
    }

    std::span<uint8_t> m_backing{};
    uint32_t m_sector_size{512U};
    uint32_t m_max_chunk{4U};
    uint64_t m_default_latency_us{200U};
    uint64_t m_next_stall_us{0U};
    uint64_t m_now_us{0U};
    uint64_t m_done_us{0U};
    bool m_present{true};
    bool m_read_only{false};
    bool m_cancel_immediate{false};
    bool m_transient_queue_full{false};
    bool m_active{false};
    op_kind m_kind{op_kind::read};
    uint64_t m_lba{0U};
    uint32_t m_count{0U};
    std::span<uint8_t> m_read_dst{};
    std::span<const uint8_t> m_write_src{};
    uint32_t m_token_id{0U};
    uint32_t m_next_token{0U};
    uint32_t m_fail_op_countdown{0U};
    core::error m_fail_err{core::error::io_error};
    uint32_t m_sync_count{0U};
    uint32_t m_submit_write_count{0U};
    uint32_t m_submit_read_count{0U};
    uint32_t m_stalls_triggered{0U};
};

TEST(AsyncExtentFile, MultiExtentNonContiguousReadWriteAndPartialOffset)
{
    std::vector<uint8_t> disk_mem(1024U * 512U, 0x00U);
    sim_async_dma_device dev(disk_mem, 512U, /*max_chunk_sectors=*/3U, /*dma_latency_us=*/250U);

    // Non-contiguous, out-of-order extents (including a zero-sector extent to test skipping).
    const std::array<block_extent, 5U> extents{{
        {200U, 6U},
        {0U, 0U},
        {16U, 10U},
        {500U, 5U},
        {64U, 11U},
    }};
    // Total logical size = 6 + 0 + 10 + 5 + 11 = 32 sectors = 16,384 bytes.
    async_extent_file file(dev, extents);
    ASSERT_EQ(file.total_sectors(), 32U);
    ASSERT_EQ(file.capacity_bytes(), 32U * 512U);

    // Alignment and bounds validation checks.
    std::array<uint8_t, 512U> tiny{};
    EXPECT_EQ(file.start_read(128U, tiny), core::error::alignment_error);
    EXPECT_EQ(file.start_read(0U, std::span<uint8_t>(tiny.data(), 100U)),
              core::error::alignment_error);
    EXPECT_EQ(file.start_read(32U * 512U, tiny), core::error::out_of_range);

    // Prepare 16 KiB deterministic pattern.
    std::vector<uint8_t> write_buf(32U * 512U, 0U);
    for (std::size_t i = 0U; i < write_buf.size(); ++i)
    {
        write_buf[i] = static_cast<uint8_t>((i * 13U + 0x37U) & 0xFFU);
    }

    dev.inject_transient_queue_full_once();
    ASSERT_EQ(file.start_write(0U, write_buf, /*durable_sync=*/true), core::error::ok);
    EXPECT_EQ(file.start_read(0U, tiny), core::error::busy);

    uint64_t sim_us = 0U;
    uint32_t polls = 0U;
    core::async_result res{};
    do
    {
        dev.set_now_us(sim_us);
        res = file.poll();
        ++polls;
        sim_us += 100U;
    } while (res.status == core::async_status::pending && polls < 10000U);

    ASSERT_EQ(res.status, core::async_status::completed);
    ASSERT_EQ(res.err, core::error::ok);
    ASSERT_EQ(res.bytes_transferred, write_buf.size());
    EXPECT_FALSE(file.is_active());
    EXPECT_EQ(dev.sync_count(), 1U);
    EXPECT_GE(dev.submit_write_count(), 12U); // 32 sectors with max_chunk=3 across 4 extents

    // Verify physical placement: sentinel sectors adjacent to extents MUST remain 0x00.
    EXPECT_EQ(disk_mem[199U * 512U], 0x00U);
    EXPECT_EQ(disk_mem[206U * 512U], 0x00U);
    EXPECT_EQ(disk_mem[15U * 512U], 0x00U);
    EXPECT_EQ(disk_mem[26U * 512U], 0x00U);
    EXPECT_EQ(disk_mem[499U * 512U], 0x00U);
    EXPECT_EQ(disk_mem[505U * 512U], 0x00U);
    EXPECT_EQ(disk_mem[63U * 512U], 0x00U);
    EXPECT_EQ(disk_mem[75U * 512U], 0x00U);

    // Full multi-extent async readback & byte-for-byte comparison.
    std::vector<uint8_t> read_buf(32U * 512U, 0xEEU);
    ASSERT_EQ(file.start_read(0U, read_buf), core::error::ok);
    polls = 0U;
    do
    {
        dev.set_now_us(sim_us);
        res = file.poll();
        ++polls;
        sim_us += 100U;
    } while (res.status == core::async_status::pending && polls < 10000U);

    ASSERT_EQ(res.status, core::async_status::completed);
    ASSERT_EQ(res.bytes_transferred, read_buf.size());
    EXPECT_EQ(read_buf, write_buf);

    // Partial read starting mid-extent 0 (sector 3) and spanning across extent 2 into extent 3
    // (15 sectors = 7,680 bytes).
    const std::size_t part_off = 3U * 512U;
    const std::size_t part_len = 15U * 512U;
    std::vector<uint8_t> partial_read(part_len, 0U);
    ASSERT_EQ(file.start_read(part_off, partial_read), core::error::ok);
    polls = 0U;
    do
    {
        dev.set_now_us(sim_us);
        res = file.poll();
        ++polls;
        sim_us += 100U;
    } while (res.status == core::async_status::pending && polls < 10000U);

    ASSERT_EQ(res.status, core::async_status::completed);
    ASSERT_EQ(res.bytes_transferred, part_len);
    EXPECT_EQ(std::memcmp(partial_read.data(), write_buf.data() + part_off, part_len), 0);
}

TEST(AsyncBareMetalDaq, SingleThreaded160KiBpsAcrossTwo2Point5SecondDmaStallsZeroDrops)
{
    // ZERO OS threads, ZERO RTOS, ZERO mutexes — pure single-threaded 1 kHz bare-metal superloop!
    constexpr std::size_t k_frame_bytes = 1024U; // 2 sectors per frame
    constexpr std::size_t k_max_frames = 512U;   // 512 KiB caller-owned ring (>3.2s at 160 KiB/s)
    constexpr uint32_t k_rate_frames_per_sec = 160U; // 160 * 1024 B/s = 160 KiB/s exact
    constexpr uint32_t k_produce_ticks = 7000U;      // 7.0 seconds at 1 kHz (1 ms/tick)
    constexpr uint64_t k_expected_frames = 1120U; // 7.0s * 160 frames/s = 1,120 frames = 1,120 KiB

    // 4 MiB simulated flash/SD/NVMe media with fragmented non-contiguous extent layout.
    std::vector<uint8_t> disk_mem(8192U * 512U, 0x00U);
    // Max 16 sectors (8 KiB) per DMA burst, 300 us/burst (~26 MiB/s when not stalled).
    sim_async_dma_device dev(disk_mem, 512U, /*max_chunk_sectors=*/16U, /*dma_latency_us=*/300U);

    // 6 non-contiguous extents totaling 2,560 sectors = 1,280 KiB (more than 1,120 KiB stream).
    const std::array<block_extent, 6U> extents{{
        {100U, 400U},
        {1200U, 500U},
        {3000U, 360U},
        {700U, 400U},
        {5000U, 500U},
        {2100U, 400U},
    }};

    // Allocate recorder via unique_ptr in test harness only to avoid large stack frame in ASan;
    // the recorder itself performs ZERO dynamic allocation internally.
    using daq_recorder_t = async_bare_metal_daq_recorder<k_max_frames, k_frame_bytes>;
    auto recorder = std::make_unique<daq_recorder_t>();
    ASSERT_EQ(recorder->attach(dev, extents), core::error::ok);
    recorder->set_max_batch_frames(32U); // Up to 32 KiB contiguous DMA batch per extent_file write

    uint64_t sim_us = 0U;
    uint32_t control_ticks = 0U;
    uint32_t rate_accum = 0U;
    uint64_t seq = 0U;
    uint32_t expected_stream_crc = 0U;
    bool stall1_armed = false;
    bool stall2_armed = false;
    bool sync_requested = false;

    // Single-threaded 1 kHz (1,000 us/tick) bare-metal superloop!
    while (control_ticks < k_produce_ticks || !recorder->is_idle())
    {
        dev.set_now_us(sim_us);
        ++control_ticks;

        // Arm TWO independent 2.5-second (2,500,000 us) simulated DMA stalls mid-stream!
        if (!stall1_armed && sim_us >= 500000ULL)
        {
            dev.arm_next_stall_us(2500000ULL);
            stall1_armed = true;
        }
        if (!stall2_armed && sim_us >= 3800000ULL)
        {
            dev.arm_next_stall_us(2500000ULL);
            stall2_armed = true;
        }

        // 1. 160 KiB/s sensor producer: write directly into zero-copy ring lease!
        if (control_ticks <= k_produce_ticks)
        {
            rate_accum += k_rate_frames_per_sec;
            while (rate_accum >= 1000U)
            {
                rate_accum -= 1000U;
                daq_recorder_t::frame_lease lease{};
                ASSERT_EQ(recorder->acquire_frame_lease(lease), core::error::ok)
                    << "Unexpected drop at tick " << control_ticks;
                ASSERT_TRUE(lease.valid());
                ASSERT_EQ(lease.data.size(), k_frame_bytes);

                // Populate frame: [seq:8][sim_us:8][payload:1004][crc32:4]
                std::memcpy(lease.data.data(), &seq, sizeof(seq));
                std::memcpy(lease.data.data() + 8U, &sim_us, sizeof(sim_us));
                for (std::size_t j = 16U; j < k_frame_bytes - 4U; ++j)
                {
                    lease.data[j] = static_cast<uint8_t>(((seq * 31U) + (j * 17U) + 0x5AU) & 0xFFU);
                }
                const uint32_t frame_crc =
                    core::crc32_ieee(lease.data.subspan(0U, k_frame_bytes - 4U));
                std::memcpy(lease.data.data() + k_frame_bytes - 4U, &frame_crc, sizeof(frame_crc));

                expected_stream_crc = core::crc32_ieee_update(expected_stream_crc, lease.data);
                ASSERT_EQ(recorder->commit_frame_lease(lease), core::error::ok);
                ++seq;
            }
        }
        else if (!sync_requested)
        {
            recorder->request_sync();
            sync_requested = true;
        }

        // 2. Drive resumable async storage recorder non-blockingly on the SAME single thread!
        const core::async_result r = recorder->poll();
        ASSERT_NE(r.status, core::async_status::failed)
            << "Recorder failed with error: " << core::to_string(r.err);
        ASSERT_NE(r.status, core::async_status::cancelled);

        sim_us += 1000ULL; // 1 ms bare-metal superloop tick
        ASSERT_LT(control_ticks, 20000U) << "Superloop exceeded safety bound";
    }

    const daq_recorder_stats st = recorder->stats();
    EXPECT_EQ(st.dropped_frames, 0U);
    EXPECT_EQ(st.committed_frames, k_expected_frames);
    EXPECT_EQ(st.written_frames, k_expected_frames);
    EXPECT_EQ(st.bytes_written, k_expected_frames * k_frame_bytes);
    EXPECT_EQ(st.queued_frames, 0U);
    EXPECT_GE(st.high_watermark_frames, 350U); // Proves ring absorbed 2.5s stalls (~400 frames)
    EXPECT_GT(control_ticks, 5000U);           // >5,000 unimpeded bare-metal control ticks!
    EXPECT_EQ(dev.stalls_triggered(), 2U);     // Both 2.5-second DMA stalls actually occurred!
    EXPECT_GE(dev.sync_count(), 1U);           // Final durable sync executed!

    // Read back the entire 1,120 KiB recording via async_extent_file and verify 100% CRC32!
    async_extent_file reader(dev, extents);
    std::vector<uint8_t> readback(k_expected_frames * k_frame_bytes, 0U);
    ASSERT_EQ(reader.start_read(0U, readback), core::error::ok);
    core::async_result rr{};
    uint32_t read_polls = 0U;
    do
    {
        dev.set_now_us(sim_us);
        rr = reader.poll();
        sim_us += 1000ULL;
        ++read_polls;
    } while (rr.status == core::async_status::pending && read_polls < 20000U);

    ASSERT_EQ(rr.status, core::async_status::completed);
    ASSERT_EQ(rr.bytes_transferred, readback.size());

    const uint32_t actual_stream_crc = core::crc32_ieee(readback);
    EXPECT_EQ(actual_stream_crc, expected_stream_crc);

    // Verify every single frame's sequence number and per-frame CRC32.
    for (uint64_t f = 0U; f < k_expected_frames; ++f)
    {
        const std::span<const uint8_t> frame(readback.data() + f * k_frame_bytes, k_frame_bytes);
        uint64_t read_seq = 0U;
        uint32_t stored_crc = 0U;
        std::memcpy(&read_seq, frame.data(), sizeof(read_seq));
        std::memcpy(&stored_crc, frame.data() + k_frame_bytes - 4U, sizeof(stored_crc));
        ASSERT_EQ(read_seq, f);
        ASSERT_EQ(stored_crc, core::crc32_ieee(frame.subspan(0U, k_frame_bytes - 4U)));
    }
}

TEST(AsyncExtentFile, MidExtentCancellationErrorPropagationAndQueueFullBackpressure)
{
    std::vector<uint8_t> disk_mem(256U * 512U, 0x00U);
    sim_async_dma_device dev(disk_mem, 512U, /*max_chunk_sectors=*/2U, /*dma_latency_us=*/300U);
    const std::array<block_extent, 3U> extents{{
        {10U, 4U},
        {50U, 4U},
        {90U, 4U},
    }};

    // 1. Immediate cancellation before first poll() (no DMA in flight).
    async_extent_file file(dev, extents);
    std::array<uint8_t, 12U * 512U> payload{};
    payload.fill(0xA5U);
    ASSERT_EQ(file.start_write(0U, payload, false), core::error::ok);
    EXPECT_EQ(file.request_cancel(), core::error::ok);
    EXPECT_FALSE(file.is_active());

    // 2. Mid-extent deferred cancellation while DMA burst is active.
    dev.set_now_us(0U);
    ASSERT_EQ(file.start_write(0U, payload, false), core::error::ok);
    // First poll() submits chunk 0 (2 sectors at LBA 10).
    EXPECT_EQ(file.poll().status, core::async_status::pending);
    // Hardware DMA burst is active -> cancel returns busy.
    EXPECT_EQ(file.request_cancel(), core::error::busy);
    // Advance virtual clock so chunk 0 finishes; state machine cancels cleanly before chunk 1.
    dev.set_now_us(500U);
    const core::async_result cancel_res = file.poll();
    EXPECT_EQ(cancel_res.status, core::async_status::cancelled);
    EXPECT_EQ(cancel_res.err, core::error::cancelled);
    EXPECT_EQ(cancel_res.bytes_transferred, 2U * 512U);
    EXPECT_FALSE(file.is_active());
    // Extent 1 (LBA 50) must NOT have been touched.
    EXPECT_EQ(disk_mem[50U * 512U], 0x00U);

    // 3. Error propagation: io_error injected on 3rd DMA burst (inside extent 1).
    dev.set_now_us(1000U);
    dev.inject_poll_error_on_op(3U, core::error::io_error);
    ASSERT_EQ(file.start_write(0U, payload, false), core::error::ok);
    core::async_result err_res{};
    uint64_t sim_us = 1000U;
    do
    {
        dev.set_now_us(sim_us);
        err_res = file.poll();
        sim_us += 200U;
    } while (err_res.status == core::async_status::pending);
    EXPECT_EQ(err_res.status, core::async_status::failed);
    EXPECT_EQ(err_res.err, core::error::io_error);
    EXPECT_EQ(err_res.bytes_transferred, 4U * 512U); // Extent 0 completed before extent 1 failed
    EXPECT_FALSE(file.is_active());

    // 4. Error propagation: surprise device_removed mid-transfer.
    ASSERT_EQ(file.start_read(0U, payload), core::error::ok);
    dev.set_now_us(sim_us);
    EXPECT_EQ(file.poll().status, core::async_status::pending); // submits chunk 0
    dev.set_present(false);
    sim_us += 500U;
    dev.set_now_us(sim_us);
    const core::async_result rm_res = file.poll();
    EXPECT_EQ(rm_res.status, core::async_status::failed);
    EXPECT_EQ(rm_res.err, core::error::device_removed);
    EXPECT_FALSE(file.is_active());

    // Restore device presence for backpressure test.
    dev.set_present(true);

    // 5. Undersized ring buffer -> deterministic `queue_full` backpressure & recovery!
    async_bare_metal_daq_recorder<4U, 512U> tiny_rec;
    ASSERT_EQ(tiny_rec.attach(dev, extents), core::error::ok);
    dev.arm_next_stall_us(2500000ULL); // 2.5s DMA stall

    std::array<uint8_t, 512U> frame{};
    frame.fill(0x3CU);

    // Push 1st frame and kick off DMA (which stalls for 2.5s).
    ASSERT_EQ(tiny_rec.push_frame(frame), core::error::ok);
    dev.set_now_us(sim_us);
    EXPECT_EQ(tiny_rec.poll().status, core::async_status::pending);

    // Fill remaining 3 ring slots while stalled.
    ASSERT_EQ(tiny_rec.push_frame(frame), core::error::ok);
    ASSERT_EQ(tiny_rec.push_frame(frame), core::error::ok);
    ASSERT_EQ(tiny_rec.push_frame(frame), core::error::ok);

    // Ring is now saturated (4/4 frames): next 2 pushes MUST return `queue_full`!
    EXPECT_EQ(tiny_rec.push_frame(frame), core::error::queue_full);
    EXPECT_EQ(tiny_rec.push_frame(frame), core::error::queue_full);
    EXPECT_EQ(tiny_rec.stats().dropped_frames, 2U);
    EXPECT_EQ(tiny_rec.stats().queued_frames, 4U);

    // Advance virtual clock past the 2.5s stall and drain all 4 queued frames.
    sim_us += 2600000ULL;
    for (uint32_t i = 0U; i < 100U && !tiny_rec.is_idle(); ++i)
    {
        dev.set_now_us(sim_us);
        const core::async_result pr = tiny_rec.poll();
        ASSERT_NE(pr.status, core::async_status::failed);
        sim_us += 500U;
    }
    EXPECT_TRUE(tiny_rec.is_idle());
    EXPECT_EQ(tiny_rec.stats().written_frames, 4U);
    EXPECT_EQ(tiny_rec.stats().dropped_frames, 2U);

    // Ring now accepts new frames again cleanly!
    EXPECT_EQ(tiny_rec.push_frame(frame), core::error::ok);

    // Verify recorder propagates `device_removed` cleanly on active write.
    dev.set_now_us(sim_us);
    EXPECT_EQ(tiny_rec.poll().status, core::async_status::pending);
    dev.set_present(false);
    sim_us += 500U;
    dev.set_now_us(sim_us);
    const core::async_result rec_rm = tiny_rec.poll();
    EXPECT_EQ(rec_rm.status, core::async_status::failed);
    EXPECT_EQ(rec_rm.err, core::error::device_removed);
    EXPECT_EQ(tiny_rec.stats().last_error, core::error::device_removed);
}

TEST(AsyncGrowingExtentFile, DynamicGrowthAcross12ExtentsIn4SlotRingWatermarkAndExhaustion)
{
    std::vector<uint8_t> disk_mem(2048U * 512U, 0x00U);
    sim_async_dma_device dev(disk_mem, 512U, /*max_chunk_sectors=*/3U, /*dma_latency_us=*/200U);

    // 12 non-contiguous, out-of-order extents (total = 84 sectors = 43,008 bytes).
    // Note: each extent is surrounded by untouched sentinel sectors.
    const std::array<block_extent, 12U> all_extents{{
        {20U, 6U},
        {200U, 8U},
        {50U, 4U},
        {410U, 10U},
        {90U, 6U},
        {600U, 8U},
        {130U, 6U},
        {750U, 8U},
        {300U, 4U},
        {900U, 10U},
        {1100U, 6U},
        {1400U, 8U},
    }};
    constexpr std::size_t k_total_sectors = 84U;
    constexpr std::size_t k_total_bytes = k_total_sectors * 512U;

    std::vector<uint8_t> write_buf(k_total_bytes, 0U);
    for (std::size_t i = 0U; i < write_buf.size(); ++i)
    {
        write_buf[i] = static_cast<uint8_t>(((i * 29U) + 0x1DU) & 0xFFU);
    }

    // Small 4-slot circular extent ring! Must reclaim consumed extents in O(1) to stream 12.
    async_growing_extent_file<4U> file;
    ASSERT_EQ(file.attach(dev), core::error::ok);
    EXPECT_TRUE(file.needs_prealloc(4096U));
    EXPECT_EQ(file.remaining_bytes(), 0U);

    // Empty ring rejects non-empty append immediately with `no_space`.
    EXPECT_EQ(file.start_append(std::span<const uint8_t>(write_buf.data(), 512U)),
              core::error::no_space);

    // Seed initial 4 extents -> ring is now full.
    std::size_t next_ext_idx = 0U;
    for (std::size_t i = 0U; i < 4U; ++i)
    {
        ASSERT_EQ(file.push_extent(all_extents[next_ext_idx++]), core::error::ok);
    }
    EXPECT_TRUE(file.extent_ring().full());
    // 5th push while ring is full returns `queue_full` cleanly.
    EXPECT_EQ(file.push_extent(all_extents[next_ext_idx]), core::error::queue_full);
    EXPECT_FALSE(file.needs_prealloc(4096U));

    // Start ONE continuous 42 KiB append across all 12 extents (larger than the 4-slot ring!).
    // While DMA is actively running, the low-watermark check feeds remaining extents dynamically!
    ASSERT_EQ(file.start_append(write_buf, /*durable_sync=*/true), core::error::ok);

    uint64_t sim_us = 0U;
    uint32_t polls = 0U;
    uint32_t pushed_while_active = 0U;
    core::async_result res{};
    do
    {
        dev.set_now_us(sim_us);
        res = file.poll();

        // Background/superloop pre-allocator checks low watermark while stream is active!
        while (next_ext_idx < all_extents.size() && file.needs_prealloc(8U * 1024U) &&
               !file.extent_ring().full())
        {
            const bool was_active = file.is_active();
            ASSERT_EQ(file.push_extent(all_extents[next_ext_idx]), core::error::ok);
            if (was_active)
            {
                ++pushed_while_active;
            }
            ++next_ext_idx;
        }

        sim_us += 100U;
        ++polls;
    } while (res.status == core::async_status::pending && polls < 50000U);

    ASSERT_EQ(res.status, core::async_status::completed);
    ASSERT_EQ(res.err, core::error::ok);
    ASSERT_EQ(res.bytes_transferred, k_total_bytes);
    EXPECT_EQ(next_ext_idx, all_extents.size());
    EXPECT_GT(pushed_while_active, 0U);
    EXPECT_TRUE(file.extent_ring().empty());
    EXPECT_EQ(file.extent_ring().total_extents_pushed(), 12U);
    EXPECT_EQ(file.extent_ring().total_extents_reclaimed(), 12U);
    EXPECT_EQ(file.remaining_bytes(), 0U);
    EXPECT_EQ(file.bytes_written(), k_total_bytes);
    EXPECT_EQ(dev.sync_count(), 1U);

    // Verify adjacent sentinel sectors around every extent remain 0x00.
    for (const block_extent& ext : all_extents)
    {
        EXPECT_EQ(disk_mem[(ext.start_lba - 1U) * 512U], 0x00U);
        EXPECT_EQ(disk_mem[(ext.start_lba + ext.sector_count) * 512U], 0x00U);
    }

    // Read back all 12 extents via `async_extent_file` and verify 100% byte-for-byte equality!
    async_extent_file reader(dev, all_extents);
    std::vector<uint8_t> read_buf(k_total_bytes, 0xEEU);
    ASSERT_EQ(reader.start_read(0U, read_buf), core::error::ok);
    polls = 0U;
    do
    {
        dev.set_now_us(sim_us);
        res = reader.poll();
        sim_us += 100U;
        ++polls;
    } while (res.status == core::async_status::pending && polls < 50000U);

    ASSERT_EQ(res.status, core::async_status::completed);
    ASSERT_EQ(res.bytes_transferred, k_total_bytes);
    EXPECT_EQ(read_buf, write_buf);

    // Mid-transfer ring exhaustion test: push only 2 sectors, request 6 sectors without refilling.
    // Must write the 2 sectors cleanly without corrupting DMA and fail with `no_space`.
    ASSERT_EQ(file.push_extent(block_extent{1600U, 2U}), core::error::ok);
    std::array<uint8_t, 6U * 512U> overrun_buf{};
    overrun_buf.fill(0x5CU);
    ASSERT_EQ(file.start_append(overrun_buf, false), core::error::ok);
    polls = 0U;
    do
    {
        dev.set_now_us(sim_us);
        res = file.poll();
        sim_us += 100U;
        ++polls;
    } while (res.status == core::async_status::pending && polls < 10000U);

    EXPECT_EQ(res.status, core::async_status::failed);
    EXPECT_EQ(res.err, core::error::no_space);
    EXPECT_EQ(res.bytes_transferred, 2U * 512U);
    EXPECT_FALSE(file.is_active());
    EXPECT_EQ(disk_mem[1599U * 512U], 0x00U);
    EXPECT_EQ(disk_mem[1600U * 512U], 0x5CU);
    EXPECT_EQ(disk_mem[1602U * 512U], 0x00U);
}

TEST(AsyncBareMetalDaq, Continuous160KiBpsABRotationAcrossFourFilesAndTwo2Point5SecondStalls)
{
    // Pure single-threaded 1 kHz bare-metal superloop: 160 KiB/s across 4 rotated files
    // (256 KiB each = 1 MiB total = 1,024 frames of 1 KiB) with TWO 2.5s DMA stalls overlapping
    // rotation boundaries -> ZERO dropped frames, 100% per-file CRC32 & readback integrity!
    constexpr std::size_t k_frame_bytes = 1024U; // 2 sectors per frame
    constexpr std::size_t k_max_frames = 512U;   // 512 KiB ring (>3.2s buffer at 160 KiB/s)
    constexpr uint32_t k_rate_frames_per_sec = 160U;
    constexpr uint64_t k_file_frames = 256U;
    constexpr uint64_t k_file_bytes = k_file_frames * k_frame_bytes; // 256 KiB per file
    constexpr std::size_t k_num_files = 4U;
    constexpr uint64_t k_total_frames = k_file_frames * k_num_files; // 1,024 frames = 1 MiB

    // 4 MiB simulated flash/SD/NVMe media.
    std::vector<uint8_t> disk_mem(8192U * 512U, 0x00U);
    sim_async_dma_device dev(disk_mem, 512U, /*max_chunk_sectors=*/16U, /*dma_latency_us=*/300U);

    // 4 distinct non-contiguous multi-extent files, each 512 sectors = 256 KiB.
    const std::array<std::array<block_extent, 2U>, k_num_files> file_extents{{
        {{block_extent{100U, 200U}, block_extent{1000U, 312U}}},
        {{block_extent{2000U, 256U}, block_extent{3100U, 256U}}},
        {{block_extent{4000U, 300U}, block_extent{5200U, 212U}}},
        {{block_extent{6000U, 128U}, block_extent{7000U, 384U}}},
    }};

    using daq_recorder_t = async_bare_metal_daq_recorder<k_max_frames, k_frame_bytes>;
    auto recorder = std::make_unique<daq_recorder_t>();
    ASSERT_EQ(recorder->attach_rotating(dev, file_extents[0U], k_file_bytes, /*generation_id=*/1U),
              core::error::ok);
    recorder->set_max_batch_frames(32U);

    // Pre-stage file 1 (generation 2) before streaming starts.
    ASSERT_EQ(recorder->stage_next_rotation_file(file_extents[1U], k_file_bytes, 2U),
              core::error::ok);
    std::size_t next_stage_file_idx = 2U;

    std::array<uint32_t, k_num_files> expected_file_crc{};
    std::array<completed_rotation_info, k_num_files - 1U> retired_records{};
    std::size_t retired_count = 0U;

    uint64_t sim_us = 0U;
    uint32_t control_ticks = 0U;
    uint32_t rate_accum = 0U;
    uint64_t seq = 0U;
    bool stall1_armed = false;
    bool stall2_armed = false;
    bool final_sync_requested = false;

    while (seq < k_total_frames || !recorder->is_idle())
    {
        dev.set_now_us(sim_us);
        ++control_ticks;

        // Arm TWO 2.5-second DMA stalls overlapping File 0->1 (~1.58s) and File 2->3 (~4.78s)!
        if (!stall1_armed && sim_us >= 1580000ULL)
        {
            dev.arm_next_stall_us(2500000ULL);
            stall1_armed = true;
        }
        if (!stall2_armed && sim_us >= 4780000ULL)
        {
            dev.arm_next_stall_us(2500000ULL);
            stall2_armed = true;
        }

        // 1. 160 KiB/s sensor producer into zero-copy ring leases.
        if (seq < k_total_frames)
        {
            rate_accum += k_rate_frames_per_sec;
            while (rate_accum >= 1000U && seq < k_total_frames)
            {
                rate_accum -= 1000U;
                daq_recorder_t::frame_lease lease{};
                ASSERT_EQ(recorder->acquire_frame_lease(lease), core::error::ok)
                    << "Unexpected drop at tick " << control_ticks << " seq " << seq;

                std::memcpy(lease.data.data(), &seq, sizeof(seq));
                std::memcpy(lease.data.data() + 8U, &sim_us, sizeof(sim_us));
                for (std::size_t j = 16U; j < k_frame_bytes - 4U; ++j)
                {
                    lease.data[j] = static_cast<uint8_t>(((seq * 37U) + (j * 13U) + 0xA5U) & 0xFFU);
                }
                const uint32_t frame_crc =
                    core::crc32_ieee(lease.data.subspan(0U, k_frame_bytes - 4U));
                std::memcpy(lease.data.data() + k_frame_bytes - 4U, &frame_crc, sizeof(frame_crc));

                const std::size_t file_idx = static_cast<std::size_t>(seq / k_file_frames);
                expected_file_crc[file_idx] =
                    core::crc32_ieee_update(expected_file_crc[file_idx], lease.data);
                ASSERT_EQ(recorder->commit_frame_lease(lease), core::error::ok);
                ++seq;
            }
        }
        else if (!final_sync_requested)
        {
            recorder->request_sync();
            final_sync_requested = true;
        }

        // 2. Drive resumable async recorder non-blockingly on the SAME single thread!
        const core::async_result r = recorder->poll();
        ASSERT_NE(r.status, core::async_status::failed)
            << "Recorder failed with error: " << core::to_string(r.err);
        ASSERT_NE(r.status, core::async_status::cancelled);

        // 3. Asynchronous metadata hook: consume retired file record & stage next standby file!
        completed_rotation_info rot_info{};
        while (recorder->take_completed_rotation(rot_info))
        {
            ASSERT_LT(retired_count, retired_records.size());
            retired_records[retired_count++] = rot_info;
            if (next_stage_file_idx < k_num_files)
            {
                const uint32_t next_gen = static_cast<uint32_t>(next_stage_file_idx + 1U);
                ASSERT_EQ(recorder->stage_next_rotation_file(file_extents[next_stage_file_idx],
                                                             k_file_bytes, next_gen),
                          core::error::ok);
                ++next_stage_file_idx;
            }
        }

        sim_us += 1000ULL; // 1 ms bare-metal tick
        ASSERT_LT(control_ticks, 25000U) << "Superloop exceeded safety bound";
    }

    const daq_recorder_stats st = recorder->stats();
    EXPECT_EQ(st.dropped_frames, 0U);
    EXPECT_EQ(st.frames_dropped_overrun, 0U);
    EXPECT_EQ(st.committed_frames, k_total_frames);
    EXPECT_EQ(st.written_frames, k_total_frames);
    EXPECT_EQ(st.bytes_written, k_total_frames * k_frame_bytes);
    EXPECT_EQ(st.queued_frames, 0U);
    EXPECT_EQ(st.rotations_completed, 3U);
    EXPECT_EQ(st.rotations_deferred_no_standby, 0U);
    EXPECT_GE(st.max_pending_frames, 350U); // Proves ring absorbed 2.5s stalls across rotations
    EXPECT_EQ(dev.stalls_triggered(), 2U);
    EXPECT_GE(dev.sync_count(), 4U); // 3 rotation syncs + final sync

    // Verify retired rotation metadata records for files 0, 1, 2.
    ASSERT_EQ(retired_count, 3U);
    for (std::size_t i = 0U; i < 3U; ++i)
    {
        EXPECT_EQ(retired_records[i].status, core::error::ok);
        EXPECT_EQ(retired_records[i].generation_id, static_cast<uint32_t>(i + 1U));
        EXPECT_EQ(retired_records[i].bytes_written, k_file_bytes);
        EXPECT_EQ(retired_records[i].frames_written, k_file_frames);
        EXPECT_EQ(retired_records[i].crc32, expected_file_crc[i]);
    }
    // Verify active (4th) file metadata.
    EXPECT_EQ(recorder->active_generation_id(), 4U);
    EXPECT_EQ(recorder->active_file_bytes_written(), k_file_bytes);
    EXPECT_EQ(recorder->active_file_frames_written(), k_file_frames);
    EXPECT_EQ(recorder->active_file_crc32(), expected_file_crc[3U]);

    // Read back all 4 rotated files independently via `async_extent_file` and verify 100% CRC32
    // and every single frame's sequence number!
    for (std::size_t fidx = 0U; fidx < k_num_files; ++fidx)
    {
        async_extent_file reader(dev, file_extents[fidx]);
        std::vector<uint8_t> readback(k_file_bytes, 0U);
        ASSERT_EQ(reader.start_read(0U, readback), core::error::ok);
        core::async_result rr{};
        uint32_t rpolls = 0U;
        do
        {
            dev.set_now_us(sim_us);
            rr = reader.poll();
            sim_us += 500U;
            ++rpolls;
        } while (rr.status == core::async_status::pending && rpolls < 20000U);

        ASSERT_EQ(rr.status, core::async_status::completed);
        ASSERT_EQ(rr.bytes_transferred, k_file_bytes);
        EXPECT_EQ(core::crc32_ieee(readback), expected_file_crc[fidx]);

        for (uint64_t local_f = 0U; local_f < k_file_frames; ++local_f)
        {
            const std::span<const uint8_t> frame(readback.data() + local_f * k_frame_bytes,
                                                 k_frame_bytes);
            uint64_t read_seq = 0U;
            uint32_t stored_crc = 0U;
            std::memcpy(&read_seq, frame.data(), sizeof(read_seq));
            std::memcpy(&stored_crc, frame.data() + k_frame_bytes - 4U, sizeof(stored_crc));
            ASSERT_EQ(read_seq, fidx * k_file_frames + local_f);
            ASSERT_EQ(stored_crc, core::crc32_ieee(frame.subspan(0U, k_frame_bytes - 4U)));
        }
    }
}

TEST(AsyncBareMetalDaq, DeferredRotationNoStandbyRecoveryManualRotateAndCancel)
{
    std::vector<uint8_t> disk_mem(512U * 512U, 0x00U);
    sim_async_dma_device dev(disk_mem, 512U, /*max_chunk_sectors=*/2U, /*dma_latency_us=*/300U);

    const std::array<block_extent, 1U> ext_a{{block_extent{10U, 4U}}};  // 2 KiB = 4 frames
    const std::array<block_extent, 1U> ext_b{{block_extent{60U, 8U}}};  // 4 KiB = 8 frames
    const std::array<block_extent, 1U> ext_c{{block_extent{120U, 8U}}}; // 4 KiB = 8 frames

    async_bare_metal_daq_recorder<4U, 512U> rec;
    ASSERT_EQ(rec.attach_rotating(dev, ext_a, 4U * 512U, /*generation_id=*/10U), core::error::ok);

    auto make_frame = [](uint8_t tag)
    {
        std::array<uint8_t, 512U> f{};
        f.fill(tag);
        return f;
    };

    // 1. Fill file A completely (4 frames) with NO standby staged.
    uint64_t sim_us = 0U;
    uint32_t expected_crc_a = 0U;
    for (uint8_t i = 0U; i < 4U; ++i)
    {
        const auto f = make_frame(static_cast<uint8_t>(0x10U + i));
        expected_crc_a = core::crc32_ieee_update(expected_crc_a, f);
        ASSERT_EQ(rec.push_frame(f), core::error::ok);
    }
    for (uint32_t i = 0U; i < 100U && !rec.is_idle(); ++i)
    {
        dev.set_now_us(sim_us);
        ASSERT_NE(rec.poll().status, core::async_status::failed);
        sim_us += 200U;
    }
    EXPECT_TRUE(rec.is_idle());
    EXPECT_EQ(rec.active_file_frames_written(), 4U);

    // 2. Push 5 more frames while file A is full and NO standby is staged:
    //    - 4 fit in the ring buffer
    //    - 5th triggers deterministic `queue_full` overrun counter
    uint32_t expected_crc_b = 0U;
    for (uint8_t i = 0U; i < 4U; ++i)
    {
        const auto f = make_frame(static_cast<uint8_t>(0x20U + i));
        expected_crc_b = core::crc32_ieee_update(expected_crc_b, f);
        ASSERT_EQ(rec.push_frame(f), core::error::ok);
    }
    EXPECT_EQ(rec.push_frame(make_frame(0xFFU)), core::error::queue_full);
    EXPECT_EQ(rec.stats().dropped_frames, 1U);
    EXPECT_EQ(rec.stats().frames_dropped_overrun, 1U);

    // Polling with no standby reports `no_space` and increments `rotations_deferred_no_standby`
    // once (not repeated on every tick).
    dev.set_now_us(sim_us);
    const core::async_result def1 = rec.poll();
    EXPECT_EQ(def1.status, core::async_status::failed);
    EXPECT_EQ(def1.err, core::error::no_space);
    EXPECT_EQ(rec.stats().rotations_deferred_no_standby, 1U);
    const core::async_result def2 = rec.poll();
    EXPECT_EQ(def2.status, core::async_status::failed);
    EXPECT_EQ(rec.stats().rotations_deferred_no_standby, 1U);

    // 3. Recovery: stage standby file B -> recorder syncs file A, publishes gen 10, switches to
    //    file B at offset 0, and drains all 4 buffered frames cleanly!
    ASSERT_EQ(rec.stage_next_rotation_file(ext_b, 8U * 512U, /*generation_id=*/11U),
              core::error::ok);
    // Staging a second standby while one is already staged returns `busy`.
    EXPECT_EQ(rec.stage_next_rotation_file(ext_c, 8U * 512U, 12U), core::error::busy);

    for (uint32_t i = 0U; i < 200U && !rec.is_idle(); ++i)
    {
        dev.set_now_us(sim_us);
        ASSERT_NE(rec.poll().status, core::async_status::failed);
        sim_us += 200U;
    }
    EXPECT_TRUE(rec.is_idle());
    EXPECT_EQ(rec.stats().rotations_completed, 1U);
    EXPECT_EQ(rec.active_generation_id(), 11U);
    EXPECT_EQ(rec.active_file_frames_written(), 4U);
    EXPECT_EQ(rec.active_file_crc32(), expected_crc_b);

    completed_rotation_info info{};
    ASSERT_TRUE(rec.take_completed_rotation(info));
    EXPECT_EQ(info.generation_id, 10U);
    EXPECT_EQ(info.bytes_written, 4U * 512U);
    EXPECT_EQ(info.frames_written, 4U);
    EXPECT_EQ(info.crc32, expected_crc_a);
    EXPECT_EQ(info.status, core::error::ok);
    EXPECT_FALSE(rec.take_completed_rotation(info));

    // 4. Manual `request_rotate()` before file B is full + safe cancellation during rotation sync!
    ASSERT_EQ(rec.stage_next_rotation_file(ext_c, 8U * 512U, /*generation_id=*/12U),
              core::error::ok);
    rec.request_rotate();
    dev.set_now_us(sim_us);
    EXPECT_EQ(rec.poll().status, core::async_status::pending); // rotation sync in flight
    EXPECT_EQ(rec.request_cancel(), core::error::busy);        // hardware sync active
    sim_us += 500U;
    dev.set_now_us(sim_us);
    const core::async_result cres = rec.poll();
    EXPECT_EQ(cres.status, core::async_status::cancelled);
    EXPECT_EQ(cres.err, core::error::cancelled);
    EXPECT_FALSE(rec.is_active());
    EXPECT_EQ(rec.active_generation_id(), 11U); // Did not switch after cancelled sync
}

} // namespace

} // namespace atlas::vfs
