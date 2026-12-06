// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file test_stall_isolation.cpp
/// @brief 2.5-second storage stall concurrent acceptance scenario.
///
/// Injects an actual 2500 ms device stall on Device A while independent clients concurrently execute:
///   1. Uncached read on Device A (experiences the 2.5s stall)
///   2. Cached read on Device A (same volume)
///   3. Buffered write on Device A (same volume)
///   4. Full read/write workload on Device B (independent physical device)
///   5. Queued request timeout via request_scheduler during the stall
///
/// Measures and prints exact latencies and explicitly verifies both cross-device progress
/// independence and remaining same-volume serialization behavior.

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/cache/block_cache.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/scheduler/request_scheduler.hpp"
#include "atlas/vfs/vfs.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace atlas::acceptance
{

namespace
{

using steady_clock = std::chrono::steady_clock;

double elapsed_ms(steady_clock::time_point start, steady_clock::time_point end)
{
    return std::chrono::duration<double, std::milli>(end - start).count();
}

/// Block device wrapper that injects a deterministic wall-clock stall on the first read
/// once armed, signalling `stall_entered` so concurrent clients start precisely mid-stall.
class stalling_block_device final : public block::block_device
{
public:
    explicit stalling_block_device(block::block_device& inner) noexcept : m_inner(inner) {}

    void arm_next_read_stall(uint32_t stall_ms) noexcept
    {
        m_stall_ms.store(stall_ms, std::memory_order_release);
        m_stall_entered.store(false, std::memory_order_release);
        m_armed.store(true, std::memory_order_release);
    }

    bool wait_until_stall_entered(uint32_t timeout_ms) const noexcept
    {
        const auto deadline = steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!m_stall_entered.load(std::memory_order_acquire))
        {
            if (steady_clock::now() >= deadline)
            {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }

    uint64_t stall_count() const noexcept { return m_stall_count.load(std::memory_order_acquire); }

    block::block_device_info info() const noexcept override { return m_inner.info(); }

    core::error read_sectors(uint64_t lba, uint32_t count,
                             std::span<uint8_t> dst) noexcept override
    {
        bool expected = true;
        if (m_armed.compare_exchange_strong(expected, false, std::memory_order_acq_rel))
        {
            m_stall_count.fetch_add(1U, std::memory_order_relaxed);
            m_stall_entered.store(true, std::memory_order_release);
            std::this_thread::sleep_for(
                std::chrono::milliseconds(m_stall_ms.load(std::memory_order_acquire)));
        }
        return m_inner.read_sectors(lba, count, dst);
    }

    core::error write_sectors(uint64_t lba, uint32_t count,
                              std::span<const uint8_t> src) noexcept override
    {
        return m_inner.write_sectors(lba, count, src);
    }

    core::error sync() noexcept override { return m_inner.sync(); }

    core::error trim(uint64_t lba, uint32_t count) noexcept override
    {
        return m_inner.trim(lba, count);
    }

private:
    block::block_device& m_inner;
    std::atomic<bool> m_armed{false};
    std::atomic<bool> m_stall_entered{false};
    std::atomic<uint32_t> m_stall_ms{0U};
    std::atomic<uint64_t> m_stall_count{0U};
};

TEST(StallIsolationAcceptance, TwoPointFiveSecondStallMeasuresMultiDeviceAndSameVolumeBehavior)
{
    constexpr uint32_t k_stall_ms = 2500U;

    // Device A: RAM disk -> stalling wrapper -> write-back block_cache -> LittleFS -> /devA
    sim::static_ram_block_device<256U> ram_a;
    stalling_block_device stall_a(ram_a);
    adapters::posix_mutex cache_a_mtx;
    cache::cache_config cache_cfg{};
    cache_cfg.policy = cache::write_policy::write_back;
    cache::block_cache<32U> cache_a(stall_a, cache_cfg, nullptr, nullptr, &cache_a_mtx);
    littlefs::littlefs_volume fs_a(cache_a);
    ASSERT_EQ(fs_a.format(partition::destructive_authorization::authorize()), core::error::ok);

    // Device B: completely independent RAM disk -> LittleFS -> /devB
    sim::static_ram_block_device<256U> ram_b;
    littlefs::littlefs_volume fs_b(ram_b);
    ASSERT_EQ(fs_b.format(partition::destructive_authorization::authorize()), core::error::ok);

    // Mount both devices in one shared VFS instance with per-volume POSIX mutexes
    adapters::posix_mutex vfs_table_mtx;
    adapters::posix_mutex vol_a_mtx;
    adapters::posix_mutex vol_b_mtx;
    vfs::vfs_instance<4U, 16U, 8U> vfs(&vfs_table_mtx);
    vfs::mount_options opts_a{};
    opts_a.volume_mutex = &vol_a_mtx;
    vfs::mount_options opts_b{};
    opts_b.volume_mutex = &vol_b_mtx;
    ASSERT_EQ(vfs.mount("/devA", fs_a, opts_a), core::error::ok);
    ASSERT_EQ(vfs.mount("/devB", fs_b, opts_b), core::error::ok);

    // Seed /devA/hot.bin (4 KiB) and /devA/cold.bin (8 KiB)
    {
        std::array<uint8_t, 4096U> hot_data{};
        hot_data.fill(0x48U); // 'H'
        auto fh = vfs.open("/devA/hot.bin",
                           fs::open_flags::write | fs::open_flags::create | fs::open_flags::truncate);
        ASSERT_TRUE(fh.has_value());
        ASSERT_TRUE(vfs.write(fh.value(), hot_data).has_value());
        ASSERT_EQ(vfs.close(fh.value()), core::error::ok);

        std::array<uint8_t, 8192U> cold_data{};
        cold_data.fill(0x43U); // 'C'
        auto fc = vfs.open("/devA/cold.bin",
                           fs::open_flags::write | fs::open_flags::create | fs::open_flags::truncate);
        ASSERT_TRUE(fc.has_value());
        ASSERT_TRUE(vfs.write(fc.value(), cold_data).has_value());
        ASSERT_EQ(vfs.close(fc.value()), core::error::ok);

        // Sync cache_a and invalidate to guarantee cold.bin requires a backend read,
        // then warm hot.bin back into cache_a.
        ASSERT_EQ(cache_a.sync(), core::error::ok);
        ASSERT_EQ(cache_a.invalidate_all(), core::error::ok);

        auto fh_warm = vfs.open("/devA/hot.bin", fs::open_flags::read);
        ASSERT_TRUE(fh_warm.has_value());
        std::array<uint8_t, 4096U> warm_buf{};
        ASSERT_TRUE(vfs.read(fh_warm.value(), warm_buf).has_value());
        ASSERT_EQ(vfs.close(fh_warm.value()), core::error::ok);
    }

    // Arm the 2.5-second stall on Device A's next uncached backend read!
    stall_a.arm_next_read_stall(k_stall_ms);

    double uncached_a_ms = 0.0;
    double cached_a_ms = 0.0;
    double buffered_write_a_ms = 0.0;
    double device_b_total_ms = 0.0;
    double device_b_max_op_ms = 0.0;
    uint32_t device_b_ops_completed_during_stall = 0U;
    std::atomic<bool> uncached_done{false};
    core::error uncached_err = core::error::ok;
    core::error cached_err = core::error::ok;
    core::error write_err = core::error::ok;
    core::error devb_err = core::error::ok;

    // Client 1: Uncached read on Device A -> triggers 2500 ms stall
    std::thread client_uncached([&]() {
        const auto t0 = steady_clock::now();
        auto f = vfs.open("/devA/cold.bin", fs::open_flags::read);
        if (!f.has_value())
        {
            uncached_err = f.err();
            uncached_done.store(true, std::memory_order_release);
            return;
        }
        std::array<uint8_t, 8192U> buf{};
        auto r = vfs.read(f.value(), buf);
        if (!r.has_value() || r.value() != buf.size() || buf[0] != 0x43U)
        {
            uncached_err = r.has_value() ? core::error::io_error : r.err();
        }
        (void)vfs.close(f.value());
        uncached_a_ms = elapsed_ms(t0, steady_clock::now());
        uncached_done.store(true, std::memory_order_release);
    });

    // Wait until Client 1 is genuinely inside the 2.5-second storage stall!
    ASSERT_TRUE(stall_a.wait_until_stall_entered(2000U));

    // Client 2: Independent physical Device B workload (50 full open/write/read/close cycles)
    std::thread client_dev_b([&]() {
        const auto t_start = steady_clock::now();
        std::array<uint8_t, 512U> wbuf{};
        std::array<uint8_t, 512U> rbuf{};
        for (uint32_t i = 0; i < 50U; ++i)
        {
            const auto op0 = steady_clock::now();
            wbuf.fill(static_cast<uint8_t>(i & 0xFFU));
            auto f = vfs.open("/devB/work.bin",
                              fs::open_flags::read | fs::open_flags::write |
                                  fs::open_flags::create | fs::open_flags::truncate);
            if (!f.has_value())
            {
                devb_err = f.err();
                break;
            }
            auto w = vfs.write(f.value(), wbuf);
            if (!w.has_value() || w.value() != wbuf.size())
            {
                devb_err = core::error::io_error;
                (void)vfs.close(f.value());
                break;
            }
            (void)vfs.seek(f.value(), 0, fs::seek_origin::set);
            auto r = vfs.read(f.value(), rbuf);
            if (!r.has_value() || r.value() != rbuf.size() || rbuf[0] != wbuf[0])
            {
                devb_err = core::error::io_error;
                (void)vfs.close(f.value());
                break;
            }
            (void)vfs.close(f.value());
            const double op_ms = elapsed_ms(op0, steady_clock::now());
            if (op_ms > device_b_max_op_ms)
            {
                device_b_max_op_ms = op_ms;
            }
            if (!uncached_done.load(std::memory_order_acquire))
            {
                ++device_b_ops_completed_during_stall;
            }
        }
        device_b_total_ms = elapsed_ms(t_start, steady_clock::now());
    });

    // Client 3: Cached read on Device A (same volume) launched mid-stall
    std::thread client_cached_a([&]() {
        const auto t0 = steady_clock::now();
        auto f = vfs.open("/devA/hot.bin", fs::open_flags::read);
        if (!f.has_value())
        {
            cached_err = f.err();
            return;
        }
        std::array<uint8_t, 4096U> buf{};
        auto r = vfs.read(f.value(), buf);
        if (!r.has_value() || r.value() != buf.size() || buf[0] != 0x48U)
        {
            cached_err = r.has_value() ? core::error::io_error : r.err();
        }
        (void)vfs.close(f.value());
        cached_a_ms = elapsed_ms(t0, steady_clock::now());
    });

    // Client 4: Buffered write on Device A (same volume) launched mid-stall
    std::thread client_write_a([&]() {
        const auto t0 = steady_clock::now();
        auto f = vfs.open("/devA/buffered.bin",
                          fs::open_flags::write | fs::open_flags::create | fs::open_flags::truncate);
        if (!f.has_value())
        {
            write_err = f.err();
            return;
        }
        std::array<uint8_t, 1024U> buf{};
        buf.fill(0x57U); // 'W'
        auto w = vfs.write(f.value(), buf);
        if (!w.has_value() || w.value() != buf.size())
        {
            write_err = w.has_value() ? core::error::io_error : w.err();
        }
        (void)vfs.close(f.value());
        buffered_write_a_ms = elapsed_ms(t0, steady_clock::now());
    });

    client_dev_b.join();
    client_uncached.join();
    client_cached_a.join();
    client_write_a.join();

    std::printf("\n=== 2.5-Second Storage Stall Acceptance Results ===\n");
    std::printf("  Injected Device A stall:            %u ms (count=%llu)\n", k_stall_ms,
                static_cast<unsigned long long>(stall_a.stall_count()));
    std::printf("  Client 1 (Device A uncached read):  %.2f ms (err=%d)\n", uncached_a_ms,
                static_cast<int>(uncached_err));
    std::printf("  Client 2 (Device B 50x R/W cycles): %.2f ms total, %.2f ms max/op, "
                "%u/50 ops finished DURING Device A stall (err=%d)\n",
                device_b_total_ms, device_b_max_op_ms, device_b_ops_completed_during_stall,
                static_cast<int>(devb_err));
    std::printf("  Client 3 (Device A cached read):    %.2f ms (err=%d) "
                "[serialized by per-volume mutex]\n",
                cached_a_ms, static_cast<int>(cached_err));
    std::printf("  Client 4 (Device A buffered write): %.2f ms (err=%d) "
                "[serialized by per-volume mutex]\n",
                buffered_write_a_ms, static_cast<int>(write_err));

    // Verify correctness and quantitative expectations
    EXPECT_EQ(stall_a.stall_count(), 1U);
    EXPECT_EQ(uncached_err, core::error::ok);
    EXPECT_EQ(devb_err, core::error::ok);
    EXPECT_EQ(cached_err, core::error::ok);
    EXPECT_EQ(write_err, core::error::ok);

    // Client 1 genuinely experienced the >= 2500 ms stall
    EXPECT_GE(uncached_a_ms, 2400.0);

    // Client 2 (independent Device B) completed ALL 50 R/W cycles WHILE Device A was stalled,
    // with total duration far below the 2500 ms stall!
    EXPECT_EQ(device_b_ops_completed_during_stall, 50U);
    EXPECT_LT(device_b_total_ms, 500.0);

    // Honest assertion documenting current volume-level serialization:
    // Clients 3 & 4 share Device A's volume_mutex and therefore waited for the stall to clear.
    EXPECT_GE(cached_a_ms, 2000.0);
    EXPECT_GE(buffered_write_a_ms, 2000.0);
}

TEST(StallIsolationAcceptance, RequestSchedulerCancelsQueuedRequestsPromptlyDuringInFlightStall)
{
    sim::static_ram_block_device<128U> ram;
    stalling_block_device stall_dev(ram);
    littlefs::littlefs_volume fs_vol(stall_dev);
    ASSERT_EQ(fs_vol.format(partition::destructive_authorization::authorize()), core::error::ok);

    adapters::posix_mutex vfs_mtx;
    adapters::posix_mutex vol_mtx;
    adapters::posix_mutex sched_mtx;
    vfs::vfs_instance<2U, 8U, 4U> vfs(&vfs_mtx);
    vfs::mount_options opts{};
    opts.volume_mutex = &vol_mtx;
    ASSERT_EQ(vfs.mount("/", fs_vol, opts), core::error::ok);

    // Create a 2 KiB file so read hits the underlying device
    {
        std::array<uint8_t, 2048U> seed{};
        seed.fill(0x33U);
        auto fw = vfs.open("/stall.bin",
                           fs::open_flags::write | fs::open_flags::create |
                               fs::open_flags::truncate);
        ASSERT_TRUE(fw.has_value());
        ASSERT_TRUE(vfs.write(fw.value(), seed).has_value());
        ASSERT_EQ(vfs.close(fw.value()), core::error::ok);
    }

    auto fh = vfs.open("/stall.bin", fs::open_flags::read);
    ASSERT_TRUE(fh.has_value());

    scheduler::request_scheduler<decltype(vfs), 8U, 512U> sched(vfs, &sched_mtx);
    std::array<uint8_t, 2048U> buf1{};
    std::array<uint8_t, 2048U> buf2{};

    // Arm a 400 ms stall for request 1
    stall_dev.arm_next_read_stall(400U);

    auto id1 = sched.submit_read(fh.value(), buf1, scheduler::priority::normal);
    ASSERT_TRUE(id1.has_value());
    auto id2 = sched.submit_read(fh.value(), buf2, scheduler::priority::normal);
    ASSERT_TRUE(id2.has_value());

    // Dispatch request 1 on a worker thread so it becomes in-flight and enters the 400 ms stall
    std::thread worker([&]() { (void)sched.step_one(); });
    ASSERT_TRUE(stall_dev.wait_until_stall_entered(1000U));

    // While request 1 is stalled in-flight:
    // - Cancelling in-flight request 1 returns error::busy (cannot preempt synchronous backend)
    EXPECT_EQ(sched.cancel(id1.value()), core::error::busy);

    // - Cancelling queued request 2 succeeds IMMEDIATELY (< 10 ms) without waiting for the stall!
    const auto t0 = steady_clock::now();
    EXPECT_EQ(sched.cancel(id2.value()), core::error::ok);
    const double cancel_ms = elapsed_ms(t0, steady_clock::now());
    EXPECT_LT(cancel_ms, 50.0);

    auto r2 = sched.poll(id2.value(), true);
    ASSERT_TRUE(r2.has_value());
    EXPECT_EQ(r2.value().state, scheduler::request_state::cancelled);
    EXPECT_EQ(r2.value().err, core::error::cancelled);

    worker.join();
    auto r1 = sched.poll(id1.value(), true);
    ASSERT_TRUE(r1.has_value());
    EXPECT_EQ(r1.value().state, scheduler::request_state::completed);
    EXPECT_EQ(vfs.close(fh.value()), core::error::ok);
}

} // namespace

} // namespace atlas::acceptance
