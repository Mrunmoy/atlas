// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

#include "atlas/core/crc.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/partition/mbr.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "shared_axi_pool.hpp"

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <span>

namespace atlas::hw_qual
{

struct phase3_result
{
    bool passed{false};
    uint32_t produced_frames{0U};
    uint32_t drained_frames{0U};
    uint32_t verified_frames{0U};
    uint32_t overrun_frames{0U};
    uint32_t crc_errors{0U};
    uint32_t seq_errors{0U};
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
static K_THREAD_STACK_DEFINE(g_drain_stack, 4096);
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
inline std::atomic<uint32_t> g_produced{0U};
inline std::atomic<uint32_t> g_drained{0U};
inline std::atomic<uint32_t> g_verified{0U};
inline std::atomic<uint32_t> g_overruns{0U};
inline std::atomic<uint32_t> g_crc_errors{0U};
inline std::atomic<uint32_t> g_seq_errors{0U};
inline std::atomic<uint32_t> g_hb_total{0U};
inline std::atomic<uint32_t> g_hb_during_stall{0U};
inline std::atomic<uint32_t> g_fs_rotations{0U};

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
    static std::array<uint8_t, k_daq_frame_bytes> frame{};
    atlas::sim::span_ram_block_device sink_dev{
        std::span<uint8_t>(g_axi_pool.p3.lfs_backing.data(), g_axi_pool.p3.lfs_backing.size()),
        512U};
    auto* lfs =
        new (g_axi_pool.p3.lfs_vol_mem.data()) atlas::littlefs::littlefs_volume(sink_dev);

    const bool fs_ok =
        (lfs->format(atlas::partition::destructive_authorization::authorize()) ==
         atlas::core::error::ok) &&
        (lfs->mount(false) == atlas::core::error::ok);

    bool stall_injected = false;
    const int64_t start_ms = k_uptime_get();
    uint32_t file_bytes = 0U;
    uint32_t active_slot = 0U;
    atlas::fs::backend_handle fh{};
    bool fh_open = false;

    auto open_rotating = [&]() noexcept {
        if (!fs_ok)
        {
            return;
        }
        if (fh_open)
        {
            (void)lfs->sync_file(fh);
            (void)lfs->close(fh);
            fh_open = false;
        }
        const char* path = (active_slot == 0U) ? "/daq_a.bin" : "/daq_b.bin";
        const auto res = lfs->open(path, atlas::fs::open_flags::write |
                                             atlas::fs::open_flags::create |
                                             atlas::fs::open_flags::truncate);
        if (res.has_value())
        {
            fh = res.value();
            fh_open = true;
            file_bytes = 0U;
        }
    };

    open_rotating();

    while (true)
    {
        if (!stall_injected && (k_uptime_get() - start_ms) >= 2000)
        {
            stall_injected = true;
            g_stall_active.store(true, std::memory_order_release);
            printk("[PHASE3] Injecting controlled %d ms storage stall...\n", CONFIG_ATLAS_STALL_MS);
            k_sleep(K_MSEC(CONFIG_ATLAS_STALL_MS));
            g_stall_active.store(false, std::memory_order_release);
            printk("[PHASE3] Storage stall cleared; draining buffered backlog...\n");
        }

        bool popped = false;
        k_mutex_lock(&g_ring_mutex, K_FOREVER);
        if (g_ring.count > 0U)
        {
            std::memcpy(frame.data(), g_ring.buf + (g_ring.tail * k_daq_frame_bytes),
                        k_daq_frame_bytes);
            g_ring.tail = (g_ring.tail + 1U) % g_ring.cap_frames;
            --g_ring.count;
            popped = true;
        }
        k_mutex_unlock(&g_ring_mutex);

        if (!popped)
        {
            if (g_acq_done.load(std::memory_order_acquire))
            {
                break;
            }
            (void)k_sem_take(&g_ring_data_sem, K_MSEC(20));
            continue;
        }

        // Write frame into rotating Atlas LittleFS log (keeps storage bounded across 8h soak)
        if (fh_open)
        {
            if (file_bytes + k_daq_frame_bytes > 8192U)
            {
                active_slot ^= 1U;
                g_fs_rotations.fetch_add(1U, std::memory_order_relaxed);
                open_rotating();
            }
            if (fh_open)
            {
                const auto wr = lfs->write(fh, frame);
                if (wr.has_value())
                {
                    file_bytes += static_cast<uint32_t>(wr.value());
                }
            }
        }

        daq_frame_header hdr{};
        std::memcpy(&hdr, frame.data(), sizeof(hdr));
        const uint32_t calc_crc = atlas::core::crc32c(
            std::span<const uint8_t>(frame.data() + k_daq_hdr_bytes, k_daq_payload_bytes));

        verify_msg msg{};
        msg.seq = hdr.seq;
        msg.computed_crc = calc_crc;
        msg.expected_crc = (hdr.magic == k_daq_magic) ? hdr.crc32 : ~calc_crc;
        (void)k_msgq_put(&g_verify_msgq, &msg, K_MSEC(50));

        g_drained.fetch_add(1U, std::memory_order_relaxed);
    }

    if (fh_open)
    {
        (void)lfs->sync_file(fh);
        (void)lfs->close(fh);
    }
    if (fs_ok)
    {
        (void)lfs->unmount();
    }
    lfs->~littlefs_volume();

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

} // namespace detail

inline phase3_result run_phase3_daq_soak() noexcept
{
    phase3_result res{};
    const uint32_t cap_frames =
        static_cast<uint32_t>(k_daq_ring_bytes / detail::k_daq_frame_bytes);
    const uint32_t usable_ring_bytes = cap_frames * detail::k_daq_frame_bytes;
    const uint32_t stall_demand_bytes =
        (detail::k_daq_frame_bytes * 100U * static_cast<uint32_t>(CONFIG_ATLAS_STALL_MS)) / 1000U;

    printk("\n================================================================\n");
    printk("[PHASE3] Concurrent Multi-Task Zephyr DAQ + %d ms Storage Stall\n",
           CONFIG_ATLAS_STALL_MS);
    printk("[PHASE3] STM32H743 SRAM budget: AXI=512 KiB (default), D2=288 KiB (unused)\n");
    printk("[PHASE3] DAQ ring: %u KiB configured (%u frames = %u B usable), 2.5s demand=%u B (%s)\n",
           static_cast<unsigned>(CONFIG_ATLAS_DAQ_RING_KIB), static_cast<unsigned>(cap_frames),
           static_cast<unsigned>(usable_ring_bytes), static_cast<unsigned>(stall_demand_bytes),
           (usable_ring_bytes >= stall_demand_bytes) ? "LOSSLESS CAPACITY" : "BACKPRESSURE BOUNDED");
    printk("[PHASE3] Endurance target: %d s (4 Zephyr threads: Acq/P2, HB/P4, Drain/P5, Verify/P6)\n",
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
    detail::g_produced.store(0U, std::memory_order_release);
    detail::g_drained.store(0U, std::memory_order_release);
    detail::g_verified.store(0U, std::memory_order_release);
    detail::g_overruns.store(0U, std::memory_order_release);
    detail::g_crc_errors.store(0U, std::memory_order_release);
    detail::g_seq_errors.store(0U, std::memory_order_release);
    detail::g_hb_total.store(0U, std::memory_order_release);
    detail::g_hb_during_stall.store(0U, std::memory_order_release);
    detail::g_fs_rotations.store(0U, std::memory_order_release);
    k_msgq_purge(&detail::g_verify_msgq);

    const k_tid_t t_acq = k_thread_create(&detail::g_acq_thread, detail::g_acq_stack,
                                          K_THREAD_STACK_SIZEOF(detail::g_acq_stack),
                                          detail::acq_thread_entry, nullptr, nullptr, nullptr, 2, 0,
                                          K_NO_WAIT);
    const k_tid_t t_hb = k_thread_create(&detail::g_hb_thread, detail::g_hb_stack,
                                         K_THREAD_STACK_SIZEOF(detail::g_hb_stack),
                                         detail::heartbeat_thread_entry, nullptr, nullptr, nullptr,
                                         4, 0, K_NO_WAIT);
    const k_tid_t t_drain = k_thread_create(&detail::g_drain_thread, detail::g_drain_stack,
                                            K_THREAD_STACK_SIZEOF(detail::g_drain_stack),
                                            detail::drain_thread_entry, nullptr, nullptr, nullptr,
                                            5, 0, K_NO_WAIT);
    const k_tid_t t_verify = k_thread_create(&detail::g_verify_thread, detail::g_verify_stack,
                                             K_THREAD_STACK_SIZEOF(detail::g_verify_stack),
                                             detail::verify_thread_entry, nullptr, nullptr, nullptr,
                                             6, 0, K_NO_WAIT);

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
                   "stall_hb=%u rot=%u\n",
                   static_cast<unsigned>(elapsed),
                   static_cast<unsigned>(detail::g_produced.load(std::memory_order_relaxed)),
                   static_cast<unsigned>(detail::g_drained.load(std::memory_order_relaxed)),
                   static_cast<unsigned>(detail::g_verified.load(std::memory_order_relaxed)),
                   static_cast<unsigned>(detail::g_overruns.load(std::memory_order_relaxed)),
                   static_cast<unsigned>(detail::g_crc_errors.load(std::memory_order_relaxed)),
                   static_cast<unsigned>(peak_b), static_cast<unsigned>(usable_ring_bytes),
                   static_cast<unsigned>(detail::g_hb_during_stall.load(std::memory_order_relaxed)),
                   static_cast<unsigned>(detail::g_fs_rotations.load(std::memory_order_relaxed)));
        }
    }

    detail::g_daq_running.store(false, std::memory_order_release);
    (void)k_thread_join(t_acq, K_SECONDS(5));
    (void)k_thread_join(t_drain, K_SECONDS(10));
    (void)k_thread_join(t_verify, K_SECONDS(5));
    (void)k_thread_join(t_hb, K_SECONDS(5));

    res.produced_frames = detail::g_produced.load(std::memory_order_acquire);
    res.drained_frames = detail::g_drained.load(std::memory_order_acquire);
    res.verified_frames = detail::g_verified.load(std::memory_order_acquire);
    res.overrun_frames = detail::g_overruns.load(std::memory_order_acquire);
    res.crc_errors = detail::g_crc_errors.load(std::memory_order_acquire);
    res.seq_errors = detail::g_seq_errors.load(std::memory_order_acquire);
    res.hb_total = detail::g_hb_total.load(std::memory_order_acquire);
    res.hb_during_stall = detail::g_hb_during_stall.load(std::memory_order_acquire);
    res.ring_peak_bytes = detail::g_ring.peak_count * detail::k_daq_frame_bytes;
    res.ring_capacity_bytes = usable_ring_bytes;

    const bool lossless_ok = (usable_ring_bytes >= stall_demand_bytes)
                                 ? (res.overrun_frames == 0U)
                                 : true;
    res.passed = (res.produced_frames > 0U) && (res.drained_frames == res.produced_frames) &&
                 (res.verified_frames == res.produced_frames) && (res.crc_errors == 0U) &&
                 (res.seq_errors == 0U) && (res.hb_during_stall >= 5U) && lossless_ok;

    printk("[PHASE3] Summary: prod=%u drain=%u ver=%u ovr=%u crc_err=%u seq_err=%u "
           "hb_stall=%u/%u peak=%u/%u B -> %s\n",
           static_cast<unsigned>(res.produced_frames), static_cast<unsigned>(res.drained_frames),
           static_cast<unsigned>(res.verified_frames), static_cast<unsigned>(res.overrun_frames),
           static_cast<unsigned>(res.crc_errors), static_cast<unsigned>(res.seq_errors),
           static_cast<unsigned>(res.hb_during_stall), static_cast<unsigned>(res.hb_total),
           static_cast<unsigned>(res.ring_peak_bytes),
           static_cast<unsigned>(res.ring_capacity_bytes), res.passed ? "PASS" : "FAIL");
    return res;
}

} // namespace atlas::hw_qual
