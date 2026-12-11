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
    uint32_t generated_frames{0U};
    uint32_t produced_frames{0U};
    uint32_t drained_frames{0U};
    uint32_t verified_frames{0U};
    uint32_t phys_verified_frames{0U};
    uint32_t files_phys_verified{0U};
    uint32_t phys_readback_errors{0U};
    uint32_t overrun_frames{0U};
    uint32_t deadline_misses{0U};
    uint32_t crc_errors{0U};
    uint32_t seq_errors{0U};
    uint32_t stalls_completed{0U};
    uint32_t max_stall_recovery_ms{0U};
    uint32_t max_rotation_us{0U};
    uint32_t hb_total{0U};
    uint32_t hb_during_stall{0U};
    uint32_t ring_peak_bytes{0U};
    uint32_t ring_capacity_bytes{0U};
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

#if !defined(CONFIG_ARCH_POSIX)
inline constexpr uint32_t k_dtcm_ring_frames = 69U; // 113,160 B in 128 KiB CPU-only DTCM
alignas(8) __attribute__((section(
    "DTCM"))) inline std::array<uint8_t, k_dtcm_ring_frames * k_daq_frame_bytes> g_dtcm_ring_ext{};
#else
inline constexpr uint32_t k_dtcm_ring_frames = 0U;
#endif

struct daq_ring_state
{
    uint8_t* axi_buf{nullptr};
    uint32_t axi_frames{0U};
    uint8_t* dtcm_buf{nullptr};
    uint32_t cap_frames{0U};
    uint32_t head{0U};
    uint32_t tail{0U};
    uint32_t count{0U};
    uint32_t peak_count{0U};

    [[nodiscard]] uint8_t* slot_ptr(uint32_t idx) const noexcept
    {
        if (idx < axi_frames)
        {
            return axi_buf + (idx * k_daq_frame_bytes);
        }
        return dtcm_buf + ((idx - axi_frames) * k_daq_frame_bytes);
    }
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
inline std::atomic<uint32_t> g_generated{0U};
inline std::atomic<uint32_t> g_produced{0U};
inline std::atomic<uint32_t> g_drained{0U};
inline std::atomic<uint32_t> g_verified{0U};
inline std::atomic<uint32_t> g_phys_verified{0U};
inline std::atomic<uint32_t> g_files_phys_verified{0U};
inline std::atomic<uint32_t> g_phys_rb_errors{0U};
inline std::atomic<uint32_t> g_overruns{0U};
inline std::atomic<uint32_t> g_deadline_misses{0U};
inline std::atomic<uint32_t> g_crc_errors{0U};
inline std::atomic<uint32_t> g_seq_errors{0U};
inline std::atomic<uint32_t> g_stalls_done{0U};
inline std::atomic<uint32_t> g_max_stall_rec_ms{0U};
inline std::atomic<uint32_t> g_max_rot_us{0U};
inline std::atomic<uint32_t> g_last_rot_us{0U};
inline std::atomic<uint32_t> g_hb_total{0U};
inline std::atomic<uint32_t> g_hb_during_stall{0U};
inline std::atomic<uint32_t> g_fs_rotations{0U};
inline std::atomic<uint32_t> g_last_active_slot{0U};

#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)

/// Lightweight async_block_device adapter over physical_sd_slice_block_device for async growth.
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

    auto& buf = g_axi_pool.p3.sd_stage_buf;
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

/// Verify a batch of frames read directly from a physical SD FAT32 file.
inline bool verify_daq_file_chunk(atlas::fat::fat_volume& fat, atlas::fs::backend_handle fh,
                                  uint8_t* rbuf, uint32_t max_frames, bool& have_prev_seq,
                                  uint32_t& prev_seq, bool& eof_reached) noexcept
{
    eof_reached = false;
    const uint32_t req_bytes = max_frames * k_daq_frame_bytes;
    const auto rd = fat.read(fh, std::span<uint8_t>(rbuf, req_bytes));
    if (!rd.has_value())
    {
        g_phys_rb_errors.fetch_add(1U, std::memory_order_relaxed);
        return false;
    }
    const std::size_t got = rd.value();
    if (got == 0U)
    {
        eof_reached = true;
        return true;
    }
    if ((got % k_daq_frame_bytes) != 0U)
    {
        g_phys_rb_errors.fetch_add(1U, std::memory_order_relaxed);
        return false;
    }
    const uint32_t nframes = static_cast<uint32_t>(got / k_daq_frame_bytes);
    for (uint32_t i = 0U; i < nframes; ++i)
    {
        const uint8_t* fptr = rbuf + (static_cast<std::size_t>(i) * k_daq_frame_bytes);
        daq_frame_header hdr{};
        std::memcpy(&hdr, fptr, sizeof(hdr));
        const uint32_t calc_crc = atlas::core::crc32c(
            std::span<const uint8_t>(fptr + k_daq_hdr_bytes, k_daq_payload_bytes));
        if (hdr.magic != k_daq_magic || hdr.payload_len != k_daq_payload_bytes ||
            calc_crc != hdr.crc32 || (have_prev_seq && hdr.seq <= prev_seq))
        {
            g_phys_rb_errors.fetch_add(1U, std::memory_order_relaxed);
            return false;
        }
        prev_seq = hdr.seq;
        have_prev_seq = true;
        g_phys_verified.fetch_add(1U, std::memory_order_relaxed);
    }
    if (got < req_bytes)
    {
        eof_reached = true;
    }
    return true;
}

/// Cold-remount Phase 3 FAT32 physical SD volume and verify the final active file.
inline bool verify_final_daq_file_cold_sd(uint32_t final_slot) noexcept
{
    physical_sd_slice_block_device sd_dev{k_p3_daq_base_lba, k_p3_daq_sectors};
    auto* fat = new (g_axi_pool.p3.vol.fat.data()) atlas::fat::fat_volume(sd_dev);

    if (fat->mount(true) != atlas::core::error::ok)
    {
        printk("[POST-SOAK] FAT32 DAQ cold RO remount FAIL\n");
        fat->~fat_volume();
        return false;
    }

    const char* path = (final_slot == 0U) ? "/daq_a.bin" : "/daq_b.bin";
    const auto st = fat->stat(path);
    const auto h = fat->open(path, atlas::fs::open_flags::read);
    bool ok = st.has_value() && h.has_value();
    uint32_t before = g_phys_verified.load(std::memory_order_relaxed);

    if (ok)
    {
        bool have_prev = false;
        uint32_t prev_seq = 0U;
        bool eof = false;
        while (!eof)
        {
            if (!verify_daq_file_chunk(*fat, h.value(), g_axi_pool.p3.sd_stage_buf.data(),
                                       k_p3_batch_max_frames, have_prev, prev_seq, eof))
            {
                ok = false;
                break;
            }
        }
        (void)fat->close(h.value());
        if (ok)
        {
            g_files_phys_verified.fetch_add(1U, std::memory_order_relaxed);
        }
    }

    const uint32_t final_file_frames = g_phys_verified.load(std::memory_order_relaxed) - before;
    printk("[POST-SOAK] Cold RO Physical SD %s: size=%llu B frames_verified=%u total_phys_ver=%u "
           "files_ver=%u bad=%u\n",
           path, static_cast<unsigned long long>(st.has_value() ? st.value().size : 0ULL),
           static_cast<unsigned>(final_file_frames),
           static_cast<unsigned>(g_phys_verified.load(std::memory_order_relaxed)),
           static_cast<unsigned>(g_files_phys_verified.load(std::memory_order_relaxed)),
           static_cast<unsigned>(g_phys_rb_errors.load(std::memory_order_relaxed)));

    (void)fat->unmount();
    fat->~fat_volume();
    return ok && (g_phys_rb_errors.load(std::memory_order_relaxed) == 0U);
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

        g_generated.fetch_add(1U, std::memory_order_relaxed);

        bool pushed = false;
        k_mutex_lock(&g_ring_mutex, K_FOREVER);
        if (g_ring.count < g_ring.cap_frames)
        {
            std::memcpy(g_ring.slot_ptr(g_ring.head), frame.data(), k_daq_frame_bytes);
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
        else if ((now_ms - next_tick_ms) > 10)
        {
            g_deadline_misses.fetch_add(1U, std::memory_order_relaxed);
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
    // Format already performed before spawning threads; mount RW here.
    const bool fs_ok = (vol->mount(false) == atlas::core::error::ok);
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
    bool recovering_stall = false;
    int64_t stall_end_ms = 0;

    uint32_t file_bytes = 0U;
    uint32_t active_slot = 0U;
    atlas::fs::backend_handle fh{};
    bool fh_open = false;

#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
    // Incremental physical SD readback verifier for the previously-completed A/B file
    atlas::fs::backend_handle vfh{};
    bool vfh_open = false;
    bool v_have_prev = false;
    uint32_t v_prev_seq = 0U;

    auto finish_pending_verify = [&]() noexcept
    {
        while (vfh_open)
        {
            bool eof = false;
            if (!verify_daq_file_chunk(*vol, vfh, batch_buf.data(), k_p3_batch_max_frames,
                                       v_have_prev, v_prev_seq, eof))
            {
                g_drain_fs_error.store(true, std::memory_order_release);
                (void)vol->close(vfh);
                vfh_open = false;
                break;
            }
            if (eof)
            {
                (void)vol->close(vfh);
                vfh_open = false;
                g_files_phys_verified.fetch_add(1U, std::memory_order_relaxed);
            }
        }
    };
#endif

    auto open_rotating = [&](bool is_rotation) noexcept
    {
        if (!fs_ok)
        {
            return;
        }
        const uint32_t rot_t0 = k_cycle_get_32();
#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
        // Guarantee the previous file is 100% physically verified before we overwrite either slot
        if (vfh_open)
        {
            finish_pending_verify();
        }
#endif
        const uint32_t prev_slot = active_slot ^ 1U;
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
            g_last_active_slot.store(active_slot, std::memory_order_release);
        }
        else
        {
            g_drain_fs_error.store(true, std::memory_order_release);
        }
        if (is_rotation)
        {
            const uint32_t rot_us = static_cast<uint32_t>(
                k_cyc_to_us_floor64(static_cast<uint64_t>(k_cycle_get_32() - rot_t0)));
            g_last_rot_us.store(rot_us, std::memory_order_relaxed);
            uint32_t cur_max = g_max_rot_us.load(std::memory_order_relaxed);
            if (rot_us > cur_max)
            {
                g_max_rot_us.store(rot_us, std::memory_order_relaxed);
            }
#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
            // Arm incremental physical SD readback verification on the just-completed file
            const char* prev_path = (prev_slot == 0U) ? "/daq_a.bin" : "/daq_b.bin";
            const auto vh = vol->open(prev_path, atlas::fs::open_flags::read);
            if (vh.has_value())
            {
                vfh = vh.value();
                vfh_open = true;
                v_have_prev = false;
                v_prev_seq = 0U;
            }
            else
            {
                g_drain_fs_error.store(true, std::memory_order_release);
            }
#endif
        }
        (void)prev_slot;
    };

    open_rotating(false);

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
            stall_end_ms = k_uptime_get();
            recovering_stall = true;
            printk("[PHASE3] Stall #%u cleared; draining buffered backlog to physical SD...\n",
                   static_cast<unsigned>(stall_idx));
        }

        uint32_t batch_frames = 0U;
        uint32_t remaining_ring = 0U;
        k_mutex_lock(&g_ring_mutex, K_FOREVER);
        while (g_ring.count > 0U && batch_frames < k_p3_batch_max_frames)
        {
            std::memcpy(batch_buf.data() + (batch_frames * k_daq_frame_bytes),
                        g_ring.slot_ptr(g_ring.tail), k_daq_frame_bytes);
            g_ring.tail = (g_ring.tail + 1U) % g_ring.cap_frames;
            --g_ring.count;
            ++batch_frames;
        }
        remaining_ring = g_ring.count;
        k_mutex_unlock(&g_ring_mutex);

        if (recovering_stall && remaining_ring <= k_p3_batch_max_frames)
        {
            const uint32_t rec_ms = static_cast<uint32_t>(k_uptime_get() - stall_end_ms);
            uint32_t cur_max = g_max_stall_rec_ms.load(std::memory_order_relaxed);
            if (rec_ms > cur_max)
            {
                g_max_stall_rec_ms.store(rec_ms, std::memory_order_relaxed);
            }
            recovering_stall = false;
        }

        if (batch_frames == 0U)
        {
            if (g_acq_done.load(std::memory_order_acquire))
            {
                break;
            }
#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
            if (vfh_open)
            {
                bool eof = false;
                if (!verify_daq_file_chunk(*vol, vfh, batch_buf.data(), k_p3_batch_max_frames,
                                           v_have_prev, v_prev_seq, eof))
                {
                    g_drain_fs_error.store(true, std::memory_order_release);
                    (void)vol->close(vfh);
                    vfh_open = false;
                }
                else if (eof)
                {
                    (void)vol->close(vfh);
                    vfh_open = false;
                    g_files_phys_verified.fetch_add(1U, std::memory_order_relaxed);
                }
                continue;
            }
#endif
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
                open_rotating(true);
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

#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
        // Opportunistically read back 1 chunk (13,120 B) of the previously-closed file from
        // physical SD whenever ring occupancy is low (never delaying stall recovery).
        if (vfh_open && remaining_ring < 32U)
        {
            bool eof = false;
            if (!verify_daq_file_chunk(*vol, vfh, batch_buf.data(), k_p3_batch_max_frames,
                                       v_have_prev, v_prev_seq, eof))
            {
                g_drain_fs_error.store(true, std::memory_order_release);
                (void)vol->close(vfh);
                vfh_open = false;
            }
            else if (eof)
            {
                (void)vol->close(vfh);
                vfh_open = false;
                g_files_phys_verified.fetch_add(1U, std::memory_order_relaxed);
            }
        }
#endif
    }

#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
    if (vfh_open)
    {
        finish_pending_verify();
    }
#endif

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
    const uint32_t idma_xfers = g_sd_session.sdmmc.idma_transfer_count();
    k_mutex_unlock(&g_sd_mutex);

    const uint64_t rd_kib = (snap.read_sectors * 512ULL) / 1024ULL;
    const uint64_t wr_kib = (snap.write_sectors * 512ULL) / 1024ULL;
    printk("%s phys_sd rd=%llu KiB(1b=%llu mb=%llu) wr=%llu KiB(1b=%llu mb=%llu) idma=%u "
           "io_err=%llu dma_fb=%u | wr_us(n=%llu P50=%u P95=%u P99=%u P99.9=%u max=%u) | "
           "rd_us(n=%llu P50=%u P99=%u max=%u) | sync_us(n=%llu P50=%u max=%u)\n",
           prefix, static_cast<unsigned long long>(rd_kib),
           static_cast<unsigned long long>(snap.single_read_calls),
           static_cast<unsigned long long>(snap.multi_read_calls),
           static_cast<unsigned long long>(wr_kib),
           static_cast<unsigned long long>(snap.single_write_calls),
           static_cast<unsigned long long>(snap.multi_write_calls),
           static_cast<unsigned>(idma_xfers), static_cast<unsigned long long>(snap.io_errors),
           static_cast<unsigned>(dma_fb), static_cast<unsigned long long>(snap.write_us.count),
           static_cast<unsigned>(snap.write_us.percentile_us(50U, 100U)),
           static_cast<unsigned>(snap.write_us.percentile_us(95U, 100U)),
           static_cast<unsigned>(snap.write_us.percentile_us(99U, 100U)),
           static_cast<unsigned>(snap.write_us.percentile_us(999U, 1000U)),
           static_cast<unsigned>(snap.write_us.max_us),
           static_cast<unsigned long long>(snap.read_us.count),
           static_cast<unsigned>(snap.read_us.percentile_us(50U, 100U)),
           static_cast<unsigned>(snap.read_us.percentile_us(99U, 100U)),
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
    const uint32_t axi_frames = static_cast<uint32_t>(k_daq_ring_bytes / detail::k_daq_frame_bytes);
    const uint32_t cap_frames = axi_frames + detail::k_dtcm_ring_frames;
    const uint32_t usable_ring_bytes = cap_frames * detail::k_daq_frame_bytes;
    const uint32_t stall_demand_bytes =
        (detail::k_daq_frame_bytes * 100U * static_cast<uint32_t>(CONFIG_ATLAS_STALL_MS)) / 1000U;

    printk("\n================================================================\n");
    printk("[PHASE3] Concurrent Multi-Task Zephyr DAQ + Repeated %d ms Stalls\n",
           CONFIG_ATLAS_STALL_MS);

#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
    res.physical_sd_backed = detail::g_sd_session.ready;
    printk("[PHASE3] Storage Medium: PHYSICAL 32 GB SD CARD (260 MiB FAT32 A/B rotation, 4 "
           "MiB/file, Hephaestus multi-block IDMA)\n");
    res.async_growth_ok = res.physical_sd_backed && detail::run_async_growth_sd_check();

    // Format the 260 MiB FAT32 DAQ volume BEFORE starting acquisition threads so format time
    // does not eat into acquisition ring headroom, then reset SD telemetry for pure DAQ stats.
    bool pre_fmt_ok = false;
    if (res.physical_sd_backed)
    {
        detail::physical_sd_slice_block_device sd_dev{detail::k_p3_daq_base_lba,
                                                      detail::k_p3_daq_sectors};
        auto* vol = new (g_axi_pool.p3.vol.fat.data()) atlas::fat::fat_volume(sd_dev);
        const uint32_t ft0 = k_cycle_get_32();
        pre_fmt_ok = (vol->format(atlas::partition::destructive_authorization::authorize()) ==
                      atlas::core::error::ok);
        const uint32_t fmt_us = static_cast<uint32_t>(
            k_cyc_to_us_floor64(static_cast<uint64_t>(k_cycle_get_32() - ft0)));
        vol->~fat_volume();
        printk("[PHASE3] FAT32 260 MiB format on PHYS_SD: %s (%u us)\n", pre_fmt_ok ? "OK" : "FAIL",
               static_cast<unsigned>(fmt_us));
        k_mutex_lock(&detail::g_sd_mutex, K_FOREVER);
        detail::g_sd_telemetry.reset();
        k_mutex_unlock(&detail::g_sd_mutex);
    }
    if (!pre_fmt_ok)
    {
        return res;
    }
#else
    res.physical_sd_backed = false;
    res.async_growth_ok = true;
    printk("[PHASE3] Storage Medium: AXI SRAM LittleFS fallback (RO-safe / native_sim)\n");
#endif

    printk("[PHASE3] DAQ ring: %u KiB AXI + %u B DTCM (%u frames = %u B usable), 2.5s demand=%u B "
           "(%s)\n",
           static_cast<unsigned>(CONFIG_ATLAS_DAQ_RING_KIB),
           static_cast<unsigned>(detail::k_dtcm_ring_frames * detail::k_daq_frame_bytes),
           static_cast<unsigned>(cap_frames), static_cast<unsigned>(usable_ring_bytes),
           static_cast<unsigned>(stall_demand_bytes),
           (usable_ring_bytes >= stall_demand_bytes) ? "LOSSLESS CAPACITY"
                                                     : "BACKPRESSURE BOUNDED");
    printk("[PHASE3] Endurance target: %d s (4 Zephyr threads: Acq/P2, HB/P4, Drain/P5, Verify/P6, "
           "Telemetry/P7)\n",
           CONFIG_ATLAS_ENDURANCE_SECONDS);

    detail::g_ring.axi_buf = g_axi_pool.p3.daq_ring.data();
    detail::g_ring.axi_frames = axi_frames;
#if !defined(CONFIG_ARCH_POSIX)
    detail::g_ring.dtcm_buf = detail::g_dtcm_ring_ext.data();
#else
    detail::g_ring.dtcm_buf = nullptr;
#endif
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
    detail::g_generated.store(0U, std::memory_order_release);
    detail::g_produced.store(0U, std::memory_order_release);
    detail::g_drained.store(0U, std::memory_order_release);
    detail::g_verified.store(0U, std::memory_order_release);
    detail::g_phys_verified.store(0U, std::memory_order_release);
    detail::g_files_phys_verified.store(0U, std::memory_order_release);
    detail::g_phys_rb_errors.store(0U, std::memory_order_release);
    detail::g_overruns.store(0U, std::memory_order_release);
    detail::g_deadline_misses.store(0U, std::memory_order_release);
    detail::g_crc_errors.store(0U, std::memory_order_release);
    detail::g_seq_errors.store(0U, std::memory_order_release);
    detail::g_stalls_done.store(0U, std::memory_order_release);
    detail::g_max_stall_rec_ms.store(0U, std::memory_order_release);
    detail::g_max_rot_us.store(0U, std::memory_order_release);
    detail::g_last_rot_us.store(0U, std::memory_order_release);
    detail::g_hb_total.store(0U, std::memory_order_release);
    detail::g_hb_during_stall.store(0U, std::memory_order_release);
    detail::g_fs_rotations.store(0U, std::memory_order_release);
    detail::g_last_active_slot.store(0U, std::memory_order_release);
    k_msgq_purge(&detail::g_verify_msgq);

    // Ensure diagnostic/telemetry UART printing in main() never preempts the 100 Hz acquisition
    // thread (P2), heartbeat (P4), storage drain (P5), or live verifier (P6).
    const int orig_main_prio = k_thread_priority_get(k_current_get());
    k_thread_priority_set(k_current_get(), 7);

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
    const uint32_t report_interval_sec = (total_sec <= 60U) ? 10U : 60U;

    for (uint32_t elapsed = 1U; elapsed <= total_sec; ++elapsed)
    {
        k_sleep(K_SECONDS(1));
        if ((elapsed % report_interval_sec) == 0U || elapsed == total_sec)
        {
            k_mutex_lock(&detail::g_ring_mutex, K_FOREVER);
            const uint32_t peak_b = detail::g_ring.peak_count * detail::k_daq_frame_bytes;
            k_mutex_unlock(&detail::g_ring_mutex);
            printk(
                "[H7-SOAK +%us] gen=%u prod=%u drain=%u ver=%u phys_ver=%u ovr=%u dmiss=%u "
                "crc_err=%u ring_peak=%u/%u B stalls=%u rec_max=%ums stall_hb=%u rot=%u "
                "rot_max=%uus fs_err=%u\n",
                static_cast<unsigned>(elapsed),
                static_cast<unsigned>(detail::g_generated.load(std::memory_order_relaxed)),
                static_cast<unsigned>(detail::g_produced.load(std::memory_order_relaxed)),
                static_cast<unsigned>(detail::g_drained.load(std::memory_order_relaxed)),
                static_cast<unsigned>(detail::g_verified.load(std::memory_order_relaxed)),
                static_cast<unsigned>(detail::g_phys_verified.load(std::memory_order_relaxed)),
                static_cast<unsigned>(detail::g_overruns.load(std::memory_order_relaxed)),
                static_cast<unsigned>(detail::g_deadline_misses.load(std::memory_order_relaxed)),
                static_cast<unsigned>(detail::g_crc_errors.load(std::memory_order_relaxed)),
                static_cast<unsigned>(peak_b), static_cast<unsigned>(usable_ring_bytes),
                static_cast<unsigned>(detail::g_stalls_done.load(std::memory_order_relaxed)),
                static_cast<unsigned>(detail::g_max_stall_rec_ms.load(std::memory_order_relaxed)),
                static_cast<unsigned>(detail::g_hb_during_stall.load(std::memory_order_relaxed)),
                static_cast<unsigned>(detail::g_fs_rotations.load(std::memory_order_relaxed)),
                static_cast<unsigned>(detail::g_max_rot_us.load(std::memory_order_relaxed)),
                detail::g_drain_fs_error.load(std::memory_order_relaxed) ? 1U : 0U);
#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
            detail::print_sd_io_telemetry("[H7-SD-IO]");
#endif
        }
    }

    detail::g_daq_running.store(false, std::memory_order_release);
    (void)k_thread_join(t_acq, K_SECONDS(5));
    (void)k_thread_join(t_drain, K_SECONDS(20));
    (void)k_thread_join(t_verify, K_SECONDS(5));
    (void)k_thread_join(t_hb, K_SECONDS(5));
    k_thread_priority_set(k_current_get(), orig_main_prio);

#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
    res.post_soak_readback_ok =
        res.physical_sd_backed && detail::verify_final_daq_file_cold_sd(
                                      detail::g_last_active_slot.load(std::memory_order_acquire));
    detail::print_sd_io_telemetry("[H7-SD-FINAL]");
#else
    res.post_soak_readback_ok = true;
#endif

    res.generated_frames = detail::g_generated.load(std::memory_order_acquire);
    res.produced_frames = detail::g_produced.load(std::memory_order_acquire);
    res.drained_frames = detail::g_drained.load(std::memory_order_acquire);
    res.verified_frames = detail::g_verified.load(std::memory_order_acquire);
    res.phys_verified_frames = detail::g_phys_verified.load(std::memory_order_acquire);
    res.files_phys_verified = detail::g_files_phys_verified.load(std::memory_order_acquire);
    res.phys_readback_errors = detail::g_phys_rb_errors.load(std::memory_order_acquire);
    res.overrun_frames = detail::g_overruns.load(std::memory_order_acquire);
    res.deadline_misses = detail::g_deadline_misses.load(std::memory_order_acquire);
    res.crc_errors = detail::g_crc_errors.load(std::memory_order_acquire);
    res.seq_errors = detail::g_seq_errors.load(std::memory_order_acquire);
    res.stalls_completed = detail::g_stalls_done.load(std::memory_order_acquire);
    res.max_stall_recovery_ms = detail::g_max_stall_rec_ms.load(std::memory_order_acquire);
    res.max_rotation_us = detail::g_max_rot_us.load(std::memory_order_acquire);
    res.hb_total = detail::g_hb_total.load(std::memory_order_acquire);
    res.hb_during_stall = detail::g_hb_during_stall.load(std::memory_order_acquire);
    res.ring_peak_bytes = detail::g_ring.peak_count * detail::k_daq_frame_bytes;
    res.ring_capacity_bytes = usable_ring_bytes;

    const bool fs_clean = !detail::g_drain_fs_error.load(std::memory_order_acquire);
    const bool all_phys_verified =
        !res.physical_sd_backed ||
        (res.phys_verified_frames == res.generated_frames && res.phys_readback_errors == 0U);
    const bool lossless_ok = (res.overrun_frames == 0U) && (res.deadline_misses == 0U);
    res.passed = res.async_growth_ok && res.post_soak_readback_ok && fs_clean &&
                 all_phys_verified && (res.generated_frames > 0U) &&
                 (res.produced_frames == res.generated_frames) &&
                 (res.drained_frames == res.generated_frames) &&
                 (res.verified_frames == res.generated_frames) && (res.crc_errors == 0U) &&
                 (res.seq_errors == 0U) && (res.stalls_completed >= 1U) &&
                 (res.hb_during_stall >= 5U) && lossless_ok;

    printk("[PHASE3] Summary: gen=%u prod=%u drain=%u ver=%u phys_ver=%u(%u files) ovr=%u "
           "dmiss=%u crc_err=%u seq_err=%u rb_err=%u stalls=%u rec_max=%ums rot_max=%uus "
           "hb_stall=%u/%u peak=%u/%u B async_growth=%u -> %s\n",
           static_cast<unsigned>(res.generated_frames), static_cast<unsigned>(res.produced_frames),
           static_cast<unsigned>(res.drained_frames), static_cast<unsigned>(res.verified_frames),
           static_cast<unsigned>(res.phys_verified_frames),
           static_cast<unsigned>(res.files_phys_verified),
           static_cast<unsigned>(res.overrun_frames), static_cast<unsigned>(res.deadline_misses),
           static_cast<unsigned>(res.crc_errors), static_cast<unsigned>(res.seq_errors),
           static_cast<unsigned>(res.phys_readback_errors),
           static_cast<unsigned>(res.stalls_completed),
           static_cast<unsigned>(res.max_stall_recovery_ms),
           static_cast<unsigned>(res.max_rotation_us), static_cast<unsigned>(res.hb_during_stall),
           static_cast<unsigned>(res.hb_total), static_cast<unsigned>(res.ring_peak_bytes),
           static_cast<unsigned>(res.ring_capacity_bytes), res.async_growth_ok ? 1U : 0U,
           res.passed ? "PASS" : "FAIL");
    return res;
}

} // namespace atlas::hw_qual
