// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file atlas_soak.cpp
/// @brief Reusable seeded multi-threaded 6-filesystem + VFS page-cache soak & fault-injection
/// runner.
///
/// Exercises simultaneously in RAM-backed storage (zero host disk/SD wear):
///   1. /lfs   - LittleFS with periodic injected storage I/O faults
///   2. /fat   - FAT16 over write-back block_cache<32>
///   3. /hfs   - Journaled HFS+ with VFS file-data page cache (write-back)
///   4. /ext2  - Native ext2 (RW) with VFS file-data page cache (write-back)
///   5. /ext4  - Native ext4 (RW, JBD2 journaled + extents + 64-bit BGD + CRC32c) with VFS page
///   cache
///   6. /exfat - Native Microsoft exFAT (NoFatChain + Allocation Bitmap + Up-Case Table)
///   7. Async  - Bare-metal async_extent_file + async_bare_metal_daq_recorder with DMA stalls &
///   CRC32

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/cache/block_cache.hpp"
#include "atlas/core/crc.hpp"
#include "atlas/exfat/exfat_volume.hpp"
#include "atlas/ext/ext_volume.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/async_file_io.hpp"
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

    [[nodiscard]] atlas::core::error read_sectors(uint64_t lba, uint32_t count,
                                                  std::span<uint8_t> out) noexcept override
    {
        if (should_fail())
        {
            return atlas::core::error::io_error;
        }
        return m_inner.read_sectors(lba, count, out);
    }

    [[nodiscard]] atlas::core::error write_sectors(uint64_t lba, uint32_t count,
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

bool dump_image_to_file(const std::string& path, const std::vector<uint8_t>& img)
{
    if (path.empty())
    {
        return true;
    }
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (f == nullptr)
    {
        return false;
    }
    const std::size_t w = std::fwrite(img.data(), 1U, img.size(), f);
    std::fclose(f);
    return w == img.size();
}

class soak_async_dma_device final : public atlas::block::async_block_device
{
public:
    soak_async_dma_device(std::span<uint8_t> backing, uint32_t sector_size = 512U,
                          uint32_t max_chunk_sectors = 16U, uint64_t dma_latency_us = 250U) noexcept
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
    [[nodiscard]] uint32_t stalls_triggered() const noexcept
    {
        return m_stalls_triggered;
    }
    [[nodiscard]] uint32_t sync_count() const noexcept
    {
        return m_sync_count;
    }

    atlas::block::block_device_info info() const noexcept override
    {
        atlas::block::block_device_info bi{};
        bi.sector_count =
            (m_sector_size > 0U) ? (static_cast<uint64_t>(m_backing.size()) / m_sector_size) : 0U;
        bi.sector_size = m_sector_size;
        bi.physical_sector_size = m_sector_size;
        bi.dma_alignment_bytes = 4U;
        bi.max_transfer_sectors = m_max_chunk;
        bi.read_only = false;
        return bi;
    }

    bool is_present() const noexcept override
    {
        return true;
    }

    atlas::core::error submit_read(uint64_t lba, uint32_t count, std::span<uint8_t> out,
                                   atlas::block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return atlas::core::error::busy;
        }
        m_active = true;
        m_kind = op_kind::read;
        m_lba = lba;
        m_count = count;
        m_read_dst = out;
        m_token_id = ++m_next_token;
        m_done_us = m_now_us + consume_latency_us();
        out_token = atlas::block::async_io_token{m_token_id};
        return atlas::core::error::ok;
    }

    atlas::core::error submit_write(uint64_t lba, uint32_t count, std::span<const uint8_t> data,
                                    atlas::block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return atlas::core::error::busy;
        }
        m_active = true;
        m_kind = op_kind::write;
        m_lba = lba;
        m_count = count;
        m_write_src = data;
        m_token_id = ++m_next_token;
        m_done_us = m_now_us + consume_latency_us();
        out_token = atlas::block::async_io_token{m_token_id};
        return atlas::core::error::ok;
    }

    atlas::core::error submit_sync(atlas::block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return atlas::core::error::busy;
        }
        m_active = true;
        m_kind = op_kind::sync;
        m_count = 0U;
        m_token_id = ++m_next_token;
        m_done_us = m_now_us + m_default_latency_us;
        out_token = atlas::block::async_io_token{m_token_id};
        return atlas::core::error::ok;
    }

    atlas::core::async_result poll(atlas::block::async_io_token token) noexcept override
    {
        if (!m_active || token.id != m_token_id)
        {
            return atlas::core::async_result{atlas::core::async_status::failed,
                                             atlas::core::error::invalid_argument, 0U};
        }
        if (m_now_us < m_done_us)
        {
            return atlas::core::async_result{atlas::core::async_status::pending,
                                             atlas::core::error::ok, 0U};
        }
        m_active = false;
        const std::size_t bytes =
            static_cast<std::size_t>(m_count) * static_cast<std::size_t>(m_sector_size);
        const std::size_t byte_off =
            static_cast<std::size_t>(m_lba) * static_cast<std::size_t>(m_sector_size);
        if (m_kind == op_kind::read)
        {
            std::memcpy(m_read_dst.data(), m_backing.data() + byte_off, bytes);
            return atlas::core::async_result{atlas::core::async_status::completed,
                                             atlas::core::error::ok, bytes};
        }
        if (m_kind == op_kind::write)
        {
            std::memcpy(m_backing.data() + byte_off, m_write_src.data(), bytes);
            return atlas::core::async_result{atlas::core::async_status::completed,
                                             atlas::core::error::ok, bytes};
        }
        ++m_sync_count;
        return atlas::core::async_result{atlas::core::async_status::completed,
                                         atlas::core::error::ok, 0U};
    }

    atlas::core::error cancel(atlas::block::async_io_token token) noexcept override
    {
        if (!m_active || token.id != m_token_id)
        {
            return atlas::core::error::invalid_argument;
        }
        return atlas::core::error::busy;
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
    uint32_t m_max_chunk{16U};
    uint64_t m_default_latency_us{250U};
    uint64_t m_next_stall_us{0U};
    uint64_t m_now_us{0U};
    uint64_t m_done_us{0U};
    bool m_active{false};
    op_kind m_kind{op_kind::read};
    uint64_t m_lba{0U};
    uint32_t m_count{0U};
    std::span<uint8_t> m_read_dst{};
    std::span<const uint8_t> m_write_src{};
    uint32_t m_token_id{0U};
    uint32_t m_next_token{0U};
    uint32_t m_stalls_triggered{0U};
    uint32_t m_sync_count{0U};
};

/// Execute one bounded bare-metal async DAQ + extent-file endurance cycle (zero dynamic alloc in
/// Atlas library objects; reusable caller-owned buffers in soak worker).
void run_async_daq_endurance_cycle(uint64_t cycle_idx, std::vector<uint8_t>& disk_mem,
                                   std::vector<uint8_t>& readback,
                                   atlas::vfs::async_bare_metal_daq_recorder<128U, 1024U>& rec,
                                   atlas::vfs::async_bare_metal_daq_recorder<8U, 1024U>& bp_rec,
                                   std::atomic<uint64_t>& frames_ok,
                                   std::atomic<uint64_t>& violations)
{
    using namespace atlas;
    constexpr std::size_t k_frame_bytes = 1024U;
    constexpr uint32_t k_frames_per_cycle = 160U; // 160 KiB across 4 non-contiguous extents
    constexpr std::array<vfs::block_extent, 4U> k_extents{{
        {16U, 80U},
        {240U, 100U},
        {480U, 80U},
        {700U, 80U},
    }}; // 340 sectors = 170 KiB

    soak_async_dma_device dev(disk_mem, 512U, 16U, 250U);
    if (rec.attach(dev, k_extents) != core::error::ok)
    {
        violations.fetch_add(1U, std::memory_order_relaxed);
        return;
    }
    rec.set_max_batch_frames(16U);

    uint64_t sim_us = 0U;
    uint32_t ticks = 0U;
    uint32_t rate_acc = 0U;
    uint64_t seq = cycle_idx * k_frames_per_cycle;
    uint32_t expected_crc = 0U;
    bool stall_armed = false;
    bool sync_req = false;

    // 1. Stream 160 frames (1.0s @ 160 KiB/s) across a 600ms simulated DMA stall (~96 frames queued
    // < 128)
    while (ticks < 1000U || !rec.is_idle())
    {
        dev.set_now_us(sim_us);
        ++ticks;
        if (!stall_armed && sim_us >= 150000ULL)
        {
            dev.arm_next_stall_us(600000ULL);
            stall_armed = true;
        }
        if (ticks <= 1000U)
        {
            rate_acc += 160U;
            while (rate_acc >= 1000U)
            {
                rate_acc -= 1000U;
                vfs::async_bare_metal_daq_recorder<128U, 1024U>::frame_lease lease{};
                if (rec.acquire_frame_lease(lease) != core::error::ok)
                {
                    violations.fetch_add(1U, std::memory_order_relaxed);
                    return;
                }
                std::memcpy(lease.data.data(), &seq, sizeof(seq));
                for (std::size_t j = 8U; j < k_frame_bytes - 4U; ++j)
                {
                    lease.data[j] = static_cast<uint8_t>(((seq * 29U) + (j * 13U)) & 0xFFU);
                }
                const uint32_t fcrc = core::crc32_ieee(lease.data.subspan(0U, k_frame_bytes - 4U));
                std::memcpy(lease.data.data() + k_frame_bytes - 4U, &fcrc, sizeof(fcrc));
                expected_crc = core::crc32_ieee_update(expected_crc, lease.data);
                if (rec.commit_frame_lease(lease) != core::error::ok)
                {
                    violations.fetch_add(1U, std::memory_order_relaxed);
                    return;
                }
                ++seq;
            }
        }
        else if (!sync_req)
        {
            rec.request_sync();
            sync_req = true;
        }

        const core::async_result r = rec.poll();
        if (r.status == core::async_status::failed || r.status == core::async_status::cancelled ||
            ticks > 10000U)
        {
            violations.fetch_add(1U, std::memory_order_relaxed);
            return;
        }
        sim_us += 1000ULL;
    }

    const vfs::daq_recorder_stats st = rec.stats();
    if (st.dropped_frames != 0U || st.written_frames != k_frames_per_cycle ||
        dev.stalls_triggered() != 1U || dev.sync_count() < 1U)
    {
        violations.fetch_add(1U, std::memory_order_relaxed);
        return;
    }

    // 2. Read back all 160 frames via async_extent_file and verify full-stream + per-frame CRC32
    vfs::async_extent_file reader(dev, k_extents);
    if (reader.start_read(0U, readback) != core::error::ok)
    {
        violations.fetch_add(1U, std::memory_order_relaxed);
        return;
    }
    core::async_result rr{};
    uint32_t rpolls = 0U;
    do
    {
        dev.set_now_us(sim_us);
        rr = reader.poll();
        sim_us += 1000ULL;
        ++rpolls;
    } while (rr.status == core::async_status::pending && rpolls < 10000U);

    if (rr.status != core::async_status::completed || rr.bytes_transferred != readback.size() ||
        core::crc32_ieee(readback) != expected_crc)
    {
        violations.fetch_add(1U, std::memory_order_relaxed);
        return;
    }

    // 3. Periodically verify explicit queue_full backpressure & mid-stall cancellation
    if ((cycle_idx % 8U) == 0U)
    {
        soak_async_dma_device bp_dev(disk_mem, 512U, 8U, 200U);
        if (bp_rec.attach(bp_dev, k_extents) != core::error::ok)
        {
            violations.fetch_add(1U, std::memory_order_relaxed);
            return;
        }
        bp_dev.set_now_us(0U);
        bp_dev.arm_next_stall_us(1000000ULL);
        std::array<uint8_t, k_frame_bytes> dummy{};
        dummy.fill(0x5AU);
        if (bp_rec.push_frame(dummy) != core::error::ok ||
            bp_rec.poll().status != core::async_status::pending)
        {
            violations.fetch_add(1U, std::memory_order_relaxed);
            return;
        }
        uint32_t qfull = 0U;
        for (int i = 0; i < 10; ++i)
        {
            const core::error pe = bp_rec.push_frame(dummy);
            if (pe == core::error::queue_full)
            {
                ++qfull;
            }
            else if (pe != core::error::ok)
            {
                violations.fetch_add(1U, std::memory_order_relaxed);
                return;
            }
        }
        if (qfull != 3U || bp_rec.stats().dropped_frames != 3U ||
            bp_rec.request_cancel() != core::error::busy)
        {
            violations.fetch_add(1U, std::memory_order_relaxed);
            return;
        }
        bp_dev.set_now_us(1100000ULL);
        const core::async_result cr = bp_rec.poll();
        if (cr.status != core::async_status::cancelled || bp_rec.is_active())
        {
            violations.fetch_add(1U, std::memory_order_relaxed);
            return;
        }
    }

    frames_ok.fetch_add(k_frames_per_cycle, std::memory_order_relaxed);
}

} // namespace

int main(int argc, char** argv)
{
    uint32_t seed = 0xA71A5U;
    int ops_per_thread = 500;
    int num_threads = 6;
    uint32_t fault_every = 37U;
    uint64_t duration_seconds = 0U;
    uint64_t report_interval_s = 60U;
    std::string profile = "desktop";
    std::string dump_ext4_path{};
    std::string dump_exfat_path{};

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
        else if (arg == "--profile")
        {
            profile = argv[i + 1];
        }
        else if (arg == "--dump-ext4")
        {
            dump_ext4_path = argv[i + 1];
        }
        else if (arg == "--dump-exfat")
        {
            dump_exfat_path = argv[i + 1];
        }
    }

    // Resource-bounded profile for 1 GiB RAM devices (e.g., Raspberry Pi 2 Model B):
    // Total RAM-backed volume memory: ~17 MiB (well within 713 MiB free RAM, zero swap/SD wear).
    const bool compact = (profile == "pi2b" || profile == "compact");
    const std::size_t fat_sectors = compact ? 8192U : 16384U;   // 4 MiB vs 8 MiB
    const std::size_t hfs_sectors = compact ? 4096U : 8192U;    // 2 MiB vs 4 MiB
    const std::size_t ext2_sectors = compact ? 4096U : 8192U;   // 2 MiB vs 4 MiB
    const std::size_t ext4_sectors = compact ? 4096U : 8192U;   // 2 MiB vs 4 MiB
    const std::size_t exfat_sectors = compact ? 8192U : 16384U; // 4 MiB vs 8 MiB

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

    std::vector<uint8_t> fat_mem(fat_sectors * 512U, 0U);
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

    std::vector<uint8_t> hfs_mem(hfs_sectors * 512U, 0U);
    sim::span_ram_block_device ram_hfs(hfs_mem);
    auto hfs_arena = std::make_unique<hfsplus::hfsplus_arena>();
    auto hfs_vol = std::make_unique<hfsplus::hfsplus_backend>(ram_hfs, *hfs_arena, false);
    if (hfs_vol->raw_volume().format(false, true) != hfsplus::k_fs_ok)
    {
        std::fprintf(stderr, "Failed to format HFS+\n");
        return 1;
    }

    std::vector<uint8_t> ext2_mem(ext2_sectors * 512U, 0U);
    sim::span_ram_block_device ram_ext2(ext2_mem);
    auto ext2_arena = std::make_unique<ext::ext_arena>();
    auto ext2_vol = std::make_unique<ext::ext_volume>(ram_ext2, *ext2_arena);
    if (ext2_vol->format(partition::destructive_authorization::authorize()) != core::error::ok)
    {
        std::fprintf(stderr, "Failed to format ext2\n");
        return 1;
    }

    std::vector<uint8_t> ext4_mem(ext4_sectors * 512U, 0U);
    sim::span_ram_block_device ram_ext4(ext4_mem);
    auto ext4_arena = std::make_unique<ext::ext_arena>();
    auto ext4_vol = std::make_unique<ext::ext_volume>(ram_ext4, *ext4_arena);
    if (ext4_vol->format_ext4(partition::destructive_authorization::authorize(), true) !=
        core::error::ok)
    {
        std::fprintf(stderr, "Failed to format ext4 with JBD2 journal\n");
        return 1;
    }

    std::vector<uint8_t> exfat_mem(exfat_sectors * 512U, 0U);
    sim::span_ram_block_device ram_exfat(exfat_mem);
    auto exfat_arena = std::make_unique<exfat::exfat_arena>();
    auto exfat_vol = std::make_unique<exfat::exfat_volume>(ram_exfat, *exfat_arena);
    if (exfat_vol->format(partition::destructive_authorization::authorize()) != core::error::ok)
    {
        std::fprintf(stderr, "Failed to format exFAT\n");
        return 1;
    }

    adapters::posix_mutex tbl_mtx;
    adapters::posix_condvar quiesce_cv;
    adapters::posix_mutex lfs_mtx, fat_mtx, hfs_mtx, ext2_mtx, ext4_mtx, exfat_mtx;
    adapters::posix_mutex hfs_pc_mtx, ext2_pc_mtx, ext4_pc_mtx;
    adapters::posix_condvar hfs_pc_cv, ext2_pc_cv, ext4_pc_cv;
    adapters::posix_monotonic_clock clk;
    observability::storage_metrics metrics;

    vfs::vfs_page_cache<16U, 512U> hfs_pcache(vfs::cache_policy::write_back,
                                              vfs::cache_backpressure::flush_when_full, &hfs_pc_mtx,
                                              &hfs_pc_cv);
    vfs::vfs_page_cache<16U, 512U> ext2_pcache(vfs::cache_policy::write_back,
                                               vfs::cache_backpressure::flush_when_full,
                                               &ext2_pc_mtx, &ext2_pc_cv);
    vfs::vfs_page_cache<16U, 512U> ext4_pcache(vfs::cache_policy::write_back,
                                               vfs::cache_backpressure::flush_when_full,
                                               &ext4_pc_mtx, &ext4_pc_cv);

    vfs::vfs_instance<8U, 64U, 16U> vfs(&tbl_mtx, &metrics, &clk, &quiesce_cv);
    if (vfs.mount("/lfs", lfs, vfs::mount_options{.volume_mutex = &lfs_mtx}) != core::error::ok ||
        vfs.mount("/fat", fat_vol, vfs::mount_options{.volume_mutex = &fat_mtx}) !=
            core::error::ok ||
        vfs.mount("/hfs", *hfs_vol,
                  vfs::mount_options{.volume_mutex = &hfs_mtx, .page_cache = &hfs_pcache}) !=
            core::error::ok ||
        vfs.mount("/ext2", *ext2_vol,
                  vfs::mount_options{.volume_mutex = &ext2_mtx, .page_cache = &ext2_pcache}) !=
            core::error::ok ||
        vfs.mount("/ext4", *ext4_vol,
                  vfs::mount_options{.volume_mutex = &ext4_mtx, .page_cache = &ext4_pcache}) !=
            core::error::ok ||
        vfs.mount("/exfat", *exfat_vol, vfs::mount_options{.volume_mutex = &exfat_mtx}) !=
            core::error::ok)
    {
        std::fprintf(stderr, "Failed to mount 6 soak volumes\n");
        return 1;
    }

    if (!ext4_vol->get_superblock().has_journal() || !ext4_vol->journal_status().present ||
        !ext4_vol->journal_status().valid)
    {
        std::fprintf(stderr, "ext4 JBD2 journal not active after mount\n");
        return 1;
    }

    fault_lfs.set_enabled(true);

    std::atomic<uint64_t> completed{0U};
    std::atomic<uint64_t> errors_handled{0U};
    std::atomic<uint64_t> integrity_violations{0U};
    std::atomic<uint64_t> async_daq_frames{0U};
    std::atomic<uint64_t> async_daq_violations{0U};

    const auto t0 = std::chrono::steady_clock::now();
    const auto deadline = t0 + std::chrono::seconds(duration_seconds);
    std::atomic<bool> stop_flag{false};

    std::thread reporter;
    if (duration_seconds > 0U && report_interval_s > 0U)
    {
        reporter = std::thread(
            [&]()
            {
                while (!stop_flag.load(std::memory_order_acquire))
                {
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                    const auto now = std::chrono::steady_clock::now();
                    const auto secs = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::seconds>(now - t0).count());
                    if (secs > 0U && (secs % report_interval_s) == 0U)
                    {
                        std::printf(
                            "[soak +%llus/%llus] profile=%s fs=6 jbd2=on completed=%llu "
                            "errors_handled=%llu injected_faults=%llu integrity_violations=%llu "
                            "async_daq_frames=%llu async_daq_violations=%llu\n",
                            static_cast<unsigned long long>(secs),
                            static_cast<unsigned long long>(duration_seconds), profile.c_str(),
                            static_cast<unsigned long long>(completed.load()),
                            static_cast<unsigned long long>(errors_handled.load()),
                            static_cast<unsigned long long>(fault_lfs.faults()),
                            static_cast<unsigned long long>(integrity_violations.load()),
                            static_cast<unsigned long long>(async_daq_frames.load()),
                            static_cast<unsigned long long>(async_daq_violations.load()));
                        std::fflush(stdout);
                    }
                    if (now >= deadline)
                    {
                        break;
                    }
                }
            });
    }

    // Bounded-RAM bare-metal async DAQ & extent-file endurance worker (~768 KiB total working set)
    std::thread async_daq_worker(
        [&]()
        {
            std::vector<uint8_t> daq_disk(1024U * 512U, 0x00U); // 512 KiB simulated media
            std::vector<uint8_t> daq_rb(160U * 1024U, 0x00U);   // 160 KiB readback buffer
            auto rec = std::make_unique<vfs::async_bare_metal_daq_recorder<128U, 1024U>>();
            auto bp_rec = std::make_unique<vfs::async_bare_metal_daq_recorder<8U, 1024U>>();
            uint64_t cycle = 0U;
            do
            {
                run_async_daq_endurance_cycle(cycle++, daq_disk, daq_rb, *rec, *bp_rec,
                                              async_daq_frames, async_daq_violations);
                if (!stop_flag.load(std::memory_order_acquire))
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            } while (!stop_flag.load(std::memory_order_acquire) &&
                     (duration_seconds == 0U || std::chrono::steady_clock::now() < deadline));
        });

    static constexpr std::array<const char*, 6U> k_mounts = {
        "/lfs", "/fat", "/hfs", "/ext2", "/ext4", "/exfat",
    };

    std::vector<std::thread> threads;
    threads.reserve(static_cast<std::size_t>(num_threads));
    for (int tid = 0; tid < num_threads; ++tid)
    {
        threads.emplace_back(
            [&, tid]()
            {
                std::mt19937 rng(seed ^ static_cast<uint32_t>(tid * 2654435761U));

                for (int iter = 0;
                     (duration_seconds > 0U) ? (std::chrono::steady_clock::now() < deadline)
                                             : (iter < ops_per_thread);
                     ++iter)
                {
                    // Rotate across all 6 filesystems so even 4 threads on Pi 2B hammer all 6 FS!
                    const char* prefix =
                        k_mounts[(static_cast<std::size_t>(tid) + static_cast<std::size_t>(iter)) %
                                 k_mounts.size()];
                    const uint32_t slot = rng() % 12U;
                    const std::string p1 = std::string(prefix) + "/soak_worker_" +
                                           std::to_string(tid) + "_slot_" + std::to_string(slot) +
                                           ".dat";
                    const std::string p2 = std::string(prefix) + "/soak_moved_" +
                                           std::to_string(tid) + "_slot_" + std::to_string(slot) +
                                           ".dat";

                    std::array<uint8_t, 132> payload{};
                    for (std::size_t j = 0; j < 128U; ++j)
                    {
                        payload[j] = static_cast<uint8_t>((rng() + j) & 0xFFU);
                    }
                    const uint32_t crc =
                        core::crc32_ieee(std::span<const uint8_t>(payload.data(), 128U));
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
                        const uint32_t calc =
                            core::crc32_ieee(std::span<const uint8_t>(rb.data(), 128U));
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
    if (async_daq_worker.joinable())
    {
        async_daq_worker.join();
    }
    if (reporter.joinable())
    {
        reporter.join();
    }

    const auto t1 = std::chrono::steady_clock::now();
    const double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    fault_lfs.set_enabled(false);
    const core::error sync_err = vfs.sync_all();
    const std::size_t leaked_handles = vfs.active_open_files();
    uint32_t hfs_fsck_errs = 0U;
    (void)hfs_vol->raw_volume().check(hfs_fsck_errs);
    (void)vfs.unmount("/lfs", false);
    (void)vfs.unmount("/fat", false);
    (void)vfs.unmount("/hfs", false);
    (void)vfs.unmount("/ext2", false);
    (void)vfs.unmount("/ext4", false);
    (void)vfs.unmount("/exfat", false);

    const bool dump_ok = dump_image_to_file(dump_ext4_path, ext4_mem) &&
                         dump_image_to_file(dump_exfat_path, exfat_mem);

    std::printf(
        "atlas_soak: profile=%s fs=6 jbd2=on seed=0x%x threads=%d duration_s=%llu completed=%llu "
        "errors_handled=%llu injected_storage_faults=%llu integrity_violations=%llu "
        "async_daq_frames=%llu async_daq_violations=%llu "
        "hfs_fsck_errs=%u leaked_handles=%zu elapsed_ms=%.2f sync=%s dump=%s\n",
        profile.c_str(), seed, num_threads, static_cast<unsigned long long>(duration_seconds),
        static_cast<unsigned long long>(completed.load()),
        static_cast<unsigned long long>(errors_handled.load()),
        static_cast<unsigned long long>(fault_lfs.faults()),
        static_cast<unsigned long long>(integrity_violations.load()),
        static_cast<unsigned long long>(async_daq_frames.load()),
        static_cast<unsigned long long>(async_daq_violations.load()), hfs_fsck_errs, leaked_handles,
        elapsed_ms, (sync_err == core::error::ok) ? "ok" : "error", dump_ok ? "ok" : "error");

    return (integrity_violations.load() == 0U && async_daq_violations.load() == 0U &&
            async_daq_frames.load() > 0U && hfs_fsck_errs == 0U && leaked_handles == 0U &&
            sync_err == core::error::ok && dump_ok &&
            (fault_every == 0U || fault_lfs.faults() > 0U))
               ? 0
               : 1;
}
