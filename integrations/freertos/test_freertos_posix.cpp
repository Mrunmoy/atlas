// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file test_freertos_posix.cpp
/// @brief Real FreeRTOS-Kernel V11.3.3 Linux POSIX-port priority-based integration tests:
///   1. Concurrent multi-priority VFS R/W using freertos_mutex + freertos_condvar.
///   2. Priority-safe VFS close() quiescence (HIGH priority task closes handle while LOW
///      priority task is in-flight inside a slow read — would livelock under busy-wait!).
///   3. Priority-safe VFS unmount(force=true) quiescence (HIGH priority forced unmount
///      while LOW priority task is in-flight).
///   4. Priority-safe Newlib syscall bridge with injected freertos_mutex.

#define ATLAS_ADAPTER_FREERTOS 1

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

/// Block device that yields/sleeps inside read_sectors() using FreeRTOS vTaskDelay()
/// when armed, deterministically holding VFS `in_flight > 0` while a higher-priority task preempts.
class freertos_delayed_block_device final : public atlas::block::block_device
{
public:
    explicit freertos_delayed_block_device(atlas::block::block_device& inner) noexcept
        : m_inner(inner)
    {
    }

    void arm_read_delay(TickType_t ticks) noexcept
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
            // Yield to higher-priority tasks while holding VFS in_flight > 0!
            vTaskDelay(m_delay_ticks.load(std::memory_order_acquire));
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
    std::atomic<TickType_t> m_delay_ticks{0};
};

atlas::sim::static_ram_block_device<256U> g_ram;
freertos_delayed_block_device g_dev(g_ram);
atlas::littlefs::littlefs_volume g_lfs(g_dev);

atlas::adapters::freertos_mutex* g_vfs_mtx = nullptr;
atlas::adapters::freertos_mutex* g_vol_mtx = nullptr;
atlas::adapters::freertos_mutex* g_sys_mtx = nullptr;
atlas::adapters::freertos_condvar* g_quiesce_cv = nullptr;
atlas::vfs::vfs_instance<2U, 8U, 4U>* g_vfs = nullptr;
atlas::compat::vfs_bridge g_bridge{};

std::atomic<int> g_phase1_done{0};
std::atomic<int> g_errors{0};

// Synchronization for Priority Quiescence Tests (Phase 2 & Phase 3)
atlas::vfs::file_handle g_shared_fh{};
std::atomic<bool> g_low_read_done{false};
std::atomic<bool> g_high_close_done{false};
std::atomic<bool> g_low_unmount_read_done{false};
std::atomic<bool> g_high_unmount_done{false};

StaticTask_t g_idle_tcb{};
StackType_t g_idle_stack[configMINIMAL_STACK_SIZE];

StaticTask_t g_tcb_low{};
StackType_t g_stack_low[configMINIMAL_STACK_SIZE * 2];

StaticTask_t g_tcb_high{};
StackType_t g_stack_high[configMINIMAL_STACK_SIZE * 2];

StaticTask_t g_tcb_watchdog{};
StackType_t g_stack_watchdog[configMINIMAL_STACK_SIZE];

void low_priority_task(void*)
{
    // Phase 1: 30 verified VFS cycles concurrent with high-priority task
    std::array<uint8_t, 256U> wbuf{};
    std::array<uint8_t, 256U> rbuf{};
    for (uint32_t iter = 0; iter < 30U; ++iter)
    {
        wbuf.fill(static_cast<uint8_t>((0x10U + iter) & 0xFFU));
        auto fw = g_vfs->open("/vol/low.bin",
                              atlas::fs::open_flags::write | atlas::fs::open_flags::create |
                                  atlas::fs::open_flags::truncate);
        if (!fw.has_value() || !g_vfs->write(fw.value(), wbuf).has_value() ||
            g_vfs->close(fw.value()) != atlas::core::error::ok)
        {
            g_errors.fetch_add(1);
            break;
        }
        auto fr = g_vfs->open("/vol/low.bin", atlas::fs::open_flags::read);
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
        vTaskDelay(1);
    }

    // Also exercise priority-safe Newlib syscall bridge with injected freertos_mutex
    int err = 0;
    const int fd = atlas::compat::atlas_sys_open("/vol/sys_low.txt", O_RDWR | O_CREAT | O_TRUNC, &err);
    if (fd < 3)
    {
        g_errors.fetch_add(1);
    }
    else
    {
        const char msg[] = "freertos-prio-safe";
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
        vTaskDelay(1);
    }

    // Phase 2: Seed 2 KiB file, arm 20-tick delay inside read_sectors(), and start vfs.read(h).
    // HIGH-priority task will preempt mid-read and call vfs.close(h)!
    {
        std::array<uint8_t, 2048U> big{};
        big.fill(0x5AU);
        auto fw = g_vfs->open("/vol/quiesce.bin",
                              atlas::fs::open_flags::write | atlas::fs::open_flags::create |
                                  atlas::fs::open_flags::truncate);
        if (!fw.has_value() || !g_vfs->write(fw.value(), big).has_value() ||
            g_vfs->sync(fw.value()) != atlas::core::error::ok ||
            g_vfs->close(fw.value()) != atlas::core::error::ok)
        {
            g_errors.fetch_add(1);
        }
        auto fr = g_vfs->open("/vol/quiesce.bin", atlas::fs::open_flags::read);
        if (!fr.has_value())
        {
            g_errors.fetch_add(1);
        }
        else
        {
            g_shared_fh = fr.value();
            g_dev.arm_read_delay(20);
            std::array<uint8_t, 2048U> out{};
            auto nr = g_vfs->read(g_shared_fh, out);
            if (!nr.has_value() || nr.value() != out.size() || out[0] != 0x5AU)
            {
                g_errors.fetch_add(1);
            }
        }
        g_low_read_done.store(true, std::memory_order_release);
    }

    while (!g_high_close_done.load(std::memory_order_acquire))
    {
        vTaskDelay(1);
    }

    // Phase 3: Open again, arm 20-tick delay inside read_sectors(), and start vfs.read().
    // HIGH-priority task will preempt mid-read and call vfs.unmount("/vol", true)!
    {
        auto fr = g_vfs->open("/vol/quiesce.bin", atlas::fs::open_flags::read);
        if (!fr.has_value())
        {
            g_errors.fetch_add(1);
        }
        else
        {
            g_dev.arm_read_delay(20);
            std::array<uint8_t, 2048U> out{};
            (void)g_vfs->read(fr.value(), out);
        }
        g_low_unmount_read_done.store(true, std::memory_order_release);
    }

    vTaskDelete(nullptr);
}

void high_priority_task(void*)
{
    // Phase 1: 30 verified VFS cycles at HIGHER priority than low_priority_task
    std::array<uint8_t, 256U> wbuf{};
    std::array<uint8_t, 256U> rbuf{};
    for (uint32_t iter = 0; iter < 30U; ++iter)
    {
        wbuf.fill(static_cast<uint8_t>((0xA0U + iter) & 0xFFU));
        auto fw = g_vfs->open("/vol/high.bin",
                              atlas::fs::open_flags::write | atlas::fs::open_flags::create |
                                  atlas::fs::open_flags::truncate);
        if (!fw.has_value() || !g_vfs->write(fw.value(), wbuf).has_value() ||
            g_vfs->close(fw.value()) != atlas::core::error::ok)
        {
            g_errors.fetch_add(1);
            break;
        }
        auto fr = g_vfs->open("/vol/high.bin", atlas::fs::open_flags::read);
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
        vTaskDelay(1);
    }

    g_phase1_done.fetch_add(1);
    while (g_phase1_done.load() < 2)
    {
        vTaskDelay(1);
    }

    // Phase 2: Wait until LOW-priority task is genuinely inside delayed read_sectors() (in_flight==1)
    while (!g_dev.entered() && !g_low_read_done.load(std::memory_order_acquire))
    {
        vTaskDelay(1);
    }
    // Preempting HIGH-priority close() MUST block/yield via freertos_condvar so LOW-priority finishes!
    const auto cerr = g_vfs->close(g_shared_fh);
    if (cerr != atlas::core::error::ok)
    {
        g_errors.fetch_add(1);
    }
    g_high_close_done.store(true, std::memory_order_release);

    // Phase 3: Wait until LOW-priority task enters second delayed read_sectors()
    while (!g_low_read_done.load(std::memory_order_acquire))
    {
        vTaskDelay(1);
    }
    vTaskDelay(2);
    while (!g_dev.entered() && !g_low_unmount_read_done.load(std::memory_order_acquire))
    {
        vTaskDelay(1);
    }
    // Preempting HIGH-priority forced unmount MUST drain ms.in_flight via freertos_condvar!
    const auto uerr = g_vfs->unmount("/vol", true);
    if (uerr != atlas::core::error::ok)
    {
        g_errors.fetch_add(1);
    }
    g_high_unmount_done.store(true, std::memory_order_release);

    // Phase 4: Multi-waiter, multi-priority broadcast test on freertos_condvar
    {
        static atlas::adapters::freertos_mutex bc_mtx;
        static atlas::adapters::freertos_condvar bc_cv;
        static std::atomic<bool> bc_go{false};
        static std::atomic<int> bc_waiting{0};
        static std::atomic<int> bc_woken{0};
        static StaticTask_t tcb_w1, tcb_w2;
        static StackType_t stk_w1[configMINIMAL_STACK_SIZE];
        static StackType_t stk_w2[configMINIMAL_STACK_SIZE];

        auto waiter_fn = [](void*) {
            bc_mtx.lock();
            bc_waiting.fetch_add(1, std::memory_order_release);
            while (!bc_go.load(std::memory_order_acquire))
            {
                bc_cv.wait(bc_mtx);
            }
            bc_mtx.unlock();
            bc_woken.fetch_add(1, std::memory_order_release);
            vTaskDelete(nullptr);
        };

        // Spawn two simultaneous waiters at DIFFERENT priorities (+2 and +4)
        xTaskCreateStatic(waiter_fn, "bc_w_med", configMINIMAL_STACK_SIZE, nullptr,
                          tskIDLE_PRIORITY + 2, stk_w1, &tcb_w1);
        xTaskCreateStatic(waiter_fn, "bc_w_hi", configMINIMAL_STACK_SIZE, nullptr,
                          tskIDLE_PRIORITY + 4, stk_w2, &tcb_w2);

        while (bc_waiting.load(std::memory_order_acquire) < 2)
        {
            vTaskDelay(1);
        }
        // Single broadcast MUST wake both waiters deterministically!
        bc_mtx.lock();
        bc_go.store(true, std::memory_order_release);
        bc_cv.notify_all();
        bc_mtx.unlock();

        int wait_ticks = 0;
        while (bc_woken.load(std::memory_order_acquire) < 2 && wait_ticks < 200)
        {
            vTaskDelay(1);
            ++wait_ticks;
        }
        if (bc_woken.load(std::memory_order_acquire) != 2)
        {
            g_errors.fetch_add(1);
        }
    }

    const int errs = g_errors.load();
    if (errs == 0)
    {
        std::printf(
            "[INTEGRATION] PASS: FreeRTOS V11.3.3 priority-safe quiescence & multi-waiter broadcast "
            "(HIGH-prio close() & forced unmount() drained LOW-prio in-flight read without livelock; "
            "2 multi-priority waiters woken by single notify_all(); priority-safe syscall bridge verified)\n");
        std::fflush(stdout);
        std::_Exit(0);
    }
    std::fprintf(stderr, "FAIL: FreeRTOS priority integration encountered %d errors\n", errs);
    std::_Exit(1);
}

void watchdog_task(void*)
{
    // If priority-inversion livelock occurred, exit non-zero after 5 seconds instead of hanging.
    vTaskDelay(pdMS_TO_TICKS(5000));
    std::fprintf(stderr, "FAIL: FreeRTOS priority-inversion watchdog timeout!\n");
    std::fflush(stderr);
    std::_Exit(2);
}

} // namespace

extern "C" void vApplicationGetIdleTaskMemory(StaticTask_t** ppxIdleTaskTCBBuffer,
                                              StackType_t** ppxIdleTaskStackBuffer,
                                              StackType_t* pulIdleTaskStackSize)
{
    *ppxIdleTaskTCBBuffer = &g_idle_tcb;
    *ppxIdleTaskStackBuffer = g_idle_stack;
    *pulIdleTaskStackSize = configMINIMAL_STACK_SIZE;
}

int main()
{
    if (g_lfs.format(atlas::partition::destructive_authorization::authorize()) !=
        atlas::core::error::ok)
    {
        std::fprintf(stderr, "FAIL: LittleFS format failed\n");
        return 1;
    }

    static atlas::adapters::freertos_mutex vfs_mtx;
    static atlas::adapters::freertos_mutex vol_mtx;
    static atlas::adapters::freertos_mutex sys_mtx;
    static atlas::adapters::freertos_condvar quiesce_cv;
    static atlas::adapters::freertos_condvar sys_cv;
    static atlas::vfs::vfs_instance<2U, 8U, 4U> vfs(&vfs_mtx, nullptr, nullptr, &quiesce_cv);

    g_vfs_mtx = &vfs_mtx;
    g_vol_mtx = &vol_mtx;
    g_sys_mtx = &sys_mtx;
    g_quiesce_cv = &quiesce_cv;
    g_vfs = &vfs;

    atlas::vfs::mount_options opts{};
    opts.volume_mutex = &vol_mtx;
    if (vfs.mount("/vol", g_lfs, opts) != atlas::core::error::ok)
    {
        std::fprintf(stderr, "FAIL: vfs.mount failed\n");
        return 1;
    }

    g_bridge = atlas::compat::make_vfs_bridge(vfs);
    atlas::compat::register_syscall_bridge(&g_bridge, nullptr, 0U, &sys_mtx, &sys_cv);

    xTaskCreateStatic(low_priority_task, "atlas_low", configMINIMAL_STACK_SIZE * 2, nullptr,
                      tskIDLE_PRIORITY + 1, g_stack_low, &g_tcb_low);
    xTaskCreateStatic(high_priority_task, "atlas_high", configMINIMAL_STACK_SIZE * 2, nullptr,
                      tskIDLE_PRIORITY + 3, g_stack_high, &g_tcb_high);
    xTaskCreateStatic(watchdog_task, "watchdog", configMINIMAL_STACK_SIZE, nullptr,
                      tskIDLE_PRIORITY + 5, g_stack_watchdog, &g_tcb_watchdog);

    vTaskStartScheduler();
    return 1;
}
