// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/cache/block_cache.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/scheduler/request_scheduler.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace atlas::vfs
{

namespace
{

class std_mutex_adapter final : public core::mutex_interface
{
public:
    void lock() noexcept override
    {
        m_mtx.lock();
    }
    [[nodiscard]] bool try_lock() noexcept override
    {
        return m_mtx.try_lock();
    }
    void unlock() noexcept override
    {
        m_mtx.unlock();
    }

private:
    std::mutex m_mtx;
};

TEST(VfsMultiMount, SharingPoliciesSafeUnmountAndDeviceRemoval)
{
    sim::static_ram_block_device<64U> disk_lfs;
    littlefs::littlefs_volume lfs(disk_lfs);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);

    std::vector<uint8_t> fat_mem(16384U * 512U, 0U);
    sim::span_ram_block_device disk_fat(fat_mem);
    fat::fat_volume fat_vol(disk_fat);
    ASSERT_EQ(fat_vol.format(partition::destructive_authorization::authorize()), core::error::ok);

    vfs_instance<4U, 8U, 4U> vfs;
    ASSERT_EQ(vfs.mount("/flash", lfs), core::error::ok);
    ASSERT_EQ(vfs.mount("/sd", fat_vol), core::error::ok);

    // Open exclusive writer on /flash/cfg.bin -> second writer rejected with sharing_violation!
    auto hw = vfs.open("/flash/cfg.bin", fs::open_flags::write | fs::open_flags::create,
                       share_mode::read);
    ASSERT_TRUE(hw.has_value());
    EXPECT_EQ(vfs.open("/flash/cfg.bin", fs::open_flags::write, share_mode::read).err(),
              core::error::sharing_violation);

    // Unlink while open without delete_ok -> busy!
    EXPECT_EQ(vfs.unlink("/flash/cfg.bin"), core::error::busy);

    // Concurrent reader allowed since writer shared read!
    auto hr = vfs.open("/flash/cfg.bin", fs::open_flags::read, share_mode::read_write);
    ASSERT_TRUE(hr.has_value());

    // Normal unmount refuses while handles are open
    EXPECT_EQ(vfs.unmount("/flash", false), core::error::busy);

    ASSERT_EQ(vfs.close(hr.value()), core::error::ok);
    ASSERT_EQ(vfs.close(hw.value()), core::error::ok);

    // Surprise device removal on /sd invalidates open handles safely
    auto hsd = vfs.open("/sd/DATA.BIN", fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(hsd.has_value());
    vfs.notify_device_removed("/sd");
    std::array<uint8_t, 4> tmp{1U, 2U, 3U, 4U};
    EXPECT_EQ(vfs.write(hsd.value(), tmp).err(), core::error::invalid_argument);
    EXPECT_EQ(vfs.open("/sd/OTHER.BIN", fs::open_flags::read).err(), core::error::device_removed);

    ASSERT_EQ(vfs.unmount("/flash", false), core::error::ok);
}

TEST(VfsConcurrency, MultipleUncoordinatedThreadsAcrossTwoIndependentVolumes)
{
    sim::static_ram_block_device<128U> disk_a;
    sim::static_ram_block_device<128U> disk_b;
    littlefs::littlefs_volume vol_a(disk_a);
    littlefs::littlefs_volume vol_b(disk_b);
    ASSERT_EQ(vol_a.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol_b.format(partition::destructive_authorization::authorize()), core::error::ok);

    std_mutex_adapter table_mtx;
    std_mutex_adapter mtx_a;
    std_mutex_adapter mtx_b;
    observability::storage_metrics metrics;
    vfs_instance<4U, 16U, 8U> vfs(&table_mtx, &metrics);

    ASSERT_EQ(vfs.mount("/vol_a", vol_a, mount_options{.volume_mutex = &mtx_a}), core::error::ok);
    ASSERT_EQ(vfs.mount("/vol_b", vol_b, mount_options{.volume_mutex = &mtx_b}), core::error::ok);

    std::atomic<int> failures{0};
    auto worker = [&](int tid, const char* mount_prefix)
    {
        for (int iter = 0; iter < 20; ++iter)
        {
            const std::string path =
                std::string(mount_prefix) + "/t" + std::to_string(tid) + "_" + std::to_string(iter);
            const std::string payload =
                "tid=" + std::to_string(tid) + " iter=" + std::to_string(iter);

            auto hw = vfs.open(path, fs::open_flags::write | fs::open_flags::create |
                                         fs::open_flags::truncate);
            if (!hw.has_value())
            {
                failures.fetch_add(1);
                continue;
            }
            auto wn = vfs.write(
                hw.value(), std::span<const uint8_t>(
                                reinterpret_cast<const uint8_t*>(payload.data()), payload.size()));
            if (!wn.has_value() || wn.value() != payload.size())
            {
                failures.fetch_add(1);
            }
            if (vfs.close(hw.value()) != core::error::ok)
            {
                failures.fetch_add(1);
            }

            // Read back and verify integrity
            auto hr = vfs.open(path, fs::open_flags::read);
            if (!hr.has_value())
            {
                failures.fetch_add(1);
                continue;
            }
            std::array<uint8_t, 64> buf{};
            auto rn = vfs.read(hr.value(), buf);
            if (!rn.has_value() ||
                std::string_view(reinterpret_cast<const char*>(buf.data()), rn.value()) != payload)
            {
                failures.fetch_add(1);
            }
            (void)vfs.close(hr.value());
            (void)vfs.unlink(path);
        }
    };

    // 4 uncoordinated threads pounding 2 independent volumes simultaneously!
    std::thread t0(worker, 0, "/vol_a");
    std::thread t1(worker, 1, "/vol_a");
    std::thread t2(worker, 2, "/vol_b");
    std::thread t3(worker, 3, "/vol_b");
    t0.join();
    t1.join();
    t2.join();
    t3.join();

    EXPECT_EQ(failures.load(), 0);
    EXPECT_EQ(metrics.snapshot().logical_writes, 80U);
    EXPECT_EQ(metrics.snapshot().logical_reads, 80U);
}

TEST(RequestScheduler, PriorityOrderDeadlinesCancellationAndBounceSafety)
{
    sim::static_ram_block_device<64U> disk;
    littlefs::littlefs_volume lfs(disk);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);

    core::steady_stub_clock clk{1000U};
    observability::storage_metrics metrics;
    vfs_instance<2U, 8U, 4U> vfs(nullptr, &metrics, &clk);
    ASSERT_EQ(vfs.mount("/", lfs), core::error::ok);

    auto h = vfs.open("/async.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    scheduler::request_scheduler<decltype(vfs), 4U, 128U> sched(vfs, nullptr, &clk, &metrics);

    // Submit low-prio write, high-prio write (with stack buffer destroyed before step!), and
    // expired write
    scheduler::request_id id_bg{};
    scheduler::request_id id_hi{};
    scheduler::request_id id_exp{};
    auto h_hi = vfs.open("/prio_hi.txt", fs::open_flags::read | fs::open_flags::write |
                                             fs::open_flags::create | fs::open_flags::truncate);
    ASSERT_TRUE(h_hi.has_value());

    scheduler::request_id id_can{};
    {
        const std::array<uint8_t, 4> bg_data{'B', 'G', '0', '1'};
        const std::array<uint8_t, 4> hi_data{'H', 'I', '0', '1'};
        id_bg = sched.submit_write(h.value(), bg_data, scheduler::priority::background).value();
        id_hi = sched.submit_write(h_hi.value(), hi_data, scheduler::priority::high).value();
        id_exp = sched.submit_write(h.value(), bg_data, scheduler::priority::normal, 1500U).value();
        id_can = sched.submit_write(h.value(), bg_data, scheduler::priority::normal).value();

        // Queue full (4/4) -> returns explicit backpressure error::queue_full
        EXPECT_EQ(sched.submit_sync(h.value()).err(), core::error::queue_full);
    }
    // Note: bg_data & hi_data are now out of scope; bounce buffer keeps writes memory-safe!

    // Cancel id_can before dispatch
    ASSERT_EQ(sched.cancel(id_can), core::error::ok);
    auto can_res = sched.poll(id_can);
    ASSERT_TRUE(can_res.has_value());
    EXPECT_EQ(can_res.value().state, scheduler::request_state::cancelled);

    // Advance clock past id_exp's deadline (1500us)
    clk.set_us(2000U);

    // Pump remaining 3 requests: id_hi (priority::high on independent handle h_hi) runs first!
    ASSERT_TRUE(sched.step_one());
    auto hi_res = sched.poll(id_hi);
    ASSERT_TRUE(hi_res.has_value());
    EXPECT_EQ(hi_res.value().err, core::error::ok);
    EXPECT_EQ(hi_res.value().bytes_transferred, 4U);

    ASSERT_TRUE(sched.step_one());
    ASSERT_TRUE(sched.step_one());
    EXPECT_FALSE(sched.step_one());

    auto bg_res = sched.poll(id_bg);
    ASSERT_TRUE(bg_res.has_value());
    EXPECT_EQ(bg_res.value().state, scheduler::request_state::completed);

    auto exp_res = sched.poll(id_exp);
    ASSERT_TRUE(exp_res.has_value());
    EXPECT_EQ(exp_res.value().state, scheduler::request_state::timed_out);
    EXPECT_EQ(exp_res.value().err, core::error::timeout);

    // Verify bounce-buffered payloads on both independent files
    ASSERT_TRUE(vfs.seek(h.value(), 0, fs::seek_origin::set).has_value());
    std::array<uint8_t, 8> readback{};
    auto rn = vfs.read(h.value(), readback);
    ASSERT_TRUE(rn.has_value());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(readback.data()), rn.value()), "BG01");

    ASSERT_TRUE(vfs.seek(h_hi.value(), 0, fs::seek_origin::set).has_value());
    auto rn_hi = vfs.read(h_hi.value(), readback);
    ASSERT_TRUE(rn_hi.has_value());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(readback.data()), rn_hi.value()),
              "HI01");

    ASSERT_EQ(vfs.close(h.value()), core::error::ok);
    ASSERT_EQ(vfs.close(h_hi.value()), core::error::ok);
}

} // namespace

} // namespace atlas::vfs
