// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
//
// RTOS and POSIX/Linux integration example:
// - Live host POSIX/Linux runtime integration (posix_mutex, posix_condvar, posix_monotonic_clock,
//   posix_scheduler_worker, posix::fd_table, compat::vfs_bridge, and zephyr_vfs_driver dispatch).
// - Compile-guarded FreeRTOS, ThreadX, and Zephyr RTOS adapter wiring patterns for kernel targets.
//
// Validation boundary note:
//   Host execution exercises the live POSIX/Linux adapters and the portable Zephyr VFS dispatch
//   bridge in-process. FreeRTOS, ThreadX, and Zephyr kernel primitives require their respective
//   RTOS SDK headers and kernel targets (distinct from physical MCU board bring-up).

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/adapters/rtos_adapters.hpp"
#include "atlas/adapters/zephyr_vfs_adapter.hpp"
#include "atlas/compat/newlib_syscalls.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/posix/fd_table.hpp"
#include "atlas/scheduler/request_scheduler.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <thread>

namespace
{

// ── Compile-time RTOS adapter wiring patterns (zero dynamic allocation) ──────
#if defined(ATLAS_ADAPTER_FREERTOS)
void configure_freertos_storage(atlas::fs::filesystem_backend& backend) noexcept
{
    static atlas::adapters::freertos_mutex table_mtx;
    static atlas::adapters::freertos_mutex vol_mtx;
    static atlas::adapters::freertos_condvar quiesce_cv;
    static atlas::vfs::vfs_instance<2U, 8U, 4U> vfs(&table_mtx, nullptr, nullptr, &quiesce_cv);
    (void)vfs.mount("/flash", backend, atlas::vfs::mount_options{.volume_mutex = &vol_mtx});
}
#endif

#if defined(ATLAS_ADAPTER_THREADX)
void configure_threadx_storage(atlas::fs::filesystem_backend& backend) noexcept
{
    static atlas::adapters::threadx_mutex table_mtx;
    static atlas::adapters::threadx_mutex vol_mtx;
    static atlas::adapters::threadx_condvar quiesce_cv;
    static atlas::vfs::vfs_instance<2U, 8U, 4U> vfs(&table_mtx, nullptr, nullptr, &quiesce_cv);
    (void)vfs.mount("/flash", backend, atlas::vfs::mount_options{.volume_mutex = &vol_mtx});
}
#endif

#if defined(ATLAS_ADAPTER_ZEPHYR)
void configure_zephyr_storage(atlas::fs::filesystem_backend& backend) noexcept
{
    static atlas::adapters::zephyr_mutex table_mtx;
    static atlas::adapters::zephyr_mutex vol_mtx;
    static atlas::adapters::zephyr_condvar quiesce_cv;
    static atlas::vfs::vfs_instance<2U, 8U, 4U> vfs(&table_mtx, nullptr, nullptr, &quiesce_cv);
    (void)vfs.mount("/flash", backend, atlas::vfs::mount_options{.volume_mutex = &vol_mtx});
}
#endif

} // namespace

int main()
{
    using atlas::core::error;

    std::printf("[rtos_and_posix_integration] Live Host POSIX/Linux + Portable Zephyr VFS Bridge\n");
    std::printf("  Note: Host run executes live POSIX adapters + portable zephyr_vfs_driver.\n");
    std::printf("        FreeRTOS/ThreadX/Zephyr kernel primitives activate under their RTOS SDKs.\n");

    // 1. Live POSIX/Linux synchronization, monotonic clock, and VFS mount
    atlas::sim::static_ram_block_device<64U> disk;
    atlas::littlefs::littlefs_volume lfs(disk);
    if (lfs.format(atlas::partition::destructive_authorization::authorize()) != error::ok)
    {
        std::fprintf(stderr, "format failed\n");
        return 1;
    }

    atlas::adapters::posix_mutex table_mtx;
    atlas::adapters::posix_mutex vol_mtx;
    atlas::adapters::posix_mutex sched_mtx;
    atlas::adapters::posix_condvar quiesce_cv;
    atlas::adapters::posix_monotonic_clock clk;

    atlas::vfs::vfs_instance<2U, 8U, 4U> vfs(&table_mtx, nullptr, &clk, &quiesce_cv);
    if (vfs.mount("/sys", lfs, atlas::vfs::mount_options{.volume_mutex = &vol_mtx}) != error::ok)
    {
        std::fprintf(stderr, "mount failed\n");
        return 1;
    }

    // 2. POSIX fd_table write + read
    atlas::posix::fd_table<decltype(vfs), 8U> fds(vfs);
    int err = 0;
    const int fd = fds.open("/sys/status.txt",
                            atlas::posix::k_o_wronly | atlas::posix::k_o_creat |
                                atlas::posix::k_o_trunc,
                            err);
    if (fd < 0)
    {
        std::fprintf(stderr, "posix open failed (errno=%d)\n", err);
        return 1;
    }
    constexpr std::string_view k_msg = "posix-live-ok\n";
    if (fds.write(fd, k_msg.data(), k_msg.size(), err) != static_cast<int64_t>(k_msg.size()) ||
        fds.close(fd, err) != 0)
    {
        std::fprintf(stderr, "posix write/close failed\n");
        return 1;
    }

    // 3. Portable Zephyr VFS dispatch adapter over compat::vfs_bridge (runs on host & Zephyr)
    const atlas::compat::vfs_bridge bridge = atlas::compat::make_vfs_bridge(vfs);
    atlas::adapters::zephyr_vfs_driver zdrv(bridge);
    atlas::vfs::file_handle zh{};
    if (zdrv.z_open(zh, "/sys/status.txt", true, false, false, false) != 0)
    {
        std::fprintf(stderr, "zephyr_vfs_driver z_open failed\n");
        return 1;
    }
    std::array<char, 64U> zbuf{};
    const std::ptrdiff_t zn = zdrv.z_read(zh, zbuf.data(), zbuf.size());
    (void)zdrv.z_close(zh);
    if (zn != static_cast<std::ptrdiff_t>(k_msg.size()) ||
        std::string_view(zbuf.data(), static_cast<std::size_t>(zn)) != k_msg)
    {
        std::fprintf(stderr, "zephyr_vfs_driver read verification failed\n");
        return 1;
    }

    // 4. POSIX background scheduler worker thread
    auto fh = vfs.open("/sys/events.log",
                       atlas::fs::open_flags::write | atlas::fs::open_flags::create);
    if (!fh.has_value())
    {
        std::fprintf(stderr, "open events.log failed\n");
        return 1;
    }
    atlas::scheduler::request_scheduler<decltype(vfs), 8U, 128U> sched(vfs, &sched_mtx, &clk);
    atlas::adapters::posix_scheduler_worker<decltype(sched)> worker(sched, 50U);
    worker.start();

    std::atomic<bool> done{false};
    auto cb = [](void* ctx, atlas::scheduler::request_id,
                 atlas::scheduler::completion_result res) noexcept {
        if (res.err == atlas::core::error::ok)
        {
            static_cast<std::atomic<bool>*>(ctx)->store(true, std::memory_order_release);
        }
    };
    constexpr std::string_view k_ev = "worker-event\n";
    (void)sched.submit_write(
        fh.value(),
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(k_ev.data()), k_ev.size()),
        atlas::scheduler::priority::high, 0U, cb, &done);

    for (int i = 0; i < 500 && !done.load(std::memory_order_acquire); ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    worker.stop();
    (void)vfs.close(fh.value());
    (void)vfs.unmount("/sys");

    if (!done.load(std::memory_order_acquire))
    {
        std::fprintf(stderr, "posix_scheduler_worker did not complete\n");
        return 1;
    }

    std::printf("  [PASS] Host POSIX adapters + fd_table + posix_scheduler_worker + zephyr_vfs_driver\n");
    return 0;
}
