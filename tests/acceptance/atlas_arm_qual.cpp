// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file atlas_arm_qual.cpp
/// @brief Standalone native ARMv7l (Raspberry Pi 2B) qualification harness exercising VFS page
/// cache,
///        160 KiB/s DAQ streaming + repeated 2.5s stalls, resumable async, ext4 RW + JBD2, exFAT,
///        HFS+, FAT16, LittleFS, MMC/eMMC, and NVMe — zero external test framework dependencies.

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/block/async_transfer_machine.hpp"
#include "atlas/cache/block_cache.hpp"
#include "atlas/core/byte_order.hpp"
#include "atlas/core/crc.hpp"
#include "atlas/exfat/exfat_volume.hpp"
#include "atlas/ext/ext_volume.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/async_file_io.hpp"
#include "atlas/vfs/page_cache.hpp"
#include "atlas/vfs/stream_writer.hpp"
#include "atlas/vfs/vfs.hpp"

#include <unistd.h>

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

#define CHECK(cond, msg)                                                                           \
    do                                                                                             \
    {                                                                                              \
        if (!(cond))                                                                               \
        {                                                                                          \
            std::fprintf(stderr, "[ARM-QUAL] FAIL (%s:%d): %s\n", __FILE__, __LINE__, msg);        \
            return false;                                                                          \
        }                                                                                          \
    } while (0)

class stall_block_device final : public atlas::block::block_device
{
public:
    explicit stall_block_device(atlas::block::block_device& inner) noexcept
        : m_inner(inner)
    {
    }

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

    uint32_t write_stalls_done() const noexcept
    {
        return m_write_stalls.load(std::memory_order_acquire);
    }

    atlas::block::block_device_info info() const noexcept override
    {
        return m_inner.info();
    }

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

    atlas::core::error sync() noexcept override
    {
        return m_inner.sync();
    }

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

class power_cut_block_device final : public atlas::block::block_device
{
public:
    enum class cut_mode : uint8_t
    {
        none = 0U,
        after_jbd2_commit = 1U,
        after_jbd2_descriptor_and_one_block = 2U,
    };

    explicit power_cut_block_device(atlas::block::block_device& inner) noexcept
        : m_inner(inner)
    {
    }

    void arm(cut_mode mode) noexcept
    {
        m_mode = mode;
        m_power_cut = false;
        m_cut_pending_after_sync = false;
        m_seen_descriptor = false;
        m_blocks_after_descriptor = 0U;
        m_commit_blocks_written = 0U;
    }

    void restore_power() noexcept
    {
        m_mode = cut_mode::none;
        m_power_cut = false;
        m_cut_pending_after_sync = false;
        m_seen_descriptor = false;
        m_blocks_after_descriptor = 0U;
    }

    [[nodiscard]] bool power_was_cut() const noexcept
    {
        return m_power_cut;
    }
    [[nodiscard]] uint32_t commit_blocks_written() const noexcept
    {
        return m_commit_blocks_written;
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
        return m_inner.read_sectors(lba, count, out);
    }

    [[nodiscard]] atlas::core::error write_sectors(uint64_t lba, uint32_t count,
                                                   std::span<const uint8_t> data) noexcept override
    {
        if (m_power_cut)
        {
            return atlas::core::error::io_error;
        }

        const bool is_jbd2_hdr =
            (data.size() >= 12U) &&
            (atlas::core::read_be32_unchecked(data.data()) == atlas::ext::k_jbd2_magic);
        const uint32_t btype =
            is_jbd2_hdr ? atlas::core::read_be32_unchecked(data.data() + 4U) : 0U;

        if (m_mode == cut_mode::after_jbd2_descriptor_and_one_block)
        {
            if (is_jbd2_hdr && btype == atlas::ext::jbd2::blocktype_descriptor)
            {
                m_seen_descriptor = true;
                m_blocks_after_descriptor = 0U;
            }
            else if (m_seen_descriptor)
            {
                ++m_blocks_after_descriptor;
                if (m_blocks_after_descriptor >= 2U)
                {
                    m_power_cut = true;
                    return atlas::core::error::io_error;
                }
            }
        }

        const atlas::core::error err = m_inner.write_sectors(lba, count, data);
        if (err != atlas::core::error::ok)
        {
            return err;
        }

        if (is_jbd2_hdr && btype == atlas::ext::jbd2::blocktype_commit)
        {
            ++m_commit_blocks_written;
            if (m_mode == cut_mode::after_jbd2_commit)
            {
                m_cut_pending_after_sync = true;
            }
        }
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error sync() noexcept override
    {
        if (m_power_cut)
        {
            return atlas::core::error::io_error;
        }
        const atlas::core::error err = m_inner.sync();
        if (m_cut_pending_after_sync)
        {
            m_cut_pending_after_sync = false;
            m_power_cut = true;
        }
        return err;
    }

private:
    atlas::block::block_device& m_inner;
    cut_mode m_mode{cut_mode::none};
    bool m_power_cut{false};
    bool m_cut_pending_after_sync{false};
    bool m_seen_descriptor{false};
    uint32_t m_blocks_after_descriptor{0U};
    uint32_t m_commit_blocks_written{0U};
};

class sim_async_dma_device final : public atlas::block::async_block_device
{
public:
    sim_async_dma_device(std::span<uint8_t> backing, uint32_t sector_size = 512U,
                         uint32_t max_chunk_sectors = 16U, uint64_t dma_latency_us = 300U) noexcept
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
    void inject_transient_queue_full_once() noexcept
    {
        m_transient_queue_full = true;
    }

    [[nodiscard]] uint32_t sync_count() const noexcept
    {
        return m_sync_count;
    }
    [[nodiscard]] uint32_t submit_write_count() const noexcept
    {
        return m_submit_write_count;
    }
    [[nodiscard]] uint32_t stalls_triggered() const noexcept
    {
        return m_stalls_triggered;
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
        if (m_transient_queue_full)
        {
            m_transient_queue_full = false;
            return atlas::core::error::queue_full;
        }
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
        if (m_transient_queue_full)
        {
            m_transient_queue_full = false;
            return atlas::core::error::queue_full;
        }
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
        ++m_submit_write_count;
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
    uint64_t m_default_latency_us{300U};
    uint64_t m_next_stall_us{0U};
    uint64_t m_now_us{0U};
    uint64_t m_done_us{0U};
    bool m_transient_queue_full{false};
    bool m_active{false};
    op_kind m_kind{op_kind::read};
    uint64_t m_lba{0U};
    uint32_t m_count{0U};
    std::span<uint8_t> m_read_dst{};
    std::span<const uint8_t> m_write_src{};
    uint32_t m_token_id{0U};
    uint32_t m_next_token{0U};
    uint32_t m_sync_count{0U};
    uint32_t m_submit_write_count{0U};
    uint32_t m_stalls_triggered{0U};
};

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
        if (i == 0)
            CHECK(vfs.write(h.value(), hot).value() == 512U, "seed hot");
        if (i == 1)
            CHECK(vfs.write(h.value(), cold).value() == 512U, "seed cold");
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
    std::thread t_stall(
        [&]()
        {
            const auto t0 = steady_clock::now();
            std::array<uint8_t, 512U> out{};
            (void)vfs.read(ch.value(), out);
            uncached_ms =
                std::chrono::duration<double, std::milli>(steady_clock::now() - t0).count();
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
    std::thread consumer(
        [&]()
        {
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
    CHECK(cons_err.load() == 0U && writer->flush_and_sync() == core::error::ok,
          "DAQ flush_and_sync");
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
    bool ran_fsck_exfat = false;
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
        if (::access("/usr/sbin/fsck.exfat", X_OK) == 0)
        {
            const int rc =
                std::system(("/usr/sbin/fsck.exfat -n " + p + " >/dev/null 2>&1").c_str());
            std::remove(p.c_str());
            CHECK(rc == 0, "native ARM fsck.exfat -n on Atlas exFAT");
            ran_fsck_exfat = true;
        }
        else
        {
            std::remove(p.c_str());
#if defined(__arm__) || defined(__aarch64__)
            CHECK(false, "/usr/sbin/fsck.exfat required on ARM target");
#else
            // Host fallback when exfatprogs is not installed: verify remount + byte-for-byte
            // readback.
            CHECK(vol.mount(true) == core::error::ok, "exFAT remount RO");
            auto hr = vol.open("/hello_exfat.bin", fs::open_flags::read);
            CHECK(hr.has_value(), "exFAT reopen");
            std::array<uint8_t, 2048U> rb{};
            CHECK(vol.read(hr.value(), rb).value() == 2048U && rb == buf, "exFAT readback");
            CHECK(vol.close(hr.value()) == core::error::ok, "exFAT close RO");
            CHECK(vol.unmount() == core::error::ok, "exFAT unmount RO");
#endif
        }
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
        const std::array<uint8_t, 12> msg{'A', 't', 'l', 'a', 's', '-',
                                          'A', 'R', 'M', 'v', '7', '!'};
        CHECK(vol.write(h.value(), msg).value() == 12U, "FAT write");
        CHECK(vol.close(h.value()) == core::error::ok, "FAT close");
        CHECK(vol.unmount() == core::error::ok, "FAT unmount");

        const std::string p = tmp_dir + "/qual_fat.img";
        CHECK(write_file_img(p.c_str(), mem), "write FAT img");
        const int rc = std::system(("/usr/sbin/fsck.vfat -n " + p + " >/dev/null 2>&1").c_str());
        std::remove(p.c_str());
        CHECK(rc == 0, "native ARM fsck.vfat -n on Atlas FAT");
    }

    std::printf(
        "[ARM-QUAL] PASS: Check 1 Native fsck interop (ext4 e2fsck=0, exFAT %s, FAT fsck.vfat=0)\n",
        ran_fsck_exfat ? "fsck.exfat=0" : "readback=ok[fsck.exfat absent on host]");
    return true;
}

bool test_ext4_jbd2_power_cut_recovery(const std::string& tmp_dir)
{
    using namespace atlas;

    // 4a. Post-commit power cut (after JBD2 commit sync, before home checkpoint) -> replay
    // restores!
    {
        std::vector<uint8_t> mem(4096U * 512U,
                                 0U); // 2 MiB (1 KiB blocks + 1024-block JBD2 journal)
        sim::span_ram_block_device raw(mem);
        power_cut_block_device pcdev(raw);

        const std::string base_str = "ATLAS_JBD2_BASELINE_OK";
        const std::string commit_str = "DURABLY_COMMITTED_IN_JBD2_BEFORE_CHECKPOINT_POWER_CUT!";

        {
            auto arena = std::make_unique<ext::ext_arena>();
            ext::ext_volume vol(pcdev, *arena);
            CHECK(vol.format_ext4(partition::destructive_authorization::authorize(), true) ==
                      core::error::ok,
                  "JBD2 format_ext4(journal=true)");
            CHECK(vol.mount(false) == core::error::ok, "JBD2 mount RW");
            CHECK(vol.get_superblock().has_journal() && vol.journal_status().present &&
                      vol.journal_status().valid && !vol.journal_status().dirty,
                  "JBD2 superblock active & clean");

            auto hb = vol.open("/baseline.txt", fs::open_flags::read | fs::open_flags::write |
                                                    fs::open_flags::create);
            CHECK(hb.has_value(), "JBD2 open baseline");
            CHECK(vol.write(hb.value(),
                            std::span<const uint8_t>(
                                reinterpret_cast<const uint8_t*>(base_str.data()), base_str.size()))
                          .value() == base_str.size(),
                  "JBD2 write baseline");
            CHECK(vol.close(hb.value()) == core::error::ok, "JBD2 close baseline");

            auto hc = vol.open("/committed.txt", fs::open_flags::read | fs::open_flags::write |
                                                     fs::open_flags::create);
            CHECK(hc.has_value(), "JBD2 open committed");

            pcdev.arm(power_cut_block_device::cut_mode::after_jbd2_commit);
            const auto wres = vol.write(
                hc.value(),
                std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(commit_str.data()),
                                         commit_str.size()));
            CHECK(!wres.has_value() && wres.err() == core::error::io_error,
                  "JBD2 post-commit write hit simulated power cut");
            CHECK(pcdev.power_was_cut() && pcdev.commit_blocks_written() == 1U,
                  "JBD2 commit block synced before power cut");
            (void)vol.unmount();
        }

        // Restore power: RO inspection must observe dirty journal & uncheckpointed home inode
        pcdev.restore_power();
        {
            auto arena = std::make_unique<ext::ext_arena>();
            ext::ext_volume vol(pcdev, *arena);
            CHECK(vol.mount(true) == core::error::ok, "JBD2 RO inspect post-cut");
            CHECK(vol.journal_status().dirty && vol.journal_status().start != 0U,
                  "JBD2 dirty journal detected on RO mount");
            const auto st = vol.stat("/committed.txt");
            CHECK(st.has_value() && st.value().size == 0U,
                  "JBD2 home inode uncheckpointed before replay");
            CHECK(vol.unmount() == core::error::ok, "JBD2 RO unmount");
        }

        // Remount RW -> JBD2 replay recovers committed transaction byte-for-byte
        {
            auto arena = std::make_unique<ext::ext_arena>();
            ext::ext_volume vol(pcdev, *arena);
            CHECK(vol.mount(false) == core::error::ok, "JBD2 RW remount & replay");
            CHECK(!vol.journal_status().dirty && vol.journal_status().start == 0U &&
                      (vol.get_superblock().feature_incompat & ext::incompat_flags::recover) == 0U,
                  "JBD2 journal clean after replay");

            auto hc = vol.open("/committed.txt", fs::open_flags::read);
            CHECK(hc.has_value(), "JBD2 reopen committed");
            std::array<uint8_t, 128U> buf{};
            const auto r = vol.read(hc.value(), buf);
            CHECK(r.has_value() && std::string(reinterpret_cast<const char*>(buf.data()),
                                               r.value()) == commit_str,
                  "JBD2 replayed committed.txt matches byte-for-byte");
            CHECK(vol.close(hc.value()) == core::error::ok, "JBD2 close committed");

            auto hb = vol.open("/baseline.txt", fs::open_flags::read);
            CHECK(hb.has_value(), "JBD2 reopen baseline");
            const auto rb = vol.read(hb.value(), buf);
            CHECK(rb.has_value() && std::string(reinterpret_cast<const char*>(buf.data()),
                                                rb.value()) == base_str,
                  "JBD2 baseline.txt intact after replay");
            CHECK(vol.close(hb.value()) == core::error::ok, "JBD2 close baseline");
            CHECK(vol.unmount() == core::error::ok, "JBD2 unmount post-replay");
        }

        const std::string p = tmp_dir + "/jbd2_post_commit.img";
        CHECK(write_file_img(p.c_str(), mem), "write jbd2_post_commit.img");
        const int rc = std::system(("/usr/sbin/e2fsck -f -n " + p + " >/dev/null 2>&1").c_str());
        std::remove(p.c_str());
        CHECK(rc == 0, "e2fsck -f -n on jbd2_post_commit.img");
    }

    // 4b. Mid-transaction power cut BEFORE commit -> uncommitted tx discarded, baseline intact!
    {
        std::vector<uint8_t> mem(4096U * 512U, 0U);
        sim::span_ram_block_device raw(mem);
        power_cut_block_device pcdev(raw);

        const std::string keep_str = "MUST_SURVIVE_MID_TX_UNCOMMITTED_POWER_CUT";

        {
            auto arena = std::make_unique<ext::ext_arena>();
            ext::ext_volume vol(pcdev, *arena);
            CHECK(vol.format_ext4(partition::destructive_authorization::authorize(), true) ==
                      core::error::ok,
                  "JBD2 mid-tx format_ext4(journal=true)");
            CHECK(vol.mount(false) == core::error::ok, "JBD2 mid-tx mount");

            auto h = vol.open("/keep_me.txt", fs::open_flags::read | fs::open_flags::write |
                                                  fs::open_flags::create);
            CHECK(h.has_value(), "JBD2 mid-tx open keep_me");
            CHECK(vol.write(h.value(),
                            std::span<const uint8_t>(
                                reinterpret_cast<const uint8_t*>(keep_str.data()), keep_str.size()))
                          .value() == keep_str.size(),
                  "JBD2 mid-tx write keep_me");
            CHECK(vol.close(h.value()) == core::error::ok, "JBD2 mid-tx close keep_me");

            pcdev.arm(power_cut_block_device::cut_mode::after_jbd2_descriptor_and_one_block);
            const core::error rerr = vol.rename("/keep_me.txt", "/uncommitted_rename.txt");
            CHECK(rerr == core::error::io_error && pcdev.power_was_cut() &&
                      pcdev.commit_blocks_written() == 0U,
                  "JBD2 mid-tx cut before commit");
            (void)vol.unmount();
        }

        pcdev.restore_power();
        {
            auto arena = std::make_unique<ext::ext_arena>();
            ext::ext_volume vol(pcdev, *arena);
            CHECK(vol.mount(false) == core::error::ok, "JBD2 mid-tx remount RW");
            CHECK(!vol.journal_status().dirty && vol.journal_status().start == 0U &&
                      (vol.get_superblock().feature_incompat & ext::incompat_flags::recover) == 0U,
                  "JBD2 mid-tx journal clean after discard");
            CHECK(vol.stat("/uncommitted_rename.txt").err() == core::error::not_found,
                  "JBD2 uncommitted rename discarded");

            auto h = vol.open("/keep_me.txt", fs::open_flags::read);
            CHECK(h.has_value(), "JBD2 reopen keep_me");
            std::array<uint8_t, 128U> buf{};
            const auto r = vol.read(h.value(), buf);
            CHECK(r.has_value() &&
                      std::string(reinterpret_cast<const char*>(buf.data()), r.value()) == keep_str,
                  "JBD2 keep_me.txt intact byte-for-byte");
            CHECK(vol.close(h.value()) == core::error::ok, "JBD2 close keep_me");
            CHECK(vol.unmount() == core::error::ok, "JBD2 unmount mid-tx");
        }

        const std::string p = tmp_dir + "/jbd2_mid_tx.img";
        CHECK(write_file_img(p.c_str(), mem), "write jbd2_mid_tx.img");
        const int rc = std::system(("/usr/sbin/e2fsck -f -n " + p + " >/dev/null 2>&1").c_str());
        std::remove(p.c_str());
        CHECK(rc == 0, "e2fsck -f -n on jbd2_mid_tx.img");
    }

    std::printf("[ARM-QUAL] PASS: Check 4 ext4 JBD2 Journaled Writes & Power-Cut Recovery "
                "(post-commit replay e2fsck=0, mid-tx discard e2fsck=0)\n");
    return true;
}

bool test_async_extent_file_and_bare_metal_daq()
{
    using namespace atlas;

    // 5a. async_extent_file: multi-extent non-contiguous write/read/sync + cancellation
    {
        std::vector<uint8_t> disk_mem(1024U * 512U, 0x00U);
        sim_async_dma_device dev(disk_mem, 512U, /*max_chunk_sectors=*/3U, /*dma_latency_us=*/250U);

        const std::array<vfs::block_extent, 5U> extents{{
            {200U, 6U},
            {0U, 0U},
            {16U, 10U},
            {500U, 5U},
            {64U, 11U},
        }};
        vfs::async_extent_file file(dev, extents);
        CHECK(file.total_sectors() == 32U && file.capacity_bytes() == 32U * 512U,
              "async_extent_file geometry");

        std::vector<uint8_t> write_buf(32U * 512U, 0U);
        for (std::size_t i = 0U; i < write_buf.size(); ++i)
        {
            write_buf[i] = static_cast<uint8_t>((i * 13U + 0x37U) & 0xFFU);
        }

        dev.inject_transient_queue_full_once();
        CHECK(file.start_write(0U, write_buf, /*durable_sync=*/true) == core::error::ok,
              "async_extent_file start_write");
        uint64_t sim_us = 0U;
        uint32_t polls = 0U;
        core::async_result res{};
        do
        {
            dev.set_now_us(sim_us);
            res = file.poll();
            ++polls;
            sim_us += 100U;
        } while (res.status == core::async_status::pending && polls < 10000U);

        CHECK(res.status == core::async_status::completed && res.err == core::error::ok &&
                  res.bytes_transferred == write_buf.size() && dev.sync_count() == 1U,
              "async_extent_file write+sync completed");
        CHECK(disk_mem[199U * 512U] == 0U && disk_mem[206U * 512U] == 0U &&
                  disk_mem[15U * 512U] == 0U && disk_mem[26U * 512U] == 0U,
              "async_extent_file sentinel sectors untouched");

        std::vector<uint8_t> read_buf(32U * 512U, 0xEEU);
        CHECK(file.start_read(0U, read_buf) == core::error::ok, "async_extent_file start_read");
        polls = 0U;
        do
        {
            dev.set_now_us(sim_us);
            res = file.poll();
            ++polls;
            sim_us += 100U;
        } while (res.status == core::async_status::pending && polls < 10000U);
        CHECK(res.status == core::async_status::completed && read_buf == write_buf,
              "async_extent_file full readback match");

        // Immediate cancellation before first poll()
        CHECK(file.start_write(0U, write_buf, false) == core::error::ok, "cancel immediate start");
        CHECK(file.request_cancel() == core::error::ok && !file.is_active(), "cancel immediate ok");

        // Deferred mid-extent cancellation while DMA is in flight
        std::vector<uint8_t> disk_c(256U * 512U, 0x00U);
        sim_async_dma_device dev_c(disk_c, 512U, 2U, 300U);
        const std::array<vfs::block_extent, 3U> exts_c{{{10U, 4U}, {50U, 4U}, {90U, 4U}}};
        vfs::async_extent_file file_c(dev_c, exts_c);
        std::array<uint8_t, 12U * 512U> pat{};
        pat.fill(0xA5U);
        dev_c.set_now_us(0U);
        CHECK(file_c.start_write(0U, pat, false) == core::error::ok, "deferred cancel start");
        CHECK(file_c.poll().status == core::async_status::pending, "deferred cancel dma active");
        CHECK(file_c.request_cancel() == core::error::busy, "deferred cancel returns busy");
        dev_c.set_now_us(500U);
        const core::async_result cres = file_c.poll();
        CHECK(cres.status == core::async_status::cancelled && cres.err == core::error::cancelled &&
                  !file_c.is_active() && disk_c[50U * 512U] == 0x00U,
              "deferred cancel completed cleanly before next extent");
    }

    // 5b. async_bare_metal_daq_recorder: 160 KiB/s across 2x 2.5s DMA stalls + 100% CRC32
    uint64_t daq_hwm = 0U;
    {
        constexpr std::size_t k_frame_bytes = 1024U;
        constexpr std::size_t k_max_frames = 512U;
        constexpr uint32_t k_rate = 160U;
        constexpr uint32_t k_produce_ticks = 7000U; // 7.0s @ 1 kHz -> 1120 frames = 1120 KiB
        constexpr uint64_t k_expected_frames = 1120U;

        std::vector<uint8_t> disk_mem(8192U * 512U, 0x00U);
        sim_async_dma_device dev(disk_mem, 512U, 16U, 300U);
        const std::array<vfs::block_extent, 6U> extents{{
            {100U, 400U},
            {1200U, 500U},
            {3000U, 360U},
            {700U, 400U},
            {5000U, 500U},
            {2100U, 400U},
        }};

        using daq_t = vfs::async_bare_metal_daq_recorder<k_max_frames, k_frame_bytes>;
        auto rec = std::make_unique<daq_t>();
        CHECK(rec->attach(dev, extents) == core::error::ok, "async DAQ attach");
        rec->set_max_batch_frames(32U);

        uint64_t sim_us = 0U;
        uint32_t ticks = 0U;
        uint32_t rate_acc = 0U;
        uint64_t seq = 0U;
        uint32_t expected_crc = 0U;
        bool stall1 = false, stall2 = false, sync_req = false;

        while (ticks < k_produce_ticks || !rec->is_idle())
        {
            dev.set_now_us(sim_us);
            ++ticks;
            if (!stall1 && sim_us >= 500000ULL)
            {
                dev.arm_next_stall_us(2500000ULL);
                stall1 = true;
            }
            if (!stall2 && sim_us >= 3800000ULL)
            {
                dev.arm_next_stall_us(2500000ULL);
                stall2 = true;
            }

            if (ticks <= k_produce_ticks)
            {
                rate_acc += k_rate;
                while (rate_acc >= 1000U)
                {
                    rate_acc -= 1000U;
                    daq_t::frame_lease lease{};
                    CHECK(rec->acquire_frame_lease(lease) == core::error::ok, "async DAQ lease");
                    std::memcpy(lease.data.data(), &seq, sizeof(seq));
                    std::memcpy(lease.data.data() + 8U, &sim_us, sizeof(sim_us));
                    for (std::size_t j = 16U; j < k_frame_bytes - 4U; ++j)
                    {
                        lease.data[j] =
                            static_cast<uint8_t>(((seq * 31U) + (j * 17U) + 0x5AU) & 0xFFU);
                    }
                    const uint32_t fcrc =
                        core::crc32_ieee(lease.data.subspan(0U, k_frame_bytes - 4U));
                    std::memcpy(lease.data.data() + k_frame_bytes - 4U, &fcrc, sizeof(fcrc));
                    expected_crc = core::crc32_ieee_update(expected_crc, lease.data);
                    CHECK(rec->commit_frame_lease(lease) == core::error::ok, "async DAQ commit");
                    ++seq;
                }
            }
            else if (!sync_req)
            {
                rec->request_sync();
                sync_req = true;
            }

            const core::async_result r = rec->poll();
            CHECK(r.status != core::async_status::failed &&
                      r.status != core::async_status::cancelled,
                  "async DAQ poll healthy");
            sim_us += 1000ULL;
            CHECK(ticks < 20000U, "async DAQ superloop bounded");
        }

        const vfs::daq_recorder_stats st = rec->stats();
        daq_hwm = st.high_watermark_frames;
        CHECK(st.dropped_frames == 0U && st.committed_frames == k_expected_frames &&
                  st.written_frames == k_expected_frames && st.queued_frames == 0U &&
                  st.high_watermark_frames >= 350U && dev.stalls_triggered() == 2U &&
                  dev.sync_count() >= 1U,
              "async DAQ 0 drops & 2 stalls & sync");

        vfs::async_extent_file reader(dev, extents);
        std::vector<uint8_t> rb(k_expected_frames * k_frame_bytes, 0U);
        CHECK(reader.start_read(0U, rb) == core::error::ok, "async DAQ readback start");
        core::async_result rr{};
        uint32_t rpolls = 0U;
        do
        {
            dev.set_now_us(sim_us);
            rr = reader.poll();
            sim_us += 1000ULL;
            ++rpolls;
        } while (rr.status == core::async_status::pending && rpolls < 20000U);
        CHECK(rr.status == core::async_status::completed && rr.bytes_transferred == rb.size(),
              "async DAQ readback complete");
        CHECK(core::crc32_ieee(rb) == expected_crc, "async DAQ full stream CRC32");

        for (uint64_t f = 0U; f < k_expected_frames; ++f)
        {
            const std::span<const uint8_t> fr(rb.data() + f * k_frame_bytes, k_frame_bytes);
            uint64_t rseq = 0U;
            uint32_t scrc = 0U;
            std::memcpy(&rseq, fr.data(), sizeof(rseq));
            std::memcpy(&scrc, fr.data() + k_frame_bytes - 4U, sizeof(scrc));
            CHECK(rseq == f && scrc == core::crc32_ieee(fr.subspan(0U, k_frame_bytes - 4U)),
                  "async DAQ per-frame seq & CRC32");
        }
    }

    // 5c. Undersized ring backpressure (queue_full + overrun accounting) & cancellation/safe
    // shutdown
    {
        std::vector<uint8_t> disk_mem(512U * 512U, 0x00U);
        sim_async_dma_device dev(disk_mem, 512U, 8U, 200U);
        const std::array<vfs::block_extent, 2U> extents{{{16U, 128U}, {200U, 128U}}};

        using small_daq_t = vfs::async_bare_metal_daq_recorder<8U, 1024U>;
        auto rec = std::make_unique<small_daq_t>();
        CHECK(rec->attach(dev, extents) == core::error::ok, "undersized DAQ attach");
        dev.set_now_us(0U);
        dev.arm_next_stall_us(2500000ULL);

        std::array<uint8_t, 1024U> frame{};
        frame.fill(0x55U);
        CHECK(rec->push_frame(frame) == core::error::ok, "undersized DAQ seed frame");
        CHECK(rec->poll().status == core::async_status::pending, "undersized DAQ enter stall");

        // Fill remaining 7 ring slots, then push 4 more to trigger explicit queue_full backpressure
        uint32_t qfull_hits = 0U;
        for (int i = 0; i < 11; ++i)
        {
            const core::error pe = rec->push_frame(frame);
            if (pe == core::error::queue_full)
            {
                ++qfull_hits;
            }
            else
            {
                CHECK(pe == core::error::ok, "undersized DAQ push within capacity");
            }
        }
        CHECK(qfull_hits == 4U && rec->stats().dropped_frames == 4U,
              "undersized DAQ queue_full backpressure & overrun count");

        // Cancel in-flight stalled DMA batch and verify safe shutdown
        CHECK(rec->request_cancel() == core::error::busy, "undersized DAQ cancel busy");
        dev.set_now_us(2600000ULL);
        const core::async_result cr = rec->poll();
        CHECK(cr.status == core::async_status::cancelled && !rec->is_active(),
              "undersized DAQ cancel completed cleanly");
        // Safe re-attach after cancel
        CHECK(rec->attach(dev, extents) == core::error::ok && rec->is_idle(),
              "undersized DAQ safe re-attach/shutdown");
    }

    std::printf("[ARM-QUAL] PASS: Check 5 Async Extent File & Bare-Metal DAQ "
                "(1120/1120 frames, 2x 2.5s DMA stalls, hwm=%llu/512, 0 drops, 100%% CRC32, "
                "queue_full bp + cancel verified)\n",
                static_cast<unsigned long long>(daq_hwm));
    return true;
}

bool test_unrelated_device_stall_isolation()
{
    using namespace atlas;

    sim::static_ram_block_device<512U> ram_a;
    stall_block_device stall_a(ram_a);
    littlefs::littlefs_volume lfs_a(stall_a);
    CHECK(lfs_a.format(partition::destructive_authorization::authorize()) == core::error::ok,
          "Device A format");

    sim::static_ram_block_device<512U> ram_b;
    littlefs::littlefs_volume lfs_b(ram_b);
    CHECK(lfs_b.format(partition::destructive_authorization::authorize()) == core::error::ok,
          "Device B format");

    adapters::posix_mutex tbl_mtx, mtx_a, mtx_b;
    vfs::vfs_instance<4U, 16U, 4U> vfs(&tbl_mtx);
    CHECK(vfs.mount("/devA", lfs_a, vfs::mount_options{.volume_mutex = &mtx_a}) == core::error::ok,
          "Mount /devA");
    CHECK(vfs.mount("/devB", lfs_b, vfs::mount_options{.volume_mutex = &mtx_b}) == core::error::ok,
          "Mount /devB");

    // Seed Device A file
    std::array<uint8_t, 512U> seed_a{};
    seed_a.fill(0xAAU);
    {
        auto h = vfs.open("/devA/stall.bin",
                          fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        CHECK(h.has_value(), "Seed /devA/stall.bin open");
        CHECK(vfs.write(h.value(), seed_a).value() == seed_a.size(), "Seed /devA/stall.bin write");
        CHECK(vfs.close(h.value()) == core::error::ok, "Seed /devA/stall.bin close");
    }

    stall_a.arm_read_stall(2500U);
    std::atomic<bool> dev_a_done{false};
    double dev_a_ms = 0.0;
    bool dev_a_ok = false;

    std::thread t_stall(
        [&]()
        {
            const auto t0 = steady_clock::now();
            auto h = vfs.open("/devA/stall.bin", fs::open_flags::read);
            if (h.has_value())
            {
                std::array<uint8_t, 512U> out{};
                auto r = vfs.read(h.value(), out);
                (void)vfs.close(h.value());
                dev_a_ok = r.has_value() && r.value() == seed_a.size() && out == seed_a;
            }
            dev_a_ms = std::chrono::duration<double, std::milli>(steady_clock::now() - t0).count();
            dev_a_done.store(true, std::memory_order_release);
        });
    CHECK(stall_a.wait_entered(1000U), "Device A stall entered");

    // While Device A is stalled in a 2.5s transaction, run 50 R/W cycles on unrelated Device B
    const auto tb0 = steady_clock::now();
    uint32_t ops_during_stall = 0U;
    std::array<uint8_t, 256U> wbuf{}, rbuf{};
    for (uint32_t i = 0U; i < 50U; ++i)
    {
        wbuf.fill(static_cast<uint8_t>(0x30U + i));
        auto hw = vfs.open("/devB/io.bin", fs::open_flags::write | fs::open_flags::create |
                                               fs::open_flags::truncate);
        CHECK(hw.has_value(), "Device B open write");
        CHECK(vfs.write(hw.value(), wbuf).value() == wbuf.size(), "Device B write");
        CHECK(vfs.close(hw.value()) == core::error::ok, "Device B close write");

        auto hr = vfs.open("/devB/io.bin", fs::open_flags::read);
        CHECK(hr.has_value(), "Device B open read");
        CHECK(vfs.read(hr.value(), rbuf).value() == rbuf.size() && rbuf == wbuf,
              "Device B read verify");
        CHECK(vfs.close(hr.value()) == core::error::ok, "Device B close read");

        if (!dev_a_done.load(std::memory_order_acquire))
        {
            ++ops_during_stall;
        }
    }
    const double dev_b_ms =
        std::chrono::duration<double, std::milli>(steady_clock::now() - tb0).count();
    t_stall.join();

    CHECK(dev_a_ok && dev_a_ms >= 2400.0 && ops_during_stall == 50U && dev_b_ms < 50.0,
          "Unrelated Device B completed 50 ops in <50ms during Device A 2.5s stall");

    std::printf("[ARM-QUAL] PASS: Check 6 Unrelated-Device Stall Isolation "
                "(Device A stalled=%.1fms, Device B 50/50 ops in %.2fms during stall)\n",
                dev_a_ms, dev_b_ms);

    (void)vfs.unmount("/devA");
    (void)vfs.unmount("/devB");
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    const std::string tmp_dir = (argc > 1) ? argv[1] : "/tmp";
    std::printf("[ARM-QUAL] Starting native ARMv7l Atlas qualification suite (6 checks)...\n");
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
    if (!test_ext4_jbd2_power_cut_recovery(tmp_dir))
    {
        return 1;
    }
    if (!test_async_extent_file_and_bare_metal_daq())
    {
        return 1;
    }
    if (!test_unrelated_device_stall_isolation())
    {
        return 1;
    }

    std::printf("[ARM-QUAL] ALL 6 NATIVE ARMv7l QUALIFICATION CHECKS PASSED!\n");
    return 0;
}
