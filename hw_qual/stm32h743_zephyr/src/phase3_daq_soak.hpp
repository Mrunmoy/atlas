// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

#include "atlas/block/async_block_device.hpp"
#include "atlas/core/crc.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/partition/mbr.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/async_file_io.hpp"
#include "phase1_sdmmc.hpp"
#include "shared_axi_pool.hpp"

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <new>
#include <span>

namespace atlas::hw_qual
{

struct phase3_result
{
    bool passed{false};
    bool physical_sd_backed{false};
    bool async_growth_ok{false};
    bool post_soak_readback_ok{false};
    uint32_t produced_frames{0U};
    uint32_t drained_frames{0U};
    uint32_t verified_frames{0U};
    uint32_t overrun_frames{0U};
    uint32_t crc_errors{0U};
    uint32_t seq_errors{0U};
    uint32_t stalls_completed{0U};
    uint32_t hb_total{0U};
    uint32_t hb_during_stall{0U};
    uint32_t ring_peak_bytes{0U};
    uint32_t ring_capacity_bytes{0U};
    uint32_t post_soak_sd_frames_verified{0U};
};

namespace detail
{

// 1640 B per 10 ms tick = 164,000 B/s (~160.16 KiB/s -> 400.4 KiB across a 2.5 s stall)
inline constexpr uint32_t k_daq_frame_bytes = 1640U;
inline constexpr uint32_t k_daq_hdr_bytes = 16U;
inline constexpr uint32_t k_daq_payload_bytes = k_daq_frame_bytes - k_daq_hdr_bytes;
inline constexpr uint32_t k_daq_magic = 0x41544C53U; // "ATLS"

// Dedicated physical SD regions for Phase 3 (outside Phase 2 slices 4096..656384)
inline constexpr uint64_t k_p3_async_base_lba = 660000ULL;
inline constexpr uint64_t k_p3_async_sectors = 2048ULL; // 1 MiB
inline constexpr uint64_t k_p3_daq_base_lba = 700000ULL;
inline constexpr uint64_t k_p3_daq_sectors = 532480ULL;           // 260 MiB FAT32 (FATGEN103)
inline constexpr uint32_t k_p3_rotate_bytes = 4U * 1024U * 1024U; // 4 MiB per A/B file
inline constexpr uint32_t k_p3_batch_max_frames = 8U;             // 8 * 1640 = 13,120 B <= 16 KiB

struct daq_frame_header
{
    uint32_t magic;
    uint32_t seq;
    uint32_t payload_len;
    uint32_t crc32;
};

struct verify_msg
{
    uint32_t seq;
    uint32_t computed_crc;
    uint32_t expected_crc;
};

struct daq_ring_state
{
    uint8_t* buf{nullptr};
    uint32_t cap_frames{0U};
    uint32_t head{0U};
    uint32_t tail{0U};
    uint32_t count{0U};
    uint32_t peak_count{0U};
};

inline K_MUTEX_DEFINE(g_ring_mutex);
inline K_SEM_DEFINE(g_ring_data_sem, 0, 1024);
inline K_MSGQ_DEFINE(g_verify_msgq, sizeof(verify_msg), 64, 4);

static K_THREAD_STACK_DEFINE(g_acq_stack, 2048);
static K_THREAD_STACK_DEFINE(g_drain_stack, 8192);
static K_THREAD_STACK_DEFINE(g_verify_stack, 2048);
static K_THREAD_STACK_DEFINE(g_hb_stack, 1536);

inline struct k_thread g_acq_thread;
inline struct k_thread g_drain_thread;
inline struct k_thread g_verify_thread;
inline struct k_thread g_hb_thread;

inline daq_ring_state g_ring{};
inline std::atomic<bool> g_daq_running{false};
inline std::atomic<bool> g_acq_done{false};
inline std::atomic<bool> g_drain_done{false};
inline std::atomic<bool> g_stall_active{false};
inline std::atomic<bool> g_drain_fs_error{false};
inline std::atomic<uint32_t> g_produced{0U};
inline std::atomic<uint32_t> g_drained{0U};
inline std::atomic<uint32_t> g_verified{0U};
inline std::atomic<uint32_t> g_overruns{0U};
inline std::atomic<uint32_t> g_crc_errors{0U};
inline std::atomic<uint32_t> g_seq_errors{0U};
inline std::atomic<uint32_t> g_stalls_done{0U};
inline std::atomic<uint32_t> g_hb_total{0U};
inline std::atomic<uint32_t> g_hb_during_stall{0U};
inline std::atomic<uint32_t> g_fs_rotations{0U};

#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)

///// Lightweight async_block_device adapter over physical_sd_slice_block_device for async growth
/// qualification.
class sd_async_block_adapter final : public atlas::block::async_block_device
{
public:
    explicit sd_async_block_adapter(physical_sd_slice_block_device& dev) noexcept
        : m_dev(dev)
    {
    }

    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        return m_dev.info();
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_dev.is_present();
    }

    [[nodiscard]] atlas::core::error
    submit_read(uint64_t lba, uint32_t count, std::span<uint8_t> out,
                atlas::block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return atlas::core::error::busy;
        }
        m_op = op_kind::read;
        m_lba = lba;
        m_count = count;
        m_out = out;
        m_active = true;
        m_token = atlas::block::async_io_token{++m_next_id};
        out_token = m_token;
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error
    submit_write(uint64_t lba, uint32_t count, std::span<const uint8_t> data,
                 atlas::block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return atlas::core::error::busy;
        }
        m_op = op_kind::write;
        m_lba = lba;
        m_count = count;
        m_in = data;
        m_active = true;
        m_token = atlas::block::async_io_token{++m_next_id};
        out_token = m_token;
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error
    submit_sync(atlas::block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return atlas::core::error::busy;
        }
        m_op = op_kind::sync;
        m_active = true;
        m_token = atlas::block::async_io_token{++m_next_id};
        out_token = m_token;
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::async_result
    poll(atlas::block::async_io_token token) noexcept override
    {
        if (!m_active || token.id != m_token.id)
        {
            return atlas::core::async_result{atlas::core::async_status::failed,
                                             atlas::core::error::invalid_argument, 0U};
        }
        const op_kind op = m_op;
        m_active = false;
        m_op = op_kind::none;

        atlas::core::error rc = atlas::core::error::ok;
        std::size_t bytes = 0U;
        if (op == op_kind::read)
        {
            rc = m_dev.read_sectors(m_lba, m_count, m_out);
            bytes = (rc == atlas::core::error::ok) ? static_cast<std::size_t>(m_count) * 512U : 0U;
        }
        else if (op == op_kind::write)
        {
            rc = m_dev.write_sectors(m_lba, m_count, m_in);
            bytes = (rc == atlas::core::error::ok) ? static_cast<std::size_t>(m_count) * 512U : 0U;
        }
        else if (op == op_kind::sync)
        {
            rc = m_dev.sync();
        }
        return (rc == atlas::core::error::ok)
                   ? atlas::core::async_result{atlas::core::async_status::completed,
                                               atlas::core::error::ok, bytes}
                   : atlas::core::async_result{atlas::core::async_status::failed, rc, 0U};
    }

    [[nodiscard]] atlas::core::error cancel(atlas::block::async_io_token token) noexcept override
    {
        if (m_active && token.id == m_token.id)
        {
            m_active = false;
            m_op = op_kind::none;
            return atlas::core::error::ok;
        }
        return atlas::core::error::invalid_argument;
    }

private:
    enum class op_kind : uint8_t
    {
        none,
        read,
        write,
        sync,
    };

    physical_sd_slice_block_device& m_dev;
    bool m_active{false};
    uint32_t m_next_id{0U};
    atlas::block::async_io_token m_token{};
    op_kind m_op{op_kind::none};
    uint64_t m_lba{0U};
    uint32_t m_count{0U};
    std::span<uint8_t> m_out{};
    std::span<const uint8_t> m_in{};
};

/// Qualify asynchronous growing extent file directly on physical SD sectors.
inline bool run_async_growth_sd_check() noexcept
{
    physical_sd_slice_block_device raw_dev{k_p3_async_base_lba, k_p3_async_sectors};
    sd_async_block_adapter adev{raw_dev};

    atlas::vfs::async_growing_extent_file<8U> gfile{};
    std::array<atlas::vfs::block_extent, 1U> initial_ext = {{
        atlas::vfs::block_extent{.start_lba = 0U, .sector_count = 4U},
    }};
    if (gfile.attach(adev, initial_ext) != atlas::core::error::ok)
    {
        printk("[PHASE3] AsyncGrowth FAIL: attach\n");
        return false;
    }

    // Dynamically grow by 3 additional non-contiguous extents (total 16 sectors = 8 KiB)
    for (uint32_t e = 1U; e < 4U; ++e)
    {
        const atlas::vfs::block_extent next_ext{.start_lba = static_cast<uint64_t>(e) * 8U,
                                                .sector_count = 4U};
        if (gfile.push_extent(next_ext) != atlas::core::error::ok)
        {
            printk("[PHASE3] AsyncGrowth FAIL: push_extent %u\n", static_cast<unsigned>(e));
            return false;
        }
    }

    auto& buf = g_axi_pool.p3.sd_stage_buf; // first 8 KiB = tx, second 8 KiB = rx
    for (std::size_t i = 0U; i < 8192U; ++i)
    {
        buf[i] = static_cast<uint8_t>((i * 29U + 0x3CU) & 0xFFU);
    }
    const uint32_t exp_crc = atlas::core::crc32c(std::span<const uint8_t>(buf.data(), 8192U));

    if (gfile.start_append(std::span<const uint8_t>(buf.data(), 8192U), true) !=
        atlas::core::error::ok)
    {
        printk("[PHASE3] AsyncGrowth FAIL: start_append\n");
        return false;
    }

    atlas::core::async_result wr{};
    do
    {
        wr = gfile.poll();
    } while (!wr.is_done());

    if (wr.status != atlas::core::async_status::completed || wr.err != atlas::core::error::ok ||
        wr.bytes_transferred != 8192U)
    {
        printk("[PHASE3] AsyncGrowth FAIL: poll err=%d bytes=%u\n", static_cast<int>(wr.err),
               static_cast<unsigned>(wr.bytes_transferred));
        return false;
    }

    // Read back all 4 non-contiguous extents directly from physical SD and verify CRC32c
    std::memset(buf.data() + 8192U, 0, 8192U);
    for (uint32_t e = 0U; e < 4U; ++e)
    {
        if (raw_dev.read_sectors(static_cast<uint64_t>(e) * 8U, 4U,
                                 std::span<uint8_t>(buf.data() + 8192U + (e * 2048U), 2048U)) !=
            atlas::core::error::ok)
        {
            printk("[PHASE3] AsyncGrowth FAIL: readback extent %u\n", static_cast<unsigned>(e));
            return false;
        }
    }

    const uint32_t got_crc =
        atlas::core::crc32c(std::span<const uint8_t>(buf.data() + 8192U, 8192U));
    const bool ok = (got_crc == exp_crc);
    printk("[PHASE3] AsyncGrowth (4 dynamic extents, 8 KiB on PHYS_SD): CRC32c=0x%08X -> %s\n",
           static_cast<unsigned>(got_crc), ok ? "PASS" : "FAIL");
    return ok;
}

/// Cold-remount Phase 3 FAT32 physical SD volume and verify every frame in /daq_a.bin and
/// /daq_b.bin.
inline bool verify_daq_files_on_physical_sd(uint32_t& out_frames_verified) noexcept
{
    out_frames_verified = 0U;
    physical_sd_slice_block_device sd_dev{k_p3_daq_base_lba, k_p3_daq_sectors};
    auto* fat = new (g_axi_pool.p3.vol.fat.data()) atlas::fat::fat_volume(sd_dev);

    bool ok = true;
    if (fat->mount(true) != atlas::core::error::ok)
    {
        printk("[POST-SOAK] FAT32 DAQ cold RO remount FAIL\n");
        fat->~fat_volume();
        return false;
    }

    const char* const paths[2] = {"/daq_a.bin", "/daq_b.bin"};
    auto& rbuf = g_axi_pool.p3.sd_stage_buf;
    uint32_t bad_frames = 0U;

    for (const char* path : paths)
    {
        const auto st = fat->stat(path);
        if (!st.has_value() || st.value().size == 0U)
        {
            continue;
        }
        const auto h = fat->open(path, atlas::fs::open_flags::read);
        if (!h.has_value())
        {
            ok = false;
            continue;
        }
        uint32_t file_frames = 0U;
        uint32_t prev_seq = 0U;
        bool have_prev = false;
        while (true)
        {
            const auto rd =
                fat->read(h.value(), std::span<uint8_t>(rbuf.data(), k_daq_frame_bytes));
            if (!rd.has_value() || rd.value() == 0U)
            {
                break;
            }
            if (rd.value() != k_daq_frame_bytes)
            {
                ++bad_frames;
                break;
            }
            daq_frame_header hdr{};
            std::memcpy(&hdr, rbuf.data(), sizeof(hdr));
            const uint32_t calc_crc = atlas::core::crc32c(
                std::span<const uint8_t>(rbuf.data() + k_daq_hdr_bytes, k_daq_payload_bytes));
            if (hdr.magic != k_daq_magic || hdr.payload_len != k_daq_payload_bytes ||
                calc_crc != hdr.crc32 || (have_prev && hdr.seq <= prev_seq))
            {
                ++bad_frames;
                break;
            }
            prev_seq = hdr.seq;
            have_prev = true;
            ++file_frames;
            ++out_frames_verified;
        }
        (void)fat->close(h.value());
        printk("[POST-SOAK] Physical SD %s: size=%llu B frames_verified=%u bad=%u\n", path,
               static_cast<unsigned long long>(st.value().size), static_cast<unsigned>(file_frames),
               static_cast<unsigned>(bad_frames));
    }

    (void)fat->unmount();
    fat->~fat_volume();
    return ok && (bad_frames == 0U) && (out_frames_verified > 0U);
}

#endif // !CONFIG_ARCH_POSIX && CONFIG_ATLAS_HW_ALLOW_SD_WRITE

inline void acq_thread_entry(void* /*p1*/, void* /*p2*/, void* /*p3*/)
{
    static std::array<uint8_t, k_daq_frame_bytes> frame{};
    uint32_t seq = 0U;
    int64_t next_tick_ms = k_uptime_get() + 10;

    while (g_daq_running.load(std::memory_order_relaxed))
    {
        uint8_t* payload = frame.data() + k_daq_hdr_bytes;
        const uint8_t seed = static_cast<uint8_t>(seq & 0xFFU);
        for (uint32_t i = 0U; i < k_daq_payload_bytes; ++i)
        {
            payload[i] = static_cast<uint8_t>((seed + (i * 13U)) & 0xFFU);
        }

        daq_frame_header hdr{};
        hdr.magic = k_daq_magic;
        hdr.seq = seq;
        hdr.payload_len = k_daq_payload_bytes;
        hdr.crc32 = atlas::core::crc32c(std::span<const uint8_t>(payload, k_daq_payload_bytes));
        std::memcpy(frame.data(), &hdr, sizeof(hdr));

        bool pushed = false;
        k_mutex_lock(&g_ring_mutex, K_FOREVER);
        if (g_ring.count < g_ring.cap_frames)
        {
            std::memcpy(g_ring.buf + (g_ring.head * k_daq_frame_bytes), frame.data(),
                        k_daq_frame_bytes);
            g_ring.head = (g_ring.head + 1U) % g_ring.cap_frames;
            ++g_ring.count;
            if (g_ring.count > g_ring.peak_count)
            {
                g_ring.peak_count = g_ring.count;
            }
            pushed = true;
        }
        k_mutex_unlock(&g_ring_mutex);

        if (pushed)
        {
            g_produced.fetch_add(1U, std::memory_order_relaxed);
            k_sem_give(&g_ring_data_sem);
        }
        else
        {
            g_overruns.fetch_add(1U, std::memory_order_relaxed);
        }

        ++seq;
        const int64_t now_ms = k_uptime_get();
        if (next_tick_ms > now_ms)
        {
            k_sleep(K_MSEC(next_tick_ms - now_ms));
        }
        next_tick_ms += 10;
    }

    g_acq_done.store(true, std::memory_order_release);
    k_sem_give(&g_ring_data_sem);
}

inline void drain_thread_entry(void* /*p1*/, void* /*p2*/, void* /*p3*/)
{
    auto& batch_buf = g_axi_pool.p3.sd_stage_buf;

#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
    physical_sd_slice_block_device sd_dev{k_p3_daq_base_lba, k_p3_daq_sectors};
    auto* vol = new (g_axi_pool.p3.vol.fat.data()) atlas::fat::fat_volume(sd_dev);
    const bool fs_ok = (vol->format(atlas::partition::destructive_authorization::authorize()) ==
                        atlas::core::error::ok) &&
                       (vol->mount(false) == atlas::core::error::ok);
    const uint32_t k_rot_limit = k_p3_rotate_bytes;
#else
    static std::array<uint8_t, 24U * 1024U> sim_backing{};
    atlas::sim::span_ram_block_device sink_dev{sim_backing, 512U};
    auto* vol = new (g_axi_pool.p3.vol.lfs.data()) atlas::littlefs::littlefs_volume(sink_dev);
    const bool fs_ok = (vol->format(atlas::partition::destructive_authorization::authorize()) ==
                        atlas::core::error::ok) &&
                       (vol->mount(false) == atlas::core::error::ok);
    const uint32_t k_rot_limit = 8192U;
#endif

    if (!fs_ok)
    {
        g_drain_fs_error.store(true, std::memory_order_release);
    }

    const int64_t start_ms = k_uptime_get();
    int64_t next_stall_ms = start_ms + 3000; // First 2.5s stall at +3s, then every 600s
    uint32_t file_bytes = 0U;
    uint32_t active_slot = 0U;
    atlas::fs::backend_handle fh{};
    bool fh_open = false;

    auto open_rotating = [&]() noexcept
    {
        if (!fs_ok)
        {
            return;
        }
        if (fh_open)
        {
            if (vol->sync_file(fh) != atlas::core::error::ok ||
                vol->close(fh) != atlas::core::error::ok)
            {
                g_drain_fs_error.store(true, std::memory_order_release);
            }
            fh_open = false;
        }
        const char* path = (active_slot == 0U) ? "/daq_a.bin" : "/daq_b.bin";
        const auto res =
            vol->open(path, atlas::fs::open_flags::write | atlas::fs::open_flags::create |
                                atlas::fs::open_flags::truncate);
        if (res.has_value())
        {
            fh = res.value();
            fh_open = true;
            file_bytes = 0U;
        }
        else
        {
            g_drain_fs_error.store(true, std::memory_order_release);
        }
    };

    open_rotating();

    while (true)
    {
        const int64_t now_ms = k_uptime_get();
        if (g_daq_running.load(std::memory_order_relaxed) && now_ms >= next_stall_ms)
        {
            next_stall_ms = now_ms + 600000; // Every 10 minutes
            g_stall_active.store(true, std::memory_order_release);
            const uint32_t stall_idx = g_stalls_done.load(std::memory_order_relaxed) + 1U;
            printk("[PHASE3] Injecting controlled %d ms storage stall #%u...\n",
                   CONFIG_ATLAS_STALL_MS, static_cast<unsigned>(stall_idx));
            k_sleep(K_MSEC(CONFIG_ATLAS_STALL_MS));
            g_stall_active.store(false, std::memory_order_release);
            g_stalls_done.fetch_add(1U, std::memory_order_relaxed);
            printk("[PHASE3] Stall #%u cleared; draining buffered backlog to physical SD...\n",
                   static_cast<unsigned>(stall_idx));
        }

        // Batch up to k_p3_batch_max_frames (8 frames = 13,120 B) per write to sustain >> 160 KiB/s
        uint32_t batch_frames = 0U;
        k_mutex_lock(&g_ring_mutex, K_FOREVER);
        while (g_ring.count > 0U && batch_frames < k_p3_batch_max_frames)
        {
            std::memcpy(batch_buf.data() + (batch_frames * k_daq_frame_bytes),
                        g_ring.buf + (g_ring.tail * k_daq_frame_bytes), k_daq_frame_bytes);
            g_ring.tail = (g_ring.tail + 1U) % g_ring.cap_frames;
            --g_ring.count;
            ++batch_frames;
        }
        k_mutex_unlock(&g_ring_mutex);

        if (batch_frames == 0U)
        {
            if (g_acq_done.load(std::memory_order_acquire))
            {
                break;
            }
            (void)k_sem_take(&g_ring_data_sem, K_MSEC(20));
            continue;
        }

        const uint32_t batch_bytes = batch_frames * k_daq_frame_bytes;
        if (fh_open)
        {
            if (file_bytes + batch_bytes > k_rot_limit)
            {
                active_slot ^= 1U;
                g_fs_rotations.fetch_add(1U, std::memory_order_relaxed);
                open_rotating();
            }
            if (fh_open)
            {
                const auto wr =
                    vol->write(fh, std::span<const uint8_t>(batch_buf.data(), batch_bytes));
                if (wr.has_value() && wr.value() == batch_bytes)
                {
                    file_bytes += batch_bytes;
                }
                else
                {
                    g_drain_fs_error.store(true, std::memory_order_release);
                }
            }
        }

        for (uint32_t f = 0U; f < batch_frames; ++f)
        {
            const uint8_t* fptr = batch_buf.data() + (f * k_daq_frame_bytes);
            daq_frame_header hdr{};
            std::memcpy(&hdr, fptr, sizeof(hdr));
            const uint32_t calc_crc = atlas::core::crc32c(
                std::span<const uint8_t>(fptr + k_daq_hdr_bytes, k_daq_payload_bytes));

            verify_msg msg{};
            msg.seq = hdr.seq;
            msg.computed_crc = calc_crc;
            msg.expected_crc = (hdr.magic == k_daq_magic) ? hdr.crc32 : ~calc_crc;
            (void)k_msgq_put(&g_verify_msgq, &msg, K_MSEC(50));
        }

        g_drained.fetch_add(batch_frames, std::memory_order_relaxed);
    }

    if (fh_open)
    {
        if (vol->sync_file(fh) != atlas::core::error::ok ||
            vol->close(fh) != atlas::core::error::ok)
        {
            g_drain_fs_error.store(true, std::memory_order_release);
        }
    }
    if (fs_ok)
    {
        if (vol->sync_volume() != atlas::core::error::ok ||
            vol->unmount() != atlas::core::error::ok)
        {
            g_drain_fs_error.store(true, std::memory_order_release);
        }
    }
#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
    vol->~fat_volume();
#else
    vol->~littlefs_volume();
#endif

    g_drain_done.store(true, std::memory_order_release);
}

inline void verify_thread_entry(void* /*p1*/, void* /*p2*/, void* /*p3*/)
{
    bool have_prev = false;
    uint32_t prev_seq = 0U;
    verify_msg msg{};

    while (true)
    {
        if (k_msgq_get(&g_verify_msgq, &msg, K_MSEC(25)) == 0)
        {
            if (msg.computed_crc != msg.expected_crc)
            {
                g_crc_errors.fetch_add(1U, std::memory_order_relaxed);
            }
            if (have_prev && msg.seq <= prev_seq)
            {
                g_seq_errors.fetch_add(1U, std::memory_order_relaxed);
            }
            prev_seq = msg.seq;
            have_prev = true;
            g_verified.fetch_add(1U, std::memory_order_relaxed);
        }
        else if (g_drain_done.load(std::memory_order_acquire) &&
                 k_msgq_num_used_get(&g_verify_msgq) == 0U)
        {
            break;
        }
    }
}

inline void heartbeat_thread_entry(void* /*p1*/, void* /*p2*/, void* /*p3*/)
{
    while (g_daq_running.load(std::memory_order_relaxed) ||
           !g_drain_done.load(std::memory_order_acquire))
    {
        g_hb_total.fetch_add(1U, std::memory_order_relaxed);
        if (g_stall_active.load(std::memory_order_acquire))
        {
            g_hb_during_stall.fetch_add(1U, std::memory_order_relaxed);
        }
        k_sleep(K_MSEC(250));
    }
}

#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
inline void print_sd_io_telemetry(const char* prefix) noexcept
{
    k_mutex_lock(&g_sd_mutex, K_FOREVER);
    const sd_io_telemetry snap = g_sd_telemetry;
    const uint32_t dma_fb = g_sd_session.sdmmc.dma_fallback_count();
    k_mutex_unlock(&g_sd_mutex);

    const uint64_t rd_kib = (snap.read_sectors * 512ULL) / 1024ULL;
    const uint64_t wr_kib = (snap.write_sectors * 512ULL) / 1024ULL;
    printk("%s phys_sd rd=%llu KiB wr=%llu KiB io_err=%llu dma_fb=%u | "
           "wr_us(n=%llu P50=%u P95=%u P99=%u P99.9=%u max=%u) | "
           "rd_us(n=%llu P50=%u max=%u) | sync_us(n=%llu P50=%u max=%u)\n",
           prefix, static_cast<unsigned long long>(rd_kib), static_cast<unsigned long long>(wr_kib),
           static_cast<unsigned long long>(snap.io_errors), static_cast<unsigned>(dma_fb),
           static_cast<unsigned long long>(snap.write_us.count),
           static_cast<unsigned>(snap.write_us.percentile_us(50U, 100U)),
           static_cast<unsigned>(snap.write_us.percentile_us(95U, 100U)),
           static_cast<unsigned>(snap.write_us.percentile_us(99U, 100U)),
           static_cast<unsigned>(snap.write_us.percentile_us(999U, 1000U)),
           static_cast<unsigned>(snap.write_us.max_us),
           static_cast<unsigned long long>(snap.read_us.count),
           static_cast<unsigned>(snap.read_us.percentile_us(50U, 100U)),
           static_cast<unsigned>(snap.read_us.max_us),
           static_cast<unsigned long long>(snap.sync_us.count),
           static_cast<unsigned>(snap.sync_us.percentile_us(50U, 100U)),
           static_cast<unsigned>(snap.sync_us.max_us));
}
#endif

} // namespace detail

inline phase3_result run_phase3_daq_soak() noexcept
{
    phase3_result res{};
    const uint32_t cap_frames = static_cast<uint32_t>(k_daq_ring_bytes / detail::k_daq_frame_bytes);
    const uint32_t usable_ring_bytes = cap_frames * detail::k_daq_frame_bytes;
    const uint32_t stall_demand_bytes =
        (detail::k_daq_frame_bytes * 100U * static_cast<uint32_t>(CONFIG_ATLAS_STALL_MS)) / 1000U;

    printk("\n================================================================\n");
    printk("[PHASE3] Concurrent Multi-Task Zephyr DAQ + Repeated %d ms Stalls\n",
           CONFIG_ATLAS_STALL_MS);

#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
    res.physical_sd_backed = detail::g_sd_session.ready;
    printk("[PHASE3] Storage Medium: PHYSICAL 32 GB SD CARD (260 MiB FAT32 A/B rotation, 4 "
           "MiB/file)\n");
    res.async_growth_ok = res.physical_sd_backed && detail::run_async_growth_sd_check();
#else
    res.physical_sd_backed = false;
    res.async_growth_ok = true;
    printk("[PHASE3] Storage Medium: AXI SRAM LittleFS fallback (RO-safe / native_sim)\n");
#endif

    printk(
        "[PHASE3] DAQ ring: %u KiB configured (%u frames = %u B usable), 2.5s demand=%u B (%s)\n",
        static_cast<unsigned>(CONFIG_ATLAS_DAQ_RING_KIB), static_cast<unsigned>(cap_frames),
        static_cast<unsigned>(usable_ring_bytes), static_cast<unsigned>(stall_demand_bytes),
        (usable_ring_bytes >= stall_demand_bytes) ? "LOSSLESS CAPACITY" : "BACKPRESSURE BOUNDED");
    printk(
        "[PHASE3] Endurance target: %d s (4 Zephyr threads: Acq/P2, HB/P4, Drain/P5, Verify/P6)\n",
        CONFIG_ATLAS_ENDURANCE_SECONDS);

    detail::g_ring.buf = g_axi_pool.p3.daq_ring.data();
    detail::g_ring.cap_frames = cap_frames;
    detail::g_ring.head = 0U;
    detail::g_ring.tail = 0U;
    detail::g_ring.count = 0U;
    detail::g_ring.peak_count = 0U;

    detail::g_daq_running.store(true, std::memory_order_release);
    detail::g_acq_done.store(false, std::memory_order_release);
    detail::g_drain_done.store(false, std::memory_order_release);
    detail::g_stall_active.store(false, std::memory_order_release);
    detail::g_drain_fs_error.store(false, std::memory_order_release);
    detail::g_produced.store(0U, std::memory_order_release);
    detail::g_drained.store(0U, std::memory_order_release);
    detail::g_verified.store(0U, std::memory_order_release);
    detail::g_overruns.store(0U, std::memory_order_release);
    detail::g_crc_errors.store(0U, std::memory_order_release);
    detail::g_seq_errors.store(0U, std::memory_order_release);
    detail::g_stalls_done.store(0U, std::memory_order_release);
    detail::g_hb_total.store(0U, std::memory_order_release);
    detail::g_hb_during_stall.store(0U, std::memory_order_release);
    detail::g_fs_rotations.store(0U, std::memory_order_release);
    k_msgq_purge(&detail::g_verify_msgq);

    const k_tid_t t_acq = k_thread_create(
        &detail::g_acq_thread, detail::g_acq_stack, K_THREAD_STACK_SIZEOF(detail::g_acq_stack),
        detail::acq_thread_entry, nullptr, nullptr, nullptr, 2, 0, K_NO_WAIT);
    const k_tid_t t_hb = k_thread_create(
        &detail::g_hb_thread, detail::g_hb_stack, K_THREAD_STACK_SIZEOF(detail::g_hb_stack),
        detail::heartbeat_thread_entry, nullptr, nullptr, nullptr, 4, 0, K_NO_WAIT);
    const k_tid_t t_drain =
        k_thread_create(&detail::g_drain_thread, detail::g_drain_stack,
                        K_THREAD_STACK_SIZEOF(detail::g_drain_stack), detail::drain_thread_entry,
                        nullptr, nullptr, nullptr, 5, 0, K_NO_WAIT);
    const k_tid_t t_verify =
        k_thread_create(&detail::g_verify_thread, detail::g_verify_stack,
                        K_THREAD_STACK_SIZEOF(detail::g_verify_stack), detail::verify_thread_entry,
                        nullptr, nullptr, nullptr, 6, 0, K_NO_WAIT);

    const uint32_t total_sec = static_cast<uint32_t>(CONFIG_ATLAS_ENDURANCE_SECONDS);
    const uint32_t report_interval_sec = (total_sec <= 60U) ? 5U : 60U;

    for (uint32_t elapsed = 1U; elapsed <= total_sec; ++elapsed)
    {
        k_sleep(K_SECONDS(1));
        if ((elapsed % report_interval_sec) == 0U || elapsed == total_sec)
        {
            k_mutex_lock(&detail::g_ring_mutex, K_FOREVER);
            const uint32_t peak_b = detail::g_ring.peak_count * detail::k_daq_frame_bytes;
            k_mutex_unlock(&detail::g_ring_mutex);
            printk("[H7-SOAK +%us] prod=%u drain=%u ver=%u ovr=%u crc_err=%u ring_peak=%u/%u B "
                   "stalls=%u stall_hb=%u rot=%u fs_err=%u\n",
                   static_cast<unsigned>(elapsed),
                   static_cast<unsigned>(detail::g_produced.load(std::memory_order_relaxed)),
                   static_cast<unsigned>(detail::g_drained.load(std::memory_order_relaxed)),
                   static_cast<unsigned>(detail::g_verified.load(std::memory_order_relaxed)),
                   static_cast<unsigned>(detail::g_overruns.load(std::memory_order_relaxed)),
                   static_cast<unsigned>(detail::g_crc_errors.load(std::memory_order_relaxed)),
                   static_cast<unsigned>(peak_b), static_cast<unsigned>(usable_ring_bytes),
                   static_cast<unsigned>(detail::g_stalls_done.load(std::memory_order_relaxed)),
                   static_cast<unsigned>(detail::g_hb_during_stall.load(std::memory_order_relaxed)),
                   static_cast<unsigned>(detail::g_fs_rotations.load(std::memory_order_relaxed)),
                   detail::g_drain_fs_error.load(std::memory_order_relaxed) ? 1U : 0U);
#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
            detail::print_sd_io_telemetry("[H7-SD-IO]");
#endif
        }
    }

    detail::g_daq_running.store(false, std::memory_order_release);
    (void)k_thread_join(t_acq, K_SECONDS(5));
    (void)k_thread_join(t_drain, K_SECONDS(15));
    (void)k_thread_join(t_verify, K_SECONDS(5));
    (void)k_thread_join(t_hb, K_SECONDS(5));

#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
    res.post_soak_readback_ok = res.physical_sd_backed && detail::verify_daq_files_on_physical_sd(
                                                              res.post_soak_sd_frames_verified);
    detail::print_sd_io_telemetry("[H7-SD-FINAL]");
#else
    res.post_soak_readback_ok = true;
#endif

    res.produced_frames = detail::g_produced.load(std::memory_order_acquire);
    res.drained_frames = detail::g_drained.load(std::memory_order_acquire);
    res.verified_frames = detail::g_verified.load(std::memory_order_acquire);
    res.overrun_frames = detail::g_overruns.load(std::memory_order_acquire);
    res.crc_errors = detail::g_crc_errors.load(std::memory_order_acquire);
    res.seq_errors = detail::g_seq_errors.load(std::memory_order_acquire);
    res.stalls_completed = detail::g_stalls_done.load(std::memory_order_acquire);
    res.hb_total = detail::g_hb_total.load(std::memory_order_acquire);
    res.hb_during_stall = detail::g_hb_during_stall.load(std::memory_order_acquire);
    res.ring_peak_bytes = detail::g_ring.peak_count * detail::k_daq_frame_bytes;
    res.ring_capacity_bytes = usable_ring_bytes;

    const bool fs_clean = !detail::g_drain_fs_error.load(std::memory_order_acquire);
    const bool lossless_ok =
        (usable_ring_bytes >= stall_demand_bytes) ? (res.overrun_frames == 0U) : true;
    res.passed = res.async_growth_ok && res.post_soak_readback_ok && fs_clean &&
                 (res.produced_frames > 0U) && (res.drained_frames == res.produced_frames) &&
                 (res.verified_frames == res.produced_frames) && (res.crc_errors == 0U) &&
                 (res.seq_errors == 0U) && (res.stalls_completed >= 1U) &&
                 (res.hb_during_stall >= 5U) && lossless_ok;

    printk(
        "[PHASE3] Summary: prod=%u drain=%u ver=%u ovr=%u crc_err=%u seq_err=%u "
        "stalls=%u hb_stall=%u/%u peak=%u/%u B async_growth=%u sd_readback=%u(%u frames) -> %s\n",
        static_cast<unsigned>(res.produced_frames), static_cast<unsigned>(res.drained_frames),
        static_cast<unsigned>(res.verified_frames), static_cast<unsigned>(res.overrun_frames),
        static_cast<unsigned>(res.crc_errors), static_cast<unsigned>(res.seq_errors),
        static_cast<unsigned>(res.stalls_completed), static_cast<unsigned>(res.hb_during_stall),
        static_cast<unsigned>(res.hb_total), static_cast<unsigned>(res.ring_peak_bytes),
        static_cast<unsigned>(res.ring_capacity_bytes), res.async_growth_ok ? 1U : 0U,
        res.post_soak_readback_ok ? 1U : 0U,
        static_cast<unsigned>(res.post_soak_sd_frames_verified), res.passed ? "PASS" : "FAIL");
    return res;
}

} // namespace atlas::hw_qual
