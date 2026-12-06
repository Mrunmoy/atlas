// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/adapters/rtos_adapters.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/scheduler/request_scheduler.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstring>
#include <thread>

namespace atlas::adapters
{

namespace
{

TEST(AdaptersPosix, AsyncWorkerExecutesScheduledRequestsAndClocksAdvance)
{
    sim::static_ram_block_device<64U> disk;
    littlefs::littlefs_volume lfs(disk);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);

    posix_mutex table_mtx;
    posix_mutex vol_mtx;
    posix_mutex sched_mtx;
    posix_monotonic_clock mclk;
    posix_wall_clock wclk;

    EXPECT_GT(mclk.now_us(), 0U);
    EXPECT_GT(wclk.unix_time_s(), 1700000000ULL);

    vfs::vfs_instance<2U, 8U, 4U> vfs(&table_mtx, nullptr, &mclk);
    ASSERT_EQ(vfs.mount("/", lfs, vfs::mount_options{.volume_mutex = &vol_mtx}), core::error::ok);

    auto fh = vfs.open("/worker.bin", fs::open_flags::read | fs::open_flags::write |
                                          fs::open_flags::create);
    ASSERT_TRUE(fh.has_value());

    scheduler::request_scheduler<decltype(vfs), 8U, 256U> sched(vfs, &sched_mtx, &mclk);
    posix_scheduler_worker<decltype(sched)> worker(sched, 50U);
    worker.start();

    std::atomic<bool> done{false};
    auto on_done = [](void* ctx, scheduler::request_id, scheduler::completion_result res) noexcept {
        if (res.err == core::error::ok && res.bytes_transferred == 16U)
        {
            static_cast<std::atomic<bool>*>(ctx)->store(true, std::memory_order_release);
        }
    };

    std::array<uint8_t, 16> payload{};
    payload.fill(0x5CU);
    auto rid = sched.submit_write(fh.value(), payload, scheduler::priority::high, 0U, on_done, &done);
    ASSERT_TRUE(rid.has_value());

    for (int i = 0; i < 500 && !done.load(std::memory_order_acquire); ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(done.load(std::memory_order_acquire));
    worker.stop();

    ASSERT_EQ(vfs.close(fh.value()), core::error::ok);
}

TEST(AdaptersCBridge, WrapsLegacyCBlockDriverIntoAtlas)
{
    std::array<uint8_t, 4U * 512U> mem{};
    c_block_vtable vt{};
    vt.ctx = mem.data();
    vt.sector_count = 4U;
    vt.sector_size = 512U;
    vt.read = [](void* ctx, uint64_t lba, uint32_t count, uint8_t* out) -> int32_t {
        std::memcpy(out, static_cast<const uint8_t*>(ctx) + (lba * 512U), count * 512U);
        return 0;
    };
    vt.write = [](void* ctx, uint64_t lba, uint32_t count, const uint8_t* data) -> int32_t {
        std::memcpy(static_cast<uint8_t*>(ctx) + (lba * 512U), data, count * 512U);
        return 0;
    };

    c_callback_block_device dev(vt);
    std::array<uint8_t, 512> wbuf{};
    std::array<uint8_t, 512> rbuf{};
    wbuf.fill(0x33U);
    ASSERT_EQ(dev.write_sectors(2U, 1U, wbuf), core::error::ok);
    ASSERT_EQ(dev.read_sectors(2U, 1U, rbuf), core::error::ok);
    EXPECT_EQ(rbuf, wbuf);
}

} // namespace

} // namespace atlas::adapters
