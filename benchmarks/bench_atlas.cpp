// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/cache/block_cache.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/observability/metrics.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <memory>
#include <vector>

namespace
{

using steady_clk = std::chrono::steady_clock;

template <typename Fn>
double measure_us(Fn&& fn)
{
    const auto t0 = steady_clk::now();
    fn();
    const auto t1 = steady_clk::now();
    return std::chrono::duration<double, std::micro>(t1 - t0).count();
}

void bench_backend(const char* label, atlas::fs::filesystem_backend& backend, int iterations)
{
    std::array<uint8_t, 1024> buf{};
    buf.fill(0xA5U);

    const double write_us = measure_us([&]() {
        auto h = backend.open("/BENCH.BIN", atlas::fs::open_flags::write |
                                                atlas::fs::open_flags::create |
                                                atlas::fs::open_flags::truncate);
        if (!h.has_value())
        {
            return;
        }
        for (int i = 0; i < iterations; ++i)
        {
            (void)backend.write(h.value(), buf);
        }
        (void)backend.sync_file(h.value());
        (void)backend.close(h.value());
    });

    const double read_us = measure_us([&]() {
        auto h = backend.open("/BENCH.BIN", atlas::fs::open_flags::read);
        if (!h.has_value())
        {
            return;
        }
        for (int i = 0; i < iterations; ++i)
        {
            (void)backend.read(h.value(), buf);
        }
        (void)backend.close(h.value());
    });

    const double total_mb = (static_cast<double>(iterations) * 1024.0) / (1024.0 * 1024.0);
    const double write_mbps = total_mb / (write_us / 1e6);
    const double read_mbps = total_mb / (read_us / 1e6);

    std::printf("| %-28s | %8.1f us (%7.2f MiB/s) | %8.1f us (%7.2f MiB/s) |\n", label, write_us,
                write_mbps, read_us, read_mbps);
}

} // namespace

int main()
{
    std::printf("### Atlas Caller-Owned Instance Memory (`sizeof`, x86-64)\n\n");
    std::printf("| Type | `sizeof` (bytes) |\n|---|---:|\n");
    std::printf("| `atlas::littlefs::littlefs_volume` | %zu B |\n",
                sizeof(atlas::littlefs::littlefs_volume));
    std::printf("| `atlas::fat::fat_volume` | %zu B |\n", sizeof(atlas::fat::fat_volume));
    std::printf("| `atlas::hfsplus::hfsplus_arena` | %zu B |\n",
                sizeof(atlas::hfsplus::hfsplus_arena));
    std::printf("| `atlas::hfsplus::hfs_plus_volume` | %zu B |\n",
                sizeof(atlas::hfsplus::hfs_plus_volume));
    std::printf("| `atlas::cache::block_cache<16>` | %zu B |\n",
                sizeof(atlas::cache::block_cache<16U>));
    std::printf("| `atlas::vfs::vfs_instance<4,16,8>` | %zu B |\n\n",
                sizeof(atlas::vfs::vfs_instance<4U, 16U, 8U>));

    std::printf("### Atlas Sequential 1 KiB × 256 (256 KiB) Throughput (RAM-backed, `-O3`)\n\n");
    std::printf("| Backend / Configuration | Write + Sync | Read |\n");
    std::printf("|---|---:|---:|\n");

    // 1. LittleFS direct vs cached
    {
        std::vector<uint8_t> mem(2048U * 512U, 0U);
        atlas::sim::span_ram_block_device dev(mem);
        atlas::littlefs::littlefs_volume lfs(dev);
        (void)lfs.format(atlas::partition::destructive_authorization::authorize());
        (void)lfs.mount();
        bench_backend("LittleFS (direct)", lfs, 256);
        (void)lfs.unmount();

        atlas::cache::block_cache<32U> cached(dev);
        atlas::littlefs::littlefs_volume lfs_c(cached);
        (void)lfs_c.mount();
        bench_backend("LittleFS + block_cache<32>", lfs_c, 256);
        (void)lfs_c.unmount();
    }

    // 2. FAT16 direct vs cached
    {
        std::vector<uint8_t> mem(16384U * 512U, 0U);
        atlas::sim::span_ram_block_device dev(mem);
        atlas::fat::fat_volume fat_vol(dev);
        (void)fat_vol.format(atlas::partition::destructive_authorization::authorize());
        (void)fat_vol.mount();
        bench_backend("FAT16 (direct)", fat_vol, 256);
        (void)fat_vol.unmount();

        atlas::cache::block_cache<32U> cached(dev);
        atlas::fat::fat_volume fat_c(cached);
        (void)fat_c.mount();
        bench_backend("FAT16 + block_cache<32>", fat_c, 256);
        (void)fat_c.unmount();
    }

    // 3. HFS+ direct vs cached
    {
        std::vector<uint8_t> mem(8192U * 512U, 0U);
        atlas::sim::span_ram_block_device dev(mem);
        auto arena = std::make_unique<atlas::hfsplus::hfsplus_arena>();
        auto hfs = std::make_unique<atlas::hfsplus::hfsplus_backend>(dev, *arena, false);
        (void)hfs->format(atlas::partition::destructive_authorization::authorize());
        (void)hfs->mount();
        bench_backend("HFS+ (direct)", *hfs, 256);
        (void)hfs->unmount();

        atlas::cache::block_cache<32U> cached(dev);
        auto hfs_c = std::make_unique<atlas::hfsplus::hfsplus_backend>(cached, *arena, false);
        (void)hfs_c->mount();
        bench_backend("HFS+ + block_cache<32>", *hfs_c, 256);
        (void)hfs_c->unmount();
    }

    return 0;
}
