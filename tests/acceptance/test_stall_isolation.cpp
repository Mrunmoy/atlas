// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file test_stall_isolation.cpp
/// @brief 2.5-second storage stall concurrent acceptance scenario.
///
/// Injects an actual 2500 ms device stall on Device A while independent clients concurrently
/// execute:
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
#include "atlas/compat/newlib_syscalls.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/scheduler/request_scheduler.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/page_cache.hpp"
#include "atlas/vfs/vfs.hpp"

#include <fcntl.h>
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
    explicit stalling_block_device(block::block_device& inner) noexcept
        : m_inner(inner)
    {
    }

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

    uint64_t stall_count() const noexcept
    {
        return m_stall_count.load(std::memory_order_acquire);
    }

    block::block_device_info info() const noexcept override
    {
        return m_inner.info();
    }

    core::error read_sectors(uint64_t lba, uint32_t count, std::span<uint8_t> dst) noexcept override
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

    core::error sync() noexcept override
    {
        return m_inner.sync();
    }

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
        auto fh = vfs.open("/devA/hot.bin", fs::open_flags::write | fs::open_flags::create |
                                                fs::open_flags::truncate);
        ASSERT_TRUE(fh.has_value());
        ASSERT_TRUE(vfs.write(fh.value(), hot_data).has_value());
        ASSERT_EQ(vfs.close(fh.value()), core::error::ok);

        std::array<uint8_t, 8192U> cold_data{};
        cold_data.fill(0x43U); // 'C'
        auto fc = vfs.open("/devA/cold.bin", fs::open_flags::write | fs::open_flags::create |
                                                 fs::open_flags::truncate);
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
    std::thread client_uncached(
        [&]()
        {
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
    std::thread client_dev_b(
        [&]()
        {
            const auto t_start = steady_clock::now();
            std::array<uint8_t, 512U> wbuf{};
            std::array<uint8_t, 512U> rbuf{};
            for (uint32_t i = 0; i < 50U; ++i)
            {
                const auto op0 = steady_clock::now();
                wbuf.fill(static_cast<uint8_t>(i & 0xFFU));
                auto f = vfs.open("/devB/work.bin", fs::open_flags::read | fs::open_flags::write |
                                                        fs::open_flags::create |
                                                        fs::open_flags::truncate);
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
    std::thread client_cached_a(
        [&]()
        {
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
    std::thread client_write_a(
        [&]()
        {
            const auto t0 = steady_clock::now();
            auto f = vfs.open("/devA/buffered.bin", fs::open_flags::write | fs::open_flags::create |
                                                        fs::open_flags::truncate);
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
        auto fw = vfs.open("/stall.bin", fs::open_flags::write | fs::open_flags::create |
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

TEST(StallIsolationAcceptance, SameVolumeStallIsolationWithVfsPageCache)
{
    constexpr uint32_t k_stall_ms = 2500U;

    // Device A: 1 MiB journaled HFS+ (supports_stable_file_id = true via CNID) + stalling wrapper
    // + 6-page x 512 B VFS file-data page cache above volume_mutex.
    sim::static_ram_block_device<2048U> ram_a;
    stalling_block_device stall_a(ram_a);
    hfsplus::hfsplus_arena hfs_arena{};
    hfsplus::hfsplus_backend hfs_a(stall_a, hfs_arena, false);
    ASSERT_EQ(hfs_a.format(partition::destructive_authorization::authorize()), core::error::ok);

    // Device B: independent physical device (LittleFS)
    sim::static_ram_block_device<256U> ram_b;
    littlefs::littlefs_volume lfs_b(ram_b);
    ASSERT_EQ(lfs_b.format(partition::destructive_authorization::authorize()), core::error::ok);

    adapters::posix_mutex table_mtx;
    adapters::posix_mutex vol_a_mtx;
    adapters::posix_mutex vol_b_mtx;
    adapters::posix_mutex pcache_mtx;
    adapters::posix_condvar pcache_cv;
    adapters::posix_mutex sys_mtx;
    adapters::posix_condvar sys_cv;

    // 6 pages x 512 B: 1 page for hot.bin, 1 page for cold.bin fill, 4 pages for buffered writes
    vfs::vfs_page_cache<6U, 512U> pcache(vfs::cache_policy::write_back,
                                         vfs::cache_backpressure::reject_when_full, &pcache_mtx,
                                         &pcache_cv);
    vfs::vfs_instance<4U, 16U, 8U> vfs(&table_mtx);
    ASSERT_EQ(vfs.mount("/devA", hfs_a,
                        vfs::mount_options{.volume_mutex = &vol_a_mtx, .page_cache = &pcache}),
              core::error::ok);
    ASSERT_EQ(vfs.mount("/devB", lfs_b, vfs::mount_options{.volume_mutex = &vol_b_mtx}),
              core::error::ok);

    // Bind POSIX/Newlib compat bridge to the SAME VFS so we prove native + compat coherence
    // mid-stall!
    auto bridge = compat::make_vfs_bridge(vfs);
    compat::register_syscall_bridge(&bridge, nullptr, 0U, &sys_mtx, &sys_cv);

    // Seed /devA/hot.bin (512 B, will stay hot in VFS page cache), /devA/cold.bin (512 B,
    // uncached), and /devA/buf.bin (empty file for buffered writes during stall).
    std::array<uint8_t, 512U> hot_data{};
    hot_data.fill(0x48U);
    std::array<uint8_t, 512U> cold_data{};
    cold_data.fill(0x43U);
    {
        auto h = vfs.open("/devA/hot.bin",
                          fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        ASSERT_EQ(vfs.write(h.value(), hot_data).value(), 512U);
        ASSERT_EQ(vfs.sync(h.value()), core::error::ok);
        ASSERT_EQ(vfs.close(h.value()), core::error::ok);

        auto c = vfs.open("/devA/cold.bin",
                          fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(c.has_value());
        ASSERT_EQ(vfs.write(c.value(), cold_data).value(), 512U);
        ASSERT_EQ(vfs.sync(c.value()), core::error::ok);
        ASSERT_EQ(vfs.close(c.value()), core::error::ok);

        auto b = vfs.open("/devA/buf.bin",
                          fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(b.has_value());
        ASSERT_EQ(vfs.sync(b.value()), core::error::ok);
        ASSERT_EQ(vfs.close(b.value()), core::error::ok);
    }

    // Invalidate cache and pre-warm ONLY /devA/hot.bin (leaving /devA/cold.bin uncached).
    auto hot_h = vfs.open("/devA/hot.bin", fs::open_flags::read, vfs::share_mode::read_write);
    auto cold_h = vfs.open("/devA/cold.bin", fs::open_flags::read, vfs::share_mode::read_write);
    auto buf_h = vfs.open("/devA/buf.bin", fs::open_flags::read | fs::open_flags::write,
                          vfs::share_mode::read_write);
    ASSERT_TRUE(hot_h.has_value() && cold_h.has_value() && buf_h.has_value());

    // Also open /devA/buf.bin via POSIX/Newlib compat fd BEFORE the stall to prove cross-API
    // coherence!
    int sys_err = 0;
    const int compat_fd = compat::atlas_sys_open("/devA/hot.bin", O_RDONLY, &sys_err);
    ASSERT_GE(compat_fd, 3);

    // Clear cache completely, then read hot.bin once so ONLY hot.bin page 0 is resident!
    // (Note: invalidate_mount(1) clears mount_gen 1, then re-read hot.bin to warm it).
    (void)pcache.invalidate_mount(1U, false);
    {
        std::array<uint8_t, 512U> warm{};
        ASSERT_EQ(vfs.read(hot_h.value(), warm).value(), 512U);
        EXPECT_EQ(warm, hot_data);
        ASSERT_EQ(vfs.seek(hot_h.value(), 0, fs::seek_origin::set).value(), 0U);
    }

    // Arm the 2.5-second stall on Device A's next sector read (triggered by uncached cold.bin).
    stall_a.arm_next_read_stall(k_stall_ms);

    double uncached_a_ms = 0.0;
    double cached_a_ms = 0.0;
    double buffered_write_a_ms = 0.0;
    double compat_read_a_ms = 0.0;
    double dev_b_ms = 0.0;
    std::size_t cached_reads_ok = 0U;
    std::size_t buffered_pages_ok = 0U;
    bool hit_backpressure = false;
    std::size_t dev_b_ops_ok = 0U;

    // Thread 1: Uncached read on /devA/cold.bin -> blocks for 2,500 ms holding vol_a_mtx.
    std::thread t_staller(
        [&]()
        {
            const auto t0 = steady_clock::now();
            std::array<uint8_t, 512U> out{};
            auto r = vfs.read(cold_h.value(), out);
            uncached_a_ms = elapsed_ms(t0, steady_clock::now());
            EXPECT_TRUE(r.has_value());
            if (r.has_value())
            {
                EXPECT_EQ(r.value(), 512U);
                EXPECT_EQ(out, cold_data);
            }
        });

    ASSERT_TRUE(stall_a.wait_until_stall_entered(1000U));

    // Thread 2: 20 cached reads on the SAME stalled volume (/devA/hot.bin) -> MUST complete in < 50
    // ms!
    std::thread t_cached_reader(
        [&]()
        {
            const auto t0 = steady_clock::now();
            std::array<uint8_t, 512U> out{};
            for (int i = 0; i < 20; ++i)
            {
                (void)vfs.seek(hot_h.value(), 0, fs::seek_origin::set);
                auto r = vfs.read(hot_h.value(), out);
                if (r.has_value() && r.value() == 512U && out == hot_data)
                {
                    ++cached_reads_ok;
                }
            }
            cached_a_ms = elapsed_ms(t0, steady_clock::now());
        });

    // Thread 3: Buffered writes on the SAME stalled volume (/devA/buf.bin) concurrently with
    // readers. Writes 4 pages (using the 4 free slots while hot.bin stays resident and cold.bin is
    // filling).
    std::thread t_buffered_writer(
        [&]()
        {
            const auto t0 = steady_clock::now();
            std::array<uint8_t, 512U> page{};
            for (uint8_t p = 0; p < 4U; ++p)
            {
                page.fill(static_cast<uint8_t>(0xB0U + p));
                auto w = vfs.write(buf_h.value(), page);
                if (w.has_value() && w.value() == 512U)
                {
                    ++buffered_pages_ok;
                }
            }
            buffered_write_a_ms = elapsed_ms(t0, steady_clock::now());
        });

    // Thread 4: POSIX/Newlib compat read on the SAME stalled volume -> observes coherent cached
    // data!
    std::thread t_compat_reader(
        [&]()
        {
            const auto t0 = steady_clock::now();
            std::array<uint8_t, 512U> out{};
            int e = 0;
            const std::ptrdiff_t n = compat::atlas_sys_read(compat_fd, out.data(), out.size(), &e);
            compat_read_a_ms = elapsed_ms(t0, steady_clock::now());
            EXPECT_EQ(n, 512);
            EXPECT_EQ(out, hot_data);
        });

    // Thread 5: Independent physical Device B completes 50 R/W cycles mid-stall!
    std::thread t_dev_b(
        [&]()
        {
            const auto t0 = steady_clock::now();
            std::array<uint8_t, 128U> wbuf{};
            std::array<uint8_t, 128U> rbuf{};
            for (int i = 0; i < 50; ++i)
            {
                wbuf.fill(static_cast<uint8_t>(i));
                auto fh = vfs.open("/devB/fast.bin", fs::open_flags::read | fs::open_flags::write |
                                                         fs::open_flags::create |
                                                         fs::open_flags::truncate);
                if (fh.has_value() && vfs.write(fh.value(), wbuf).has_value() &&
                    vfs.seek(fh.value(), 0, fs::seek_origin::set).has_value() &&
                    vfs.read(fh.value(), rbuf).has_value() && rbuf == wbuf &&
                    vfs.close(fh.value()) == core::error::ok)
                {
                    ++dev_b_ops_ok;
                }
            }
            dev_b_ms = elapsed_ms(t0, steady_clock::now());
        });

    t_cached_reader.join();
    t_buffered_writer.join();
    t_compat_reader.join();
    t_dev_b.join();

    // Still mid-stall: push buffered writes past remaining cache capacity to verify predictable
    // `cache_full` backpressure without blocking on the 2.5s stall!
    {
        std::array<uint8_t, 512U> extra{};
        for (uint8_t p = 4U; p < 8U; ++p)
        {
            extra.fill(static_cast<uint8_t>(0xB0U + p));
            auto w = vfs.write(buf_h.value(), extra);
            if (w.has_value() && w.value() == 512U)
            {
                ++buffered_pages_ok;
            }
            else if (!w.has_value() && w.err() == core::error::cache_full)
            {
                hit_backpressure = true;
                break;
            }
        }
    }

    t_staller.join();

    // After stall clears, sync() MUST persist all accepted buffered writes durably to Device A!
    const auto sync_t0 = steady_clock::now();
    ASSERT_EQ(vfs.sync(buf_h.value()), core::error::ok);
    const double sync_ms = elapsed_ms(sync_t0, steady_clock::now());

    // Verify persisted bytes after clearing page cache (forces fresh backend read).
    ASSERT_EQ(vfs.seek(buf_h.value(), 0, fs::seek_origin::set).value(), 0U);
    (void)pcache.invalidate_mount(1U, false);
    for (std::size_t p = 0; p < buffered_pages_ok; ++p)
    {
        std::array<uint8_t, 512U> verify{};
        ASSERT_EQ(vfs.read(buf_h.value(), verify).value(), 512U);
        std::array<uint8_t, 512U> expected{};
        expected.fill(static_cast<uint8_t>(0xB0U + p));
        EXPECT_EQ(verify, expected);
    }

    const auto cstats = pcache.stats();
    std::printf(
        "\n[SAME-VOLUME PAGE-CACHE STALL REPORT]\n"
        "  Injected stall on Device A (HFS+)     : %u ms\n"
        "  Uncached read on Device A (blocked)   : %.2f ms\n"
        "  20x Cached reads on STALLED Device A  : %.2f ms (%zu/20 ok)\n"
        "  Buffered writes on STALLED Device A   : %.2f ms (%zu pages accepted, backpressure=%s)\n"
        "  POSIX compat read on STALLED Device A : %.2f ms (coherent)\n"
        "  50x R/W on independent Device B       : %.2f ms (%zu/50 ok)\n"
        "  Post-stall durability sync()          : %.2f ms (writebacks=%llu)\n"
        "  Page cache RAM footprint              : %zu bytes (%zu x %zu B)\n\n",
        k_stall_ms, uncached_a_ms, cached_a_ms, cached_reads_ok, buffered_write_a_ms,
        buffered_pages_ok, hit_backpressure ? "cache_full" : "none", compat_read_a_ms, dev_b_ms,
        dev_b_ops_ok, sync_ms, static_cast<unsigned long long>(cstats.writebacks), sizeof(pcache),
        cstats.capacity_pages, cstats.page_bytes);

    EXPECT_GE(uncached_a_ms, 2400.0);
    EXPECT_EQ(cached_reads_ok, 20U);
    EXPECT_LT(cached_a_ms, 100.0);
    EXPECT_GE(buffered_pages_ok, 4U);
    EXPECT_TRUE(hit_backpressure);
    EXPECT_LT(buffered_write_a_ms, 100.0);
    EXPECT_LT(compat_read_a_ms, 100.0);
    EXPECT_EQ(dev_b_ops_ok, 50U);
    EXPECT_LT(dev_b_ms, 500.0);

    (void)compat::atlas_sys_close(compat_fd, &sys_err);
    compat::unregister_syscall_bridge();
    EXPECT_EQ(vfs.close(hot_h.value()), core::error::ok);
    EXPECT_EQ(vfs.close(cold_h.value()), core::error::ok);
    EXPECT_EQ(vfs.close(buf_h.value()), core::error::ok);
    EXPECT_EQ(vfs.unmount("/devA"), core::error::ok);
    EXPECT_EQ(vfs.unmount("/devB"), core::error::ok);
}

} // namespace

} // namespace atlas::acceptance
