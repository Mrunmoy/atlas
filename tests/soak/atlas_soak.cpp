// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file atlas_soak.cpp
/// @brief Reusable seeded multi-threaded soak and fault-injection stress runner for Atlas.

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/cache/block_cache.hpp"
#include "atlas/core/crc.hpp"
#include "atlas/ext/ext_volume.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/page_cache.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace
{

class soak_fault_device final : public atlas::block::block_device
{
public:
    explicit soak_fault_device(atlas::block::block_device& inner, uint32_t fault_every) noexcept
        : m_inner(inner)
        , m_fault_every(fault_every)
    {
    }

    void set_enabled(bool en) noexcept
    {
        m_enabled.store(en, std::memory_order_release);
    }

    [[nodiscard]] uint64_t faults() const noexcept
    {
        return m_faults.load(std::memory_order_acquire);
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
        if (should_fail())
        {
            return atlas::core::error::io_error;
        }
        return m_inner.read_sectors(lba, count, out);
    }

    [[nodiscard]] atlas::core::error write_sectors(uint64_t lba,
                                                   uint32_t count,
                                                   std::span<const uint8_t> data) noexcept override
    {
        if (should_fail())
        {
            return atlas::core::error::io_error;
        }
        return m_inner.write_sectors(lba, count, data);
    }

    [[nodiscard]] atlas::core::error sync() noexcept override
    {
        return m_inner.sync();
    }

private:
    bool should_fail() noexcept
    {
        if (!m_enabled.load(std::memory_order_acquire) || m_fault_every == 0U)
        {
            return false;
        }
        const uint64_t seq = m_ops.fetch_add(1U, std::memory_order_relaxed) + 1U;
        if ((seq % m_fault_every) == 0U)
        {
            m_faults.fetch_add(1U, std::memory_order_release);
            return true;
        }
        return false;
    }

    atlas::block::block_device& m_inner;
    uint32_t m_fault_every{0U};
    std::atomic<bool> m_enabled{false};
    std::atomic<uint64_t> m_ops{0U};
    std::atomic<uint64_t> m_faults{0U};
};

} // namespace

int main(int argc, char** argv)
{
    uint32_t seed = 0xA71A5U;
    int ops_per_thread = 500;
    int num_threads = 4;
    uint32_t fault_every = 37U;
    uint64_t duration_seconds = 0U;
    uint64_t report_interval_s = 60U;

    for (int i = 1; i + 1 < argc; i += 2)
    {
        const std::string arg(argv[i]);
        if (arg == "--seed")
        {
            seed = static_cast<uint32_t>(std::strtoul(argv[i + 1], nullptr, 0));
        }
        else if (arg == "--ops")
        {
            ops_per_thread = std::atoi(argv[i + 1]);
        }
        else if (arg == "--threads")
        {
            num_threads = std::atoi(argv[i + 1]);
        }
        else if (arg == "--fault-every")
        {
            fault_every = static_cast<uint32_t>(std::strtoul(argv[i + 1], nullptr, 0));
        }
        else if (arg == "--duration-seconds")
        {
            duration_seconds = std::strtoull(argv[i + 1], nullptr, 0);
        }
        else if (arg == "--report-interval")
        {
            report_interval_s = std::strtoull(argv[i + 1], nullptr, 0);
        }
    }

    using namespace atlas;

    sim::static_ram_block_device<512U> ram_lfs;
    soak_fault_device fault_lfs(ram_lfs, fault_every);
    cache::block_cache<32U> cache_lfs(fault_lfs, cache::cache_config{
                                                     .policy = cache::write_policy::write_through,
                                                 });
    littlefs::littlefs_volume lfs(cache_lfs);
    if (lfs.format(partition::destructive_authorization::authorize()) != core::error::ok)
    {
        std::fprintf(stderr, "Failed to format LittleFS\n");
        return 1;
    }

    std::vector<uint8_t> fat_mem(16384U * 512U, 0U);
    sim::span_ram_block_device ram_fat(fat_mem);
    cache::block_cache<32U> cache_fat(ram_fat, cache::cache_config{
                                                   .policy = cache::write_policy::write_back,
                                               });
    fat::fat_volume fat_vol(cache_fat);
    if (fat_vol.format(partition::destructive_authorization::authorize()) != core::error::ok)
    {
        std::fprintf(stderr, "Failed to format FAT\n");
        return 1;
    }

    std::vector<uint8_t> hfs_mem(8192U * 512U, 0U);
    sim::span_ram_block_device ram_hfs(hfs_mem);
    auto hfs_arena = std::make_unique<hfsplus::hfsplus_arena>();
    auto hfs_vol = std::make_unique<hfsplus::hfsplus_backend>(ram_hfs, *hfs_arena, false);
    if (hfs_vol->raw_volume().format(false, true) != hfsplus::k_fs_ok)
    {
        std::fprintf(stderr, "Failed to format HFS+\n");
        return 1;
    }

    std::vector<uint8_t> ext_mem(8192U * 512U, 0U);
    sim::span_ram_block_device ram_ext(ext_mem);
    auto ext_arena = std::make_unique<ext::ext_arena>();
    auto ext_vol = std::make_unique<ext::ext_volume>(ram_ext, *ext_arena);
    if (ext_vol->format(partition::destructive_authorization::authorize()) != core::error::ok)
    {
        std::fprintf(stderr, "Failed to format ext2\n");
        return 1;
    }

    adapters::posix_mutex tbl_mtx;
    adapters::posix_condvar quiesce_cv;
    adapters::posix_mutex lfs_mtx;
    adapters::posix_mutex fat_mtx;
    adapters::posix_mutex hfs_mtx;
    adapters::posix_mutex ext_mtx;
    adapters::posix_mutex hfs_pc_mtx;
    adapters::posix_condvar hfs_pc_cv;
    adapters::posix_mutex ext_pc_mtx;
    adapters::posix_condvar ext_pc_cv;
    adapters::posix_monotonic_clock clk;
    observability::storage_metrics metrics;

    vfs::vfs_page_cache<16U, 512U> hfs_pcache(vfs::cache_policy::write_back,
                                              vfs::cache_backpressure::flush_when_full,
                                              &hfs_pc_mtx, &hfs_pc_cv);
    vfs::vfs_page_cache<16U, 512U> ext_pcache(vfs::cache_policy::write_back,
                                              vfs::cache_backpressure::flush_when_full,
                                              &ext_pc_mtx, &ext_pc_cv);

    vfs::vfs_instance<6U, 64U, 16U> vfs(&tbl_mtx, &metrics, &clk, &quiesce_cv);
    if (vfs.mount("/lfs", lfs, vfs::mount_options{.volume_mutex = &lfs_mtx}) != core::error::ok ||
        vfs.mount("/fat", fat_vol, vfs::mount_options{.volume_mutex = &fat_mtx}) != core::error::ok ||
        vfs.mount("/hfs", *hfs_vol,
                  vfs::mount_options{.volume_mutex = &hfs_mtx, .page_cache = &hfs_pcache}) !=
            core::error::ok ||
        vfs.mount("/ext", *ext_vol,
                  vfs::mount_options{.volume_mutex = &ext_mtx, .page_cache = &ext_pcache}) !=
            core::error::ok)
    {
        std::fprintf(stderr, "Failed to mount soak volumes\n");
        return 1;
    }

    fault_lfs.set_enabled(true);

    std::atomic<uint64_t> completed{0U};
    std::atomic<uint64_t> errors_handled{0U};
    std::atomic<uint64_t> integrity_violations{0U};

    const auto t0 = std::chrono::steady_clock::now();
    const auto deadline = t0 + std::chrono::seconds(duration_seconds);
    std::atomic<bool> stop_flag{false};

    std::thread reporter;
    if (duration_seconds > 0U && report_interval_s > 0U)
    {
        reporter = std::thread([&]() {
            while (!stop_flag.load(std::memory_order_acquire))
            {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                const auto now = std::chrono::steady_clock::now();
                const auto secs = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::seconds>(now - t0).count());
                if (secs > 0U && (secs % report_interval_s) == 0U)
                {
                    std::printf(
                        "[soak +%llus/%llus] completed=%llu errors_handled=%llu "
                        "injected_faults=%llu integrity_violations=%llu\n",
                        static_cast<unsigned long long>(secs),
                        static_cast<unsigned long long>(duration_seconds),
                        static_cast<unsigned long long>(completed.load()),
                        static_cast<unsigned long long>(errors_handled.load()),
                        static_cast<unsigned long long>(fault_lfs.faults()),
                        static_cast<unsigned long long>(integrity_violations.load()));
                    std::fflush(stdout);
                }
                if (now >= deadline)
                {
                    break;
                }
            }
        });
    }

    std::vector<std::thread> threads;
    threads.reserve(static_cast<std::size_t>(num_threads));
    for (int tid = 0; tid < num_threads; ++tid)
    {
        threads.emplace_back([&, tid]() {
            std::mt19937 rng(seed ^ static_cast<uint32_t>(tid * 2654435761U));
            const char* prefix = "/lfs";
            if (num_threads >= 4)
            {
                const int bucket = tid % 4;
                prefix = (bucket == 0) ? "/lfs"
                                       : ((bucket == 1) ? "/fat"
                                                        : ((bucket == 2) ? "/hfs" : "/ext"));
            }
            else if (num_threads >= 3)
            {
                const int bucket = tid % 3;
                prefix = (bucket == 0) ? "/lfs" : ((bucket == 1) ? "/fat" : "/hfs");
            }
            else if ((tid % 2) == 1)
            {
                prefix = "/fat";
            }

            for (int iter = 0; (duration_seconds > 0U) ? (std::chrono::steady_clock::now() < deadline)
                                                       : (iter < ops_per_thread);
                 ++iter)
            {
                const uint32_t slot = rng() % 12U;
                const std::string p1 = std::string(prefix) + "/soak_worker_" + std::to_string(tid) +
                                       "_slot_" + std::to_string(slot) + ".dat";
                const std::string p2 = std::string(prefix) + "/soak_moved_" + std::to_string(tid) +
                                       "_slot_" + std::to_string(slot) + ".dat";

                std::array<uint8_t, 132> payload{};
                for (std::size_t j = 0; j < 128U; ++j)
                {
                    payload[j] = static_cast<uint8_t>((rng() + j) & 0xFFU);
                }
                const uint32_t crc = core::crc32_ieee(std::span<const uint8_t>(payload.data(), 128U));
                std::memcpy(payload.data() + 128U, &crc, sizeof(crc));

                auto hw = vfs.open(p1, fs::open_flags::write | fs::open_flags::create |
                                           fs::open_flags::truncate);
                if (!hw.has_value())
                {
                    errors_handled.fetch_add(1U, std::memory_order_relaxed);
                    continue;
                }
                auto wn = vfs.write(hw.value(), payload);
                const core::error cerr = vfs.close(hw.value());
                if (!wn.has_value() || wn.value() != payload.size() || cerr != core::error::ok)
                {
                    errors_handled.fetch_add(1U, std::memory_order_relaxed);
                    (void)vfs.unlink(p1);
                    continue;
                }

                if (vfs.rename(p1, p2) != core::error::ok)
                {
                    errors_handled.fetch_add(1U, std::memory_order_relaxed);
                    (void)vfs.unlink(p1);
                    continue;
                }

                auto hr = vfs.open(p2, fs::open_flags::read);
                if (!hr.has_value())
                {
                    errors_handled.fetch_add(1U, std::memory_order_relaxed);
                    (void)vfs.unlink(p2);
                    continue;
                }
                std::array<uint8_t, 132> rb{};
                auto rn = vfs.read(hr.value(), rb);
                (void)vfs.close(hr.value());

                if (rn.has_value())
                {
                    uint32_t stored = 0U;
                    std::memcpy(&stored, rb.data() + 128U, sizeof(stored));
                    const uint32_t calc = core::crc32_ieee(std::span<const uint8_t>(rb.data(), 128U));
                    if (rn.value() != payload.size() || stored != calc ||
                        std::memcmp(rb.data(), payload.data(), 128U) != 0)
                    {
                        integrity_violations.fetch_add(1U, std::memory_order_relaxed);
                    }
                    else
                    {
                        completed.fetch_add(1U, std::memory_order_relaxed);
                    }
                }
                else
                {
                    errors_handled.fetch_add(1U, std::memory_order_relaxed);
                }

                (void)vfs.unlink(p2);
            }
        });
    }

    for (auto& t : threads)
    {
        t.join();
    }
    stop_flag.store(true, std::memory_order_release);
    if (reporter.joinable())
    {
        reporter.join();
    }

    const auto t1 = std::chrono::steady_clock::now();
    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();

    fault_lfs.set_enabled(false);
    const core::error sync_err = vfs.sync_all();
    const std::size_t leaked_handles = vfs.active_open_files();
    uint32_t hfs_fsck_errs = 0U;
    (void)hfs_vol->raw_volume().check(hfs_fsck_errs);
    (void)vfs.unmount("/lfs", false);
    (void)vfs.unmount("/fat", false);
    (void)vfs.unmount("/hfs", false);
    (void)vfs.unmount("/ext", false);

    std::printf(
        "atlas_soak: seed=0x%x threads=%d duration_s=%llu completed=%llu errors_handled=%llu "
        "injected_storage_faults=%llu integrity_violations=%llu hfs_fsck_errs=%u leaked_handles=%zu "
        "elapsed_ms=%.2f sync=%s\n",
        seed, num_threads, static_cast<unsigned long long>(duration_seconds),
        static_cast<unsigned long long>(completed.load()),
        static_cast<unsigned long long>(errors_handled.load()),
        static_cast<unsigned long long>(fault_lfs.faults()),
        static_cast<unsigned long long>(integrity_violations.load()),
        hfs_fsck_errs, leaked_handles, elapsed_ms,
        (sync_err == core::error::ok) ? "ok" : "error");

    return (integrity_violations.load() == 0U && hfs_fsck_errs == 0U && leaked_handles == 0U &&
            sync_err == core::error::ok && (fault_every == 0U || fault_lfs.faults() > 0U))
               ? 0
               : 1;
}
