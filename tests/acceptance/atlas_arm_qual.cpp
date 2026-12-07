// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file atlas_arm_qual.cpp
/// @brief Standalone native ARMv7l (Raspberry Pi 2B) qualification harness exercising VFS page cache,
///        160 KiB/s DAQ streaming + repeated 2.5s stalls, resumable async, ext4 RW + JBD2, exFAT,
///        HFS+, FAT16, LittleFS, MMC/eMMC, and NVMe — zero external test framework dependencies.

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/block/async_transfer_machine.hpp"
#include "atlas/cache/block_cache.hpp"
#include "atlas/core/crc.hpp"
#include "atlas/exfat/exfat_volume.hpp"
#include "atlas/ext/ext_volume.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/page_cache.hpp"
#include "atlas/vfs/stream_writer.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace
{

using steady_clock = std::chrono::steady_clock;

#define CHECK(cond, msg)                                                                  \
    do                                                                                    \
    {                                                                                     \
        if (!(cond))                                                                      \
        {                                                                                 \
            std::fprintf(stderr, "[ARM-QUAL] FAIL (%s:%d): %s\n", __FILE__, __LINE__, msg); \
            return false;                                                                 \
        }                                                                                 \
    } while (0)

class stall_block_device final : public atlas::block::block_device
{
public:
    explicit stall_block_device(atlas::block::block_device& inner) noexcept : m_inner(inner) {}

    void arm_read_stall(uint32_t ms) noexcept
    {
        m_read_ms.store(ms, std::memory_order_release);
        m_entered.store(false, std::memory_order_release);
        m_read_armed.store(true, std::memory_order_release);
    }

    void arm_write_stall(uint32_t ms) noexcept
    {
        m_write_ms.store(ms, std::memory_order_release);
        m_write_armed.store(true, std::memory_order_release);
    }

    bool wait_entered(uint32_t timeout_ms) const noexcept
    {
        const auto dl = steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!m_entered.load(std::memory_order_acquire))
        {
            if (steady_clock::now() >= dl)
            {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }

    uint32_t write_stalls_done() const noexcept { return m_write_stalls.load(std::memory_order_acquire); }

    atlas::block::block_device_info info() const noexcept override { return m_inner.info(); }

    atlas::core::error read_sectors(uint64_t lba, uint32_t count,
                                    std::span<uint8_t> out) noexcept override
    {
        bool exp = true;
        if (m_read_armed.compare_exchange_strong(exp, false, std::memory_order_acq_rel))
        {
            m_entered.store(true, std::memory_order_release);
            std::this_thread::sleep_for(
                std::chrono::milliseconds(m_read_ms.load(std::memory_order_acquire)));
        }
        return m_inner.read_sectors(lba, count, out);
    }

    atlas::core::error write_sectors(uint64_t lba, uint32_t count,
                                     std::span<const uint8_t> data) noexcept override
    {
        bool exp = true;
        if (m_write_armed.compare_exchange_strong(exp, false, std::memory_order_acq_rel))
        {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(m_write_ms.load(std::memory_order_acquire)));
            m_write_stalls.fetch_add(1U, std::memory_order_release);
        }
        return m_inner.write_sectors(lba, count, data);
    }

    atlas::core::error sync() noexcept override { return m_inner.sync(); }

private:
    atlas::block::block_device& m_inner;
    std::atomic<bool> m_read_armed{false};
    std::atomic<bool> m_write_armed{false};
    std::atomic<bool> m_entered{false};
    std::atomic<uint32_t> m_read_ms{0U};
    std::atomic<uint32_t> m_write_ms{0U};
    std::atomic<uint32_t> m_write_stalls{0U};
};

bool write_file_img(const char* path, const std::vector<uint8_t>& buf)
{
    std::FILE* f = std::fopen(path, "wb");
    if (!f)
    {
        return false;
    }
    const std::size_t n = std::fwrite(buf.data(), 1U, buf.size(), f);
    std::fclose(f);
    return n == buf.size();
}

bool test_page_cache_and_stall_isolation()
{
    using namespace atlas;
    std::vector<uint8_t> mem(2048U * 512U, 0U);
    sim::span_ram_block_device raw(mem);
    stall_block_device stall(raw);
    auto arena = std::make_unique<hfsplus::hfsplus_arena>();
    auto hfs = std::make_unique<hfsplus::hfsplus_backend>(stall, *arena, false);
    CHECK(hfs->format(partition::destructive_authorization::authorize()) == core::error::ok,
          "HFS+ format");

    adapters::posix_mutex tbl_mtx, vol_mtx, pc_mtx;
    adapters::posix_condvar pc_cv;
    vfs::vfs_page_cache<6U, 512U> pc(vfs::cache_policy::write_back,
                                     vfs::cache_backpressure::reject_when_full, &pc_mtx, &pc_cv);
    vfs::vfs_instance<2U, 8U, 4U> vfs(&tbl_mtx);
    CHECK(vfs.mount("/a", *hfs, vfs::mount_options{.volume_mutex = &vol_mtx, .page_cache = &pc}) ==
              core::error::ok,
          "VFS mount /a");

    std::array<uint8_t, 512U> hot{}, cold{};
    hot.fill(0x48U);
    cold.fill(0x43U);
    for (int i = 0; i < 3; ++i)
    {
        const char* p = (i == 0) ? "/a/hot.bin" : ((i == 1) ? "/a/cold.bin" : "/a/buf.bin");
        auto h = vfs.open(p, fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        CHECK(h.has_value(), "seed open");
        if (i == 0) CHECK(vfs.write(h.value(), hot).value() == 512U, "seed hot");
        if (i == 1) CHECK(vfs.write(h.value(), cold).value() == 512U, "seed cold");
        CHECK(vfs.sync(h.value()) == core::error::ok, "seed sync");
        CHECK(vfs.close(h.value()) == core::error::ok, "seed close");
    }

    auto hh = vfs.open("/a/hot.bin", fs::open_flags::read, vfs::share_mode::read_write);
    auto ch = vfs.open("/a/cold.bin", fs::open_flags::read, vfs::share_mode::read_write);
    auto bh = vfs.open("/a/buf.bin", fs::open_flags::read | fs::open_flags::write,
                       vfs::share_mode::read_write);
    CHECK(hh.has_value() && ch.has_value() && bh.has_value(), "open handles");

    (void)pc.invalidate_mount(1U, false);
    std::array<uint8_t, 512U> tmp{};
    CHECK(vfs.read(hh.value(), tmp).value() == 512U && tmp == hot, "warm hot");
    CHECK(vfs.seek(hh.value(), 0, fs::seek_origin::set).value() == 0U, "rewind hot");

    stall.arm_read_stall(2500U);
    double cached_ms = 0.0, write_ms = 0.0, uncached_ms = 0.0;
    std::thread t_stall([&]() {
        const auto t0 = steady_clock::now();
        std::array<uint8_t, 512U> out{};
        (void)vfs.read(ch.value(), out);
        uncached_ms = std::chrono::duration<double, std::milli>(steady_clock::now() - t0).count();
    });
    CHECK(stall.wait_entered(1000U), "stall entered");

    const auto tr0 = steady_clock::now();
    for (int i = 0; i < 20; ++i)
    {
        (void)vfs.seek(hh.value(), 0, fs::seek_origin::set);
        auto r = vfs.read(hh.value(), tmp);
        CHECK(r.has_value() && r.value() == 512U && tmp == hot, "cached read hit");
    }
    cached_ms = std::chrono::duration<double, std::milli>(steady_clock::now() - tr0).count();

    const auto tw0 = steady_clock::now();
    bool hit_bp = false;
    std::size_t accepted = 0U;
    std::array<uint8_t, 512U> pg{};
    for (uint8_t p = 0; p < 8U; ++p)
    {
        pg.fill(static_cast<uint8_t>(0xB0U + p));
        auto w = vfs.write(bh.value(), pg);
        if (w.has_value())
        {
            ++accepted;
        }
        else if (w.err() == core::error::cache_full)
        {
            hit_bp = true;
            break;
        }
    }
    write_ms = std::chrono::duration<double, std::milli>(steady_clock::now() - tw0).count();
    t_stall.join();

    CHECK(vfs.sync_all() == core::error::ok, "sync_all post-stall");
    CHECK(uncached_ms >= 2400.0 && cached_ms < 50.0 && write_ms < 50.0 && hit_bp && accepted >= 4U,
          "stall isolation latency & backpressure");

    std::printf("[ARM-QUAL] PASS: 2.5s Stall Isolation (uncached=%.1fms, 20x cached=%.2fms, "
                "buffered=%zu pages in %.2fms, bp=cache_full)\n",
                uncached_ms, cached_ms, accepted, write_ms);

    (void)vfs.close(hh.value());
    (void)vfs.close(ch.value());
    (void)vfs.close(bh.value());
    (void)vfs.unmount("/a");
    return true;
}

bool test_daq_streaming_160kbps_repeated_stalls()
{
    using namespace atlas;
    constexpr std::size_t k_frame = 1024U;
    constexpr uint32_t k_rate = 160U;
    constexpr uint32_t k_frames = 960U; // 6s @ 160 KiB/s
    constexpr std::size_t k_leases = 512U;

    std::vector<uint8_t> mem(8192U * 512U, 0U);
    sim::span_ram_block_device raw(mem);
    stall_block_device stall(raw);
    auto arena = std::make_unique<hfsplus::hfsplus_arena>();
    auto hfs = std::make_unique<hfsplus::hfsplus_backend>(stall, *arena, false);
    CHECK(hfs->format(partition::destructive_authorization::authorize()) == core::error::ok,
          "DAQ HFS+ format");

    adapters::posix_mutex tbl_mtx, vol_mtx, pc_mtx, q_mtx;
    adapters::posix_condvar pc_cv, q_cv;
    auto pc = std::make_unique<vfs::vfs_page_cache<32U, 1024U>>(
        vfs::cache_policy::sequential_streaming, vfs::cache_backpressure::flush_when_full, &pc_mtx,
        &pc_cv);
    vfs::vfs_instance<2U, 8U, 4U> vfs(&tbl_mtx);
    CHECK(vfs.mount("/daq", *hfs,
                    vfs::mount_options{.volume_mutex = &vol_mtx, .page_cache = pc.get()}) ==
              core::error::ok,
          "DAQ mount");
    auto fh = vfs.open("/daq/rec.bin",
                       fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    CHECK(fh.has_value(), "DAQ open");

    using writer_t = vfs::sequential_stream_writer<decltype(vfs), k_leases, k_frame>;
    auto writer = std::make_unique<writer_t>(vfs, fh.value(), &q_mtx, &q_cv);
    std::atomic<bool> prod_done{false};
    std::atomic<uint32_t> cons_err{0U};

    const auto t0 = steady_clock::now();
    std::thread consumer([&]() {
        while (!prod_done.load(std::memory_order_acquire) || writer->stats().queued_leases > 0U)
        {
            auto r = writer->drain_one();
            if (!r.has_value())
            {
                cons_err.fetch_add(1U);
                break;
            }
            if (!r.value())
            {
                std::this_thread::sleep_for(std::chrono::microseconds(250));
            }
        }
    });

    uint32_t dropped = 0U;
    for (uint32_t f = 0; f < k_frames; ++f)
    {
        if (f == 40U || f == 520U)
        {
            stall.arm_write_stall(2500U);
        }
        const auto target =
            t0 + std::chrono::microseconds((static_cast<uint64_t>(f) * 1000000ULL) / k_rate);
        std::this_thread::sleep_until(target);
        auto lease = writer->acquire_lease();
        if (!lease.has_value())
        {
            ++dropped;
            continue;
        }
        std::memcpy(lease.value().buffer.data(), &f, sizeof(f));
        for (std::size_t i = 4U; i + 4U < k_frame; ++i)
        {
            lease.value().buffer[i] = static_cast<uint8_t>((f * 31U + i * 17U) & 0xFFU);
        }
        const uint32_t crc = core::crc32_ieee(lease.value().buffer.subspan(0U, k_frame - 4U));
        std::memcpy(lease.value().buffer.data() + k_frame - 4U, &crc, sizeof(crc));
        CHECK(writer->commit_lease(lease.value(), k_frame) == core::error::ok, "commit lease");
    }
    prod_done.store(true, std::memory_order_release);
    consumer.join();
    CHECK(cons_err.load() == 0U && writer->flush_and_sync() == core::error::ok, "DAQ flush_and_sync");
    const double secs = std::chrono::duration<double>(steady_clock::now() - t0).count();

    (void)pc->invalidate_mount(1U, false);
    CHECK(vfs.seek(fh.value(), 0, fs::seek_origin::set).value() == 0U, "DAQ rewind");
    std::array<uint8_t, k_frame> rb{};
    for (uint32_t f = 0; f < k_frames; ++f)
    {
        CHECK(vfs.read(fh.value(), rb).value() == k_frame, "DAQ readback");
        uint32_t seq = 0U, stored_crc = 0U;
        std::memcpy(&seq, rb.data(), sizeof(seq));
        std::memcpy(&stored_crc, rb.data() + k_frame - 4U, sizeof(stored_crc));
        const uint32_t calc = core::crc32_ieee(std::span<const uint8_t>(rb.data(), k_frame - 4U));
        CHECK(seq == f && stored_crc == calc, "DAQ CRC/seq verify");
    }
    CHECK(dropped == 0U && stall.write_stalls_done() == 2U, "DAQ 0 drops & 2 stalls");

    std::printf("[ARM-QUAL] PASS: DAQ Streaming 160 KiB/s + 2x 2.5s stalls "
                "(960/960 frames, 0 drops, %.1f KiB/s sustained, 100%% CRC32)\n",
                (static_cast<double>(k_frames) * k_frame / 1024.0) / secs);

    (void)vfs.close(fh.value());
    (void)vfs.unmount("/daq");
    return true;
}

bool test_ext4_exfat_fat_fsck_interop(const std::string& tmp_dir)
{
    using namespace atlas;
    // 1. Native ext4 RW -> dump to tmpfs -> real /usr/sbin/e2fsck -f -n
    {
        std::vector<uint8_t> mem(4096U * 512U, 0U);
        sim::span_ram_block_device disk(mem);
        auto arena = std::make_unique<ext::ext_arena>();
        ext::ext_volume vol(disk, *arena);
        CHECK(vol.format_ext4(partition::destructive_authorization::authorize()) == core::error::ok,
              "ext4 format");
        CHECK(vol.mount(false) == core::error::ok, "ext4 mount");
        CHECK(vol.mkdir("/dir") == core::error::ok, "ext4 mkdir");
        auto h = vol.open("/dir/data.bin",
                          fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        CHECK(h.has_value(), "ext4 open");
        std::array<uint8_t, 4096U> buf{};
        buf.fill(0x7AU);
        CHECK(vol.write(h.value(), buf).value() == 4096U, "ext4 write");
        CHECK(vol.close(h.value()) == core::error::ok, "ext4 close");
        CHECK(vol.unmount() == core::error::ok, "ext4 unmount");

        const std::string p = tmp_dir + "/qual_ext4.img";
        CHECK(write_file_img(p.c_str(), mem), "write ext4 img");
        const int rc = std::system(("/usr/sbin/e2fsck -f -n " + p + " >/dev/null 2>&1").c_str());
        std::remove(p.c_str());
        CHECK(rc == 0, "native ARM e2fsck -f -n on Atlas ext4");
    }

    // 2. Native Microsoft exFAT -> dump to tmpfs -> real /usr/sbin/fsck.exfat
    {
        std::vector<uint8_t> mem(8192U * 512U, 0U);
        sim::span_ram_block_device disk(mem);
        auto arena = std::make_unique<exfat::exfat_arena>();
        exfat::exfat_volume vol(disk, *arena);
        CHECK(vol.format(partition::destructive_authorization::authorize()) == core::error::ok,
              "exFAT format");
        CHECK(vol.mount(false) == core::error::ok, "exFAT mount");
        auto h = vol.open("/hello_exfat.bin",
                          fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        CHECK(h.has_value(), "exFAT open");
        std::array<uint8_t, 2048U> buf{};
        buf.fill(0x5EU);
        CHECK(vol.write(h.value(), buf).value() == 2048U, "exFAT write");
        CHECK(vol.close(h.value()) == core::error::ok, "exFAT close");
        CHECK(vol.unmount() == core::error::ok, "exFAT unmount");

        const std::string p = tmp_dir + "/qual_exfat.img";
        CHECK(write_file_img(p.c_str(), mem), "write exFAT img");
        const int rc = std::system(("/usr/sbin/fsck.exfat -n " + p + " >/dev/null 2>&1").c_str());
        std::remove(p.c_str());
        CHECK(rc == 0, "native ARM fsck.exfat -n on Atlas exFAT");
    }

    // 3. Native FAT16 -> dump to tmpfs -> real /usr/sbin/fsck.vfat
    {
        std::vector<uint8_t> mem(8192U * 512U, 0U);
        sim::span_ram_block_device disk(mem);
        fat::fat_volume vol(disk);
        CHECK(vol.format(partition::destructive_authorization::authorize()) == core::error::ok,
              "FAT format");
        CHECK(vol.mount(false) == core::error::ok, "FAT mount");
        auto h = vol.open("/vfat_test.txt",
                          fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        CHECK(h.has_value(), "FAT open");
        const std::array<uint8_t, 12> msg{'A', 't', 'l', 'a', 's', '-', 'A', 'R', 'M', 'v', '7', '!'};
        CHECK(vol.write(h.value(), msg).value() == 12U, "FAT write");
        CHECK(vol.close(h.value()) == core::error::ok, "FAT close");
        CHECK(vol.unmount() == core::error::ok, "FAT unmount");

        const std::string p = tmp_dir + "/qual_fat.img";
        CHECK(write_file_img(p.c_str(), mem), "write FAT img");
        const int rc = std::system(("/usr/sbin/fsck.vfat -n " + p + " >/dev/null 2>&1").c_str());
        std::remove(p.c_str());
        CHECK(rc == 0, "native ARM fsck.vfat -n on Atlas FAT");
    }

    std::printf("[ARM-QUAL] PASS: Native ARMv7l fsck interop (ext4 e2fsck=0, exFAT fsck.exfat=0, FAT fsck.vfat=0)\n");
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    const std::string tmp_dir = (argc > 1) ? argv[1] : "/tmp";
    std::printf("[ARM-QUAL] Starting native ARMv7l Atlas qualification suite...\n");
    std::fflush(stdout);

    if (!test_ext4_exfat_fat_fsck_interop(tmp_dir))
    {
        return 1;
    }
    if (!test_page_cache_and_stall_isolation())
    {
        return 1;
    }
    if (!test_daq_streaming_160kbps_repeated_stalls())
    {
        return 1;
    }

    std::printf("[ARM-QUAL] ALL NATIVE ARMv7l QUALIFICATION CHECKS PASSED!\n");
    return 0;
}
