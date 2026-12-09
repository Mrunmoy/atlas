// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
//
// Optional bounded async request_scheduler + POSIX background worker example.

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/scheduler/request_scheduler.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string_view>
#include <thread>

int main()
{
    atlas::sim::static_ram_block_device<64U> disk;
    atlas::littlefs::littlefs_volume lfs(disk);
    (void)lfs.format(atlas::partition::destructive_authorization::authorize());

    atlas::adapters::posix_mutex table_mtx;
    atlas::adapters::posix_mutex vol_mtx;
    atlas::adapters::posix_mutex sched_mtx;
    atlas::adapters::posix_monotonic_clock clk;

    atlas::vfs::vfs_instance<2U, 8U, 4U> vfs(&table_mtx, nullptr, &clk);
    (void)vfs.mount("/", lfs, atlas::vfs::mount_options{.volume_mutex = &vol_mtx});

    auto fh = vfs.open("/events.log", atlas::fs::open_flags::read | atlas::fs::open_flags::write |
                                          atlas::fs::open_flags::create);
    if (!fh.has_value())
    {
        return 1;
    }

    atlas::scheduler::request_scheduler<decltype(vfs), 8U, 256U> sched(vfs, &sched_mtx, &clk);
    atlas::adapters::posix_scheduler_worker<decltype(sched)> worker(sched, 50U);
    worker.start();

    std::atomic<int> completed{0};
    auto on_complete = [](void* ctx, atlas::scheduler::request_id,
                          atlas::scheduler::completion_result res) noexcept
    {
        if (res.err == atlas::core::error::ok)
        {
            static_cast<std::atomic<int>*>(ctx)->fetch_add(1, std::memory_order_release);
        }
    };

    const std::string_view msg = "critical-event\n";
    (void)sched.submit_write(
        fh.value(),
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(msg.data()), msg.size()),
        atlas::scheduler::priority::critical, 0U, on_complete, &completed);
    (void)sched.submit_sync(fh.value(), atlas::scheduler::priority::high, 0U, on_complete,
                            &completed);

    for (int i = 0; i < 500 && completed.load(std::memory_order_acquire) < 2; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    worker.stop();

    std::printf("[async_scheduler] completed %d scheduled async requests\n", completed.load());
    (void)vfs.close(fh.value());
    return completed.load() == 2 ? 0 : 1;
}
