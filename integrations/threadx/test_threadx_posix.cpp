// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file test_threadx_posix.cpp
/// @brief Real Eclipse ThreadX v6.5.2 Linux POSIX-port priority-based integration tests:
///   1. Concurrent multi-priority VFS R/W using threadx_mutex + threadx_condvar.
///   2. Priority-safe VFS close() quiescence (HIGH priority thread closes handle while LOW
///      priority thread is in-flight inside a slow read).
///   3. Priority-safe VFS unmount(force=true) quiescence (HIGH priority forced unmount
///      while LOW priority thread is in-flight).
///   4. Priority-safe Newlib syscall bridge with injected threadx_mutex + threadx_condvar.

#define ATLAS_ADAPTER_THREADX 1

#include "atlas/adapters/rtos_adapters.hpp"
#include "atlas/compat/newlib_syscalls.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>

namespace
{

/// Block device that sleeps inside read_sectors() using ThreadX tx_thread_sleep()
/// when armed, deterministically holding VFS `in_flight > 0` while a higher-priority
/// ThreadX thread preempts.
class threadx_delayed_block_device final : public atlas::block::block_device
{
public:
    explicit threadx_delayed_block_device(atlas::block::block_device& inner) noexcept
        : m_inner(inner)
    {
    }

    void arm_read_delay(ULONG ticks) noexcept
    {
        m_delay_ticks.store(ticks, std::memory_order_release);
        m_entered.store(false, std::memory_order_release);
        m_armed.store(true, std::memory_order_release);
    }

    bool entered() const noexcept { return m_entered.load(std::memory_order_acquire); }

    atlas::block::block_device_info info() const noexcept override { return m_inner.info(); }

    atlas::core::error read_sectors(uint64_t lba,
                                    uint32_t count,
                                    std::span<uint8_t> dst) noexcept override
    {
        bool expected = true;
        if (m_armed.compare_exchange_strong(expected, false, std::memory_order_acq_rel))
        {
            m_entered.store(true, std::memory_order_release);
            // Yield to higher-priority ThreadX threads while holding VFS in_flight > 0.
            (void)tx_thread_sleep(m_delay_ticks.load(std::memory_order_acquire));
        }
        return m_inner.read_sectors(lba, count, dst);
    }

    atlas::core::error write_sectors(uint64_t lba,
                                     uint32_t count,
                                     std::span<const uint8_t> src) noexcept override
    {
        return m_inner.write_sectors(lba, count, src);
    }

    atlas::core::error sync() noexcept override { return m_inner.sync(); }

private:
    atlas::block::block_device& m_inner;
    std::atomic<bool> m_armed{false};
    std::atomic<bool> m_entered{false};
    std::atomic<ULONG> m_delay_ticks{0};
};

atlas::sim::static_ram_block_device<256U> g_ram;
threadx_delayed_block_device g_dev(g_ram);
atlas::littlefs::littlefs_volume g_lfs(g_dev);

atlas::vfs::vfs_instance<2U, 8U, 4U>* g_vfs = nullptr;
atlas::compat::vfs_bridge g_bridge{};

std::atomic<int> g_phase1_done{0};
std::atomic<int> g_errors{0};

atlas::vfs::file_handle g_shared_fh{};
std::atomic<bool> g_low_read_done{false};
std::atomic<bool> g_high_close_done{false};
std::atomic<bool> g_low_unmount_read_done{false};

TX_THREAD g_thread_low{};
TX_THREAD g_thread_high{};
TX_THREAD g_thread_watchdog{};

constexpr std::size_t kStackBytes = 65536U;
alignas(16) uint8_t g_stack_low[kStackBytes]{};
alignas(16) uint8_t g_stack_high[kStackBytes]{};
alignas(16) uint8_t g_stack_watchdog[kStackBytes]{};

void low_priority_entry(ULONG)
{
    // Phase 1: 25 verified VFS cycles concurrent with high-priority thread
    std::array<uint8_t, 256U> wbuf{};
    std::array<uint8_t, 256U> rbuf{};
    for (uint32_t iter = 0; iter < 25U; ++iter)
    {
        wbuf.fill(static_cast<uint8_t>((0x20U + iter) & 0xFFU));
        auto fw = g_vfs->open("/vol/tx_low.bin",
                              atlas::fs::open_flags::write | atlas::fs::open_flags::create |
                                  atlas::fs::open_flags::truncate);
        if (!fw.has_value() || !g_vfs->write(fw.value(), wbuf).has_value() ||
            g_vfs->close(fw.value()) != atlas::core::error::ok)
        {
            g_errors.fetch_add(1);
            break;
        }
        auto fr = g_vfs->open("/vol/tx_low.bin", atlas::fs::open_flags::read);
        if (!fr.has_value())
        {
            g_errors.fetch_add(1);
            break;
        }
        auto nr = g_vfs->read(fr.value(), rbuf);
        (void)g_vfs->close(fr.value());
        if (!nr.has_value() || nr.value() != rbuf.size() ||
            std::memcmp(wbuf.data(), rbuf.data(), wbuf.size()) != 0)
        {
            g_errors.fetch_add(1);
            break;
        }
        (void)tx_thread_sleep(1);
    }

    // Exercise priority-safe Newlib syscall bridge with injected threadx_mutex
    int err = 0;
    const int fd = atlas::compat::atlas_sys_open("/vol/tx_sys.txt", O_RDWR | O_CREAT | O_TRUNC, &err);
    if (fd < 3)
    {
        g_errors.fetch_add(1);
    }
    else
    {
        const char msg[] = "threadx-prio-safe";
        if (atlas::compat::atlas_sys_write(fd, msg, sizeof(msg) - 1U, &err) !=
                static_cast<std::ptrdiff_t>(sizeof(msg) - 1U) ||
            atlas::compat::atlas_sys_close(fd, &err) != 0)
        {
            g_errors.fetch_add(1);
        }
    }

    g_phase1_done.fetch_add(1);
    while (g_phase1_done.load() < 2)
    {
        (void)tx_thread_sleep(1);
    }

    // Phase 2: Seed 2 KiB file, arm 15-tick delay inside read_sectors(), and start vfs.read(h).
    // HIGH-priority thread will preempt mid-read and call vfs.close(h).
    {
        std::array<uint8_t, 2048U> big{};
        big.fill(0x6BU);
        auto fw = g_vfs->open("/vol/tx_quiesce.bin",
                              atlas::fs::open_flags::write | atlas::fs::open_flags::create |
                                  atlas::fs::open_flags::truncate);
        if (!fw.has_value() || !g_vfs->write(fw.value(), big).has_value() ||
            g_vfs->sync(fw.value()) != atlas::core::error::ok ||
            g_vfs->close(fw.value()) != atlas::core::error::ok)
        {
            g_errors.fetch_add(1);
        }
        auto fr = g_vfs->open("/vol/tx_quiesce.bin", atlas::fs::open_flags::read);
        if (!fr.has_value())
        {
            g_errors.fetch_add(1);
        }
        else
        {
            g_shared_fh = fr.value();
            g_dev.arm_read_delay(15);
            std::array<uint8_t, 2048U> out{};
            auto nr = g_vfs->read(g_shared_fh, out);
            if (!nr.has_value() || nr.value() != out.size() || out[0] != 0x6BU)
            {
                g_errors.fetch_add(1);
            }
        }
        g_low_read_done.store(true, std::memory_order_release);
    }

    while (!g_high_close_done.load(std::memory_order_acquire))
    {
        (void)tx_thread_sleep(1);
    }

    // Phase 3: Open again, arm 15-tick delay inside read_sectors(), and start vfs.read().
    // HIGH-priority thread will preempt mid-read and call vfs.unmount("/vol", true).
    {
        auto fr = g_vfs->open("/vol/tx_quiesce.bin", atlas::fs::open_flags::read);
        if (!fr.has_value())
        {
            g_errors.fetch_add(1);
        }
        else
        {
            g_dev.arm_read_delay(15);
            std::array<uint8_t, 2048U> out{};
            (void)g_vfs->read(fr.value(), out);
        }
        g_low_unmount_read_done.store(true, std::memory_order_release);
    }
}

void high_priority_entry(ULONG)
{
    // Phase 1: 25 verified VFS cycles at HIGHER priority than low_priority_entry
    std::array<uint8_t, 256U> wbuf{};
    std::array<uint8_t, 256U> rbuf{};
    for (uint32_t iter = 0; iter < 25U; ++iter)
    {
        wbuf.fill(static_cast<uint8_t>((0xB0U + iter) & 0xFFU));
        auto fw = g_vfs->open("/vol/tx_high.bin",
                              atlas::fs::open_flags::write | atlas::fs::open_flags::create |
                                  atlas::fs::open_flags::truncate);
        if (!fw.has_value() || !g_vfs->write(fw.value(), wbuf).has_value() ||
            g_vfs->close(fw.value()) != atlas::core::error::ok)
        {
            g_errors.fetch_add(1);
            break;
        }
        auto fr = g_vfs->open("/vol/tx_high.bin", atlas::fs::open_flags::read);
        if (!fr.has_value())
        {
            g_errors.fetch_add(1);
            break;
        }
        auto nr = g_vfs->read(fr.value(), rbuf);
        (void)g_vfs->close(fr.value());
        if (!nr.has_value() || nr.value() != rbuf.size() ||
            std::memcmp(wbuf.data(), rbuf.data(), wbuf.size()) != 0)
        {
            g_errors.fetch_add(1);
            break;
        }
        (void)tx_thread_sleep(1);
    }

    g_phase1_done.fetch_add(1);
    while (g_phase1_done.load() < 2)
    {
        (void)tx_thread_sleep(1);
    }

    // Phase 2: Wait until LOW-priority thread is inside delayed read_sectors() (in_flight == 1)
    while (!g_dev.entered() && !g_low_read_done.load(std::memory_order_acquire))
    {
        (void)tx_thread_sleep(1);
    }
    const auto cerr = g_vfs->close(g_shared_fh);
    if (cerr != atlas::core::error::ok)
    {
        g_errors.fetch_add(1);
    }
    g_high_close_done.store(true, std::memory_order_release);

    // Phase 3: Wait until LOW-priority thread enters second delayed read_sectors()
    while (!g_low_read_done.load(std::memory_order_acquire))
    {
        (void)tx_thread_sleep(1);
    }
    (void)tx_thread_sleep(2);
    while (!g_dev.entered() && !g_low_unmount_read_done.load(std::memory_order_acquire))
    {
        (void)tx_thread_sleep(1);
    }
    const auto uerr = g_vfs->unmount("/vol", true);
    if (uerr != atlas::core::error::ok)
    {
        g_errors.fetch_add(1);
    }

    const int errs = g_errors.load();
    if (errs == 0)
    {
        std::printf(
            "[INTEGRATION] PASS: Eclipse ThreadX v6.5.2 Linux POSIX port "
            "(multi-priority VFS R/W, HIGH-prio close() & forced unmount() drained LOW-prio "
            "in-flight read via threadx_mutex/threadx_condvar without livelock; syscall bridge verified)\n");
        std::fflush(stdout);
        std::_Exit(0);
    }
    std::fprintf(stderr, "FAIL: ThreadX priority integration encountered %d errors\n", errs);
    std::_Exit(1);
}

void watchdog_entry(ULONG)
{
    (void)tx_thread_sleep(500);
    std::fprintf(stderr, "FAIL: ThreadX priority-inversion watchdog timeout!\n");
    std::fflush(stderr);
    std::_Exit(2);
}

} // namespace

extern "C" void tx_application_define(void*)
{
    if (g_lfs.format(atlas::partition::destructive_authorization::authorize()) !=
        atlas::core::error::ok)
    {
        std::fprintf(stderr, "FAIL: LittleFS format failed\n");
        std::_Exit(1);
    }

    static atlas::adapters::threadx_mutex vfs_mtx(const_cast<char*>("vfs_mtx"));
    static atlas::adapters::threadx_mutex vol_mtx(const_cast<char*>("vol_mtx"));
    static atlas::adapters::threadx_mutex sys_mtx(const_cast<char*>("sys_mtx"));
    static atlas::adapters::threadx_condvar quiesce_cv(const_cast<char*>("quiesce_cv"));
    static atlas::adapters::threadx_condvar sys_cv(const_cast<char*>("sys_cv"));
    static atlas::vfs::vfs_instance<2U, 8U, 4U> vfs(&vfs_mtx, nullptr, nullptr, &quiesce_cv);

    g_vfs = &vfs;

    atlas::vfs::mount_options opts{};
    opts.volume_mutex = &vol_mtx;
    if (vfs.mount("/vol", g_lfs, opts) != atlas::core::error::ok)
    {
        std::fprintf(stderr, "FAIL: vfs.mount failed\n");
        std::_Exit(1);
    }

    g_bridge = atlas::compat::make_vfs_bridge(vfs);
    atlas::compat::register_syscall_bridge(&g_bridge, nullptr, 0U, &sys_mtx, &sys_cv);

    // Note: in ThreadX, lower numeric priority = higher preemption priority.
    (void)tx_thread_create(&g_thread_low, const_cast<char*>("atlas_low"), low_priority_entry, 0,
                           g_stack_low, kStackBytes, 10, 10, TX_NO_TIME_SLICE, TX_AUTO_START);
    (void)tx_thread_create(&g_thread_high, const_cast<char*>("atlas_high"), high_priority_entry, 0,
                           g_stack_high, kStackBytes, 5, 5, TX_NO_TIME_SLICE, TX_AUTO_START);
    (void)tx_thread_create(&g_thread_watchdog, const_cast<char*>("watchdog"), watchdog_entry, 0,
                           g_stack_watchdog, kStackBytes, 1, 1, TX_NO_TIME_SLICE, TX_AUTO_START);
}

int main()
{
    tx_kernel_enter();
    return 1;
}
