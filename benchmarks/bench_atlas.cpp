// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/cache/block_cache.hpp"
#include "atlas/compat/bounded_heap.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/observability/metrics.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>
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

/// Simulated SD/Flash block device counting physical sector I/Os and adding deterministic latency.
class latency_counting_device final : public atlas::block::block_device
{
public:
    latency_counting_device(atlas::block::block_device& inner,
                            uint32_t read_us,
                            uint32_t write_us) noexcept
        : m_inner(inner)
        , m_read_us(read_us)
        , m_write_us(write_us)
    {
    }

    void reset_counters() noexcept
    {
        reads = 0U;
        writes = 0U;
        sim_latency_us = 0U;
    }

    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        return m_inner.info();
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_inner.is_present();
    }

    [[nodiscard]] atlas::core::error read_sectors(uint64_t lba,
                                                  uint32_t count,
                                                  std::span<uint8_t> out) noexcept override
    {
        reads += count;
        sim_latency_us += static_cast<uint64_t>(count) * m_read_us;
        return m_inner.read_sectors(lba, count, out);
    }

    [[nodiscard]] atlas::core::error write_sectors(uint64_t lba,
                                                   uint32_t count,
                                                   std::span<const uint8_t> data) noexcept override
    {
        writes += count;
        sim_latency_us += static_cast<uint64_t>(count) * m_write_us;
        return m_inner.write_sectors(lba, count, data);
    }

    [[nodiscard]] atlas::core::error sync() noexcept override
    {
        return m_inner.sync();
    }

    uint64_t reads{0U};
    uint64_t writes{0U};
    uint64_t sim_latency_us{0U};

private:
    atlas::block::block_device& m_inner;
    uint32_t m_read_us{0U};
    uint32_t m_write_us{0U};
};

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

void bench_hot_workload_with_sd_latency(const char* label,
                                        atlas::fs::filesystem_backend& backend,
                                        latency_counting_device& ldev)
{
    ldev.reset_counters();
    std::array<uint8_t, 512> buf{};
    buf.fill(0x5AU);

    // 64 repeated hot-file small writes + 256 hot-file reads (typical embedded config/telemetry loop)
    auto h = backend.open("/HOT.DAT", atlas::fs::open_flags::read | atlas::fs::open_flags::write |
                                          atlas::fs::open_flags::create |
                                          atlas::fs::open_flags::truncate);
    if (!h.has_value())
    {
        return;
    }
    for (int i = 0; i < 64; ++i)
    {
        (void)backend.seek(h.value(), 0, atlas::fs::seek_origin::set);
        (void)backend.write(h.value(), buf);
    }
    for (int i = 0; i < 256; ++i)
    {
        (void)backend.seek(h.value(), 0, atlas::fs::seek_origin::set);
        (void)backend.read(h.value(), buf);
    }
    (void)backend.sync_file(h.value());
    (void)backend.close(h.value());
    (void)backend.sync_volume();

    const double logical_writes = 64.0;
    const double write_amp = static_cast<double>(ldev.writes) / logical_writes;
    std::printf("| %-28s | %7llu | %7llu | %6.2fx | %9.2f ms |\n", label,
                static_cast<unsigned long long>(ldev.reads),
                static_cast<unsigned long long>(ldev.writes), write_amp,
                static_cast<double>(ldev.sim_latency_us) / 1000.0);
}

} // namespace

int main()
{
    std::printf("### Atlas Caller-Owned Instance Memory (`sizeof`, host)\n\n");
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
    std::printf("| `atlas::vfs::vfs_instance<4,16,8>` | %zu B |\n",
                sizeof(atlas::vfs::vfs_instance<4U, 16U, 8U>));
    std::printf("| `atlas::compat::bounded_heap` | %zu B |\n\n",
                sizeof(atlas::compat::bounded_heap));

    std::printf("### Atlas Sequential 1 KiB x 256 (256 KiB) Throughput (RAM-backed)\n\n");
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

    // 4. Realistic SD/Flash latency model (read=150 us/sector, write=600 us/sector)
    std::printf("\n### Simulated SD/Flash Hot-File Workload (64 writes + 256 reads, 150us R / 600us W)\n\n");
    std::printf("| Backend / Cache | Phys Reads | Phys Writes | Write Amp | Sim Media Time |\n");
    std::printf("|---|---:|---:|---:|---:|\n");
    {
        std::vector<uint8_t> mem(16384U * 512U, 0U);
        atlas::sim::span_ram_block_device raw(mem);
        latency_counting_device ldev(raw, 150U, 600U);

        atlas::fat::fat_volume fat_direct(ldev);
        (void)fat_direct.format(atlas::partition::destructive_authorization::authorize());
        (void)fat_direct.mount();
        bench_hot_workload_with_sd_latency("FAT16 (uncached)", fat_direct, ldev);
        (void)fat_direct.unmount();

        atlas::cache::block_cache<32U> fat_cache(ldev);
        atlas::fat::fat_volume fat_cached(fat_cache);
        (void)fat_cached.mount();
        bench_hot_workload_with_sd_latency("FAT16 + block_cache<32>", fat_cached, ldev);
        (void)fat_cached.unmount();
    }
    {
        std::vector<uint8_t> mem(2048U * 512U, 0U);
        atlas::sim::span_ram_block_device raw(mem);
        latency_counting_device ldev(raw, 150U, 600U);

        atlas::littlefs::littlefs_volume lfs_direct(ldev);
        (void)lfs_direct.format(atlas::partition::destructive_authorization::authorize());
        (void)lfs_direct.mount();
        bench_hot_workload_with_sd_latency("LittleFS (uncached)", lfs_direct, ldev);
        (void)lfs_direct.unmount();

        atlas::cache::block_cache<32U> lfs_cache(ldev);
        atlas::littlefs::littlefs_volume lfs_cached(lfs_cache);
        (void)lfs_cached.mount();
        bench_hot_workload_with_sd_latency("LittleFS + block_cache<32>", lfs_cached, ldev);
        (void)lfs_cached.unmount();
    }

    // 5. Standard-profile bounded_heap fragmentation & exhaustion measurement
    std::printf("\n### Standard-Profile `bounded_heap` (16 KiB arena) Fragmentation & Exhaustion\n\n");
    {
        std::array<uint8_t, 16384U> arena{};
        atlas::compat::bounded_heap heap(arena);
        std::vector<void*> ptrs;
        int alloc_ok = 0;
        int alloc_fail = 0;
        for (int i = 0; i < 64; ++i)
        {
            const std::size_t sz = (i % 2 == 0) ? 256U : 512U;
            void* p = heap.allocate(sz);
            if (p != nullptr)
            {
                ptrs.push_back(p);
                ++alloc_ok;
            }
            else
            {
                ++alloc_fail;
            }
        }
        // Free alternating blocks (checkerboard fragmentation), then free all and verify coalescing
        for (std::size_t i = 0; i < ptrs.size(); i += 2U)
        {
            heap.deallocate(ptrs[i]);
            ptrs[i] = nullptr;
        }
        void* mid_alloc = heap.allocate(256U);
        const bool mid_ok = (mid_alloc != nullptr);
        if (mid_alloc != nullptr)
        {
            heap.deallocate(mid_alloc);
        }
        for (void* p : ptrs)
        {
            if (p != nullptr)
            {
                heap.deallocate(p);
            }
        }
        // After full deallocation, a single 15 KiB block must succeed (proving full coalescing)
        void* big = heap.allocate(15360U);
        const bool coalesced = (big != nullptr);
        if (big != nullptr)
        {
            heap.deallocate(big);
        }
        std::printf("- 16 KiB pool: alloc_ok=%d alloc_exhausted=%d checkerboard_256B=%s "
                    "full_coalesce_15KiB=%s\n",
                    alloc_ok, alloc_fail, mid_ok ? "pass" : "fail", coalesced ? "pass" : "fail");
    }

    return 0;
}
