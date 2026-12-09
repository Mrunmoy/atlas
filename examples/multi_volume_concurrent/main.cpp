// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
//
// Transparent concurrent multi-client example across two independent mounted volumes.

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/cache/block_cache.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/observability/metrics.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

int main()
{
    // Volume 1: Cached LittleFS on /flash
    atlas::sim::static_ram_block_device<128U> flash_dev;
    atlas::cache::block_cache<16U> flash_cache(flash_dev);
    atlas::littlefs::littlefs_volume lfs(flash_cache);
    (void)lfs.format(atlas::partition::destructive_authorization::authorize());
    (void)flash_cache.sync();

    // Volume 2: Cached FAT16 on /sd
    std::vector<uint8_t> sd_mem(16384U * 512U, 0U);
    atlas::sim::span_ram_block_device sd_dev(sd_mem);
    atlas::cache::block_cache<32U> sd_cache(sd_dev);
    atlas::fat::fat_volume fat(sd_cache);
    (void)fat.format(atlas::partition::destructive_authorization::authorize());
    (void)sd_cache.sync();

    atlas::adapters::posix_mutex table_mtx;
    atlas::adapters::posix_mutex flash_mtx;
    atlas::adapters::posix_mutex sd_mtx;
    atlas::adapters::posix_monotonic_clock clk;
    atlas::observability::storage_metrics metrics;

    atlas::vfs::vfs_instance<4U, 16U, 8U> vfs(&table_mtx, &metrics, &clk);
    (void)vfs.mount("/flash", lfs, atlas::vfs::mount_options{.volume_mutex = &flash_mtx});
    (void)vfs.mount("/sd", fat, atlas::vfs::mount_options{.volume_mutex = &sd_mtx});

    // Uncoordinated client threads — no application-level storage mutexes!
    auto task = [&](int id, const char* mount_pt, bool fat83)
    {
        for (int i = 0; i < 15; ++i)
        {
            const std::string path = fat83
                                         ? (std::string(mount_pt) + "/T" + std::to_string(id) +
                                            "_" + std::to_string(i) + ".TXT")
                                         : (std::string(mount_pt) + "/task_" + std::to_string(id) +
                                            "_" + std::to_string(i) + ".log");
            const std::string data = "task=" + std::to_string(id) + " seq=" + std::to_string(i);

            auto hw = vfs.open(path, atlas::fs::open_flags::write | atlas::fs::open_flags::create |
                                         atlas::fs::open_flags::truncate);
            if (hw.has_value())
            {
                (void)vfs.write(hw.value(),
                                std::span<const uint8_t>(
                                    reinterpret_cast<const uint8_t*>(data.data()), data.size()));
                (void)vfs.close(hw.value());
            }
            auto hr = vfs.open(path, atlas::fs::open_flags::read);
            if (hr.has_value())
            {
                std::array<uint8_t, 64> buf{};
                (void)vfs.read(hr.value(), buf);
                (void)vfs.close(hr.value());
            }
            (void)vfs.unlink(path);
        }
    };

    std::thread t0(task, 0, "/flash", false);
    std::thread t1(task, 1, "/flash", false);
    std::thread t2(task, 2, "/sd", true);
    std::thread t3(task, 3, "/sd", true);
    t0.join();
    t1.join();
    t2.join();
    t3.join();

    (void)vfs.sync_all();
    const auto snap = metrics.snapshot();
    std::printf("[multi_volume_concurrent] completed %llu writes and %llu reads across 4 threads\n",
                static_cast<unsigned long long>(snap.logical_writes),
                static_cast<unsigned long long>(snap.logical_reads));
    return 0;
}
