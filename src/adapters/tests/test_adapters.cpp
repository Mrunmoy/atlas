// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/adapters/external_fs_adapter.hpp"
#include "atlas/adapters/posix_linux.hpp"
#include "atlas/adapters/rtos_adapters.hpp"
#include "atlas/adapters/zephyr_vfs_adapter.hpp"
#include "atlas/api/profile.hpp"
#include "atlas/compat/newlib_syscalls.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/scheduler/request_scheduler.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#include <fcntl.h>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstring>
#include <thread>

namespace atlas::adapters
{

namespace
{

TEST(AdaptersPosix, AsyncWorkerExecutesScheduledRequestsAndClocksAdvance)
{
    sim::static_ram_block_device<64U> disk;
    littlefs::littlefs_volume lfs(disk);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);

    posix_mutex table_mtx;
    posix_mutex vol_mtx;
    posix_mutex sched_mtx;
    posix_monotonic_clock mclk;
    posix_wall_clock wclk;

    EXPECT_GT(mclk.now_us(), 0U);
    EXPECT_GT(wclk.unix_time_s(), 1700000000ULL);

    vfs::vfs_instance<2U, 8U, 4U> vfs(&table_mtx, nullptr, &mclk);
    ASSERT_EQ(vfs.mount("/", lfs, vfs::mount_options{.volume_mutex = &vol_mtx}), core::error::ok);

    auto fh = vfs.open("/worker.bin",
                       fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(fh.has_value());

    scheduler::request_scheduler<decltype(vfs), 8U, 256U> sched(vfs, &sched_mtx, &mclk);
    posix_scheduler_worker<decltype(sched)> worker(sched, 50U);
    worker.start();

    std::atomic<bool> done{false};
    auto on_done = [](void* ctx, scheduler::request_id, scheduler::completion_result res) noexcept
    {
        if (res.err == core::error::ok && res.bytes_transferred == 16U)
        {
            static_cast<std::atomic<bool>*>(ctx)->store(true, std::memory_order_release);
        }
    };

    std::array<uint8_t, 16> payload{};
    payload.fill(0x5CU);
    auto rid =
        sched.submit_write(fh.value(), payload, scheduler::priority::high, 0U, on_done, &done);
    ASSERT_TRUE(rid.has_value());

    for (int i = 0; i < 500 && !done.load(std::memory_order_acquire); ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(done.load(std::memory_order_acquire));
    worker.stop();

    ASSERT_EQ(vfs.close(fh.value()), core::error::ok);
}

TEST(AdaptersCBridge, WrapsLegacyCBlockDriverIntoAtlas)
{
    std::array<uint8_t, 4U * 512U> mem{};
    c_block_vtable vt{};
    vt.ctx = mem.data();
    vt.sector_count = 4U;
    vt.sector_size = 512U;
    vt.read = [](void* ctx, uint64_t lba, uint32_t count, uint8_t* out) -> int32_t
    {
        std::memcpy(out, static_cast<const uint8_t*>(ctx) + (lba * 512U), count * 512U);
        return 0;
    };
    vt.write = [](void* ctx, uint64_t lba, uint32_t count, const uint8_t* data) -> int32_t
    {
        std::memcpy(static_cast<uint8_t*>(ctx) + (lba * 512U), data, count * 512U);
        return 0;
    };

    c_callback_block_device dev(vt);
    std::array<uint8_t, 512> wbuf{};
    std::array<uint8_t, 512> rbuf{};
    wbuf.fill(0x33U);
    ASSERT_EQ(dev.write_sectors(2U, 1U, wbuf), core::error::ok);
    ASSERT_EQ(dev.read_sectors(2U, 1U, rbuf), core::error::ok);
    EXPECT_EQ(rbuf, wbuf);
}

TEST(PlatformAdapters, NewlibSyscallBridgeRoundTrip)
{
    sim::static_ram_block_device<64U> disk;
    littlefs::littlefs_volume vol(disk);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    vfs::vfs_instance<2U, 8U, 4U> vfs;
    ASSERT_EQ(vfs.mount("/", vol), core::error::ok);

    const compat::vfs_bridge bridge = compat::make_vfs_bridge(vfs);
    compat::register_syscall_bridge(&bridge);

    int err = 0;
    EXPECT_EQ(compat::atlas_sys_mkdir("/sysdir", &err), 0);
    const int fd = compat::atlas_sys_open("/sysdir/a.txt", O_RDWR | O_CREAT, &err);
    ASSERT_GE(fd, 3);
    const char* msg = "Newlib syscall bridge!";
    EXPECT_EQ(compat::atlas_sys_write(fd, msg, std::strlen(msg), &err),
              static_cast<std::ptrdiff_t>(std::strlen(msg)));
    EXPECT_EQ(compat::atlas_sys_lseek(fd, 0, SEEK_SET, &err), 0);
    char buf[64]{};
    EXPECT_EQ(compat::atlas_sys_read(fd, buf, sizeof(buf), &err),
              static_cast<std::ptrdiff_t>(std::strlen(msg)));
    EXPECT_STREQ(buf, msg);

    compat::sys_stat_info st{};
    EXPECT_EQ(compat::atlas_sys_fstat(fd, &st, &err), 0);
    EXPECT_EQ(st.size, std::strlen(msg));
    EXPECT_EQ(compat::atlas_sys_close(fd, &err), 0);
    EXPECT_EQ(compat::atlas_sys_rename("/sysdir/a.txt", "/sysdir/b.txt", &err), 0);
    EXPECT_EQ(compat::atlas_sys_unlink("/sysdir/b.txt", &err), 0);
    EXPECT_EQ(compat::atlas_sys_rmdir("/sysdir", &err), 0);

    compat::register_syscall_bridge(nullptr);
}

TEST(PlatformAdapters, ZephyrVfsDriverRoundTrip)
{
    sim::static_ram_block_device<64U> disk;
    littlefs::littlefs_volume vol(disk);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    vfs::vfs_instance<2U, 8U, 4U> vfs;
    ASSERT_EQ(vfs.mount("/", vol), core::error::ok);

    zephyr_vfs_driver zdrv(compat::make_vfs_bridge(vfs));
    EXPECT_EQ(zdrv.z_mkdir("/zeph"), 0);
    vfs::file_handle h{};
    ASSERT_EQ(zdrv.z_open(h, "/zeph/log.bin", true, true, true, false), 0);
    const std::array<uint8_t, 5> w{'Z', 'E', 'P', 'H', '!'};
    EXPECT_EQ(zdrv.z_write(h, w.data(), w.size()), 5);
    EXPECT_EQ(zdrv.z_lseek(h, 0, fs::seek_origin::set), 0);
    std::array<uint8_t, 5> r{};
    EXPECT_EQ(zdrv.z_read(h, r.data(), r.size()), 5);
    EXPECT_EQ(r, w);
    EXPECT_EQ(zdrv.z_truncate(h, 2U), 0);
    EXPECT_EQ(zdrv.z_close(h), 0);

    fs::file_status st{};
    EXPECT_EQ(zdrv.z_stat("/zeph/log.bin", st), 0);
    EXPECT_EQ(st.size, 2U);
    EXPECT_EQ(zdrv.z_rename("/zeph/log.bin", "/zeph/done.bin"), 0);
    EXPECT_EQ(zdrv.z_unlink("/zeph/done.bin"), 0);
}

TEST(PlatformAdapters, ExternalFsBackendVtableMountsInAtlasVfs)
{
    struct mock_c_fs
    {
        bool mounted{false};
        std::array<uint8_t, 32> file_data{};
        std::size_t file_size{0U};
        std::size_t pos{0U};
    } c_fs{};

    external_fs_ops ops{};
    ops.fs_name = "mock_fatfs";
    ops.mount = [](void* c, bool) noexcept -> int
    {
        static_cast<mock_c_fs*>(c)->mounted = true;
        return 0;
    };
    ops.unmount = [](void* c) noexcept -> int
    {
        static_cast<mock_c_fs*>(c)->mounted = false;
        return 0;
    };
    ops.open = [](void* c, const char*, fs::open_flags, uint32_t* out_id) noexcept -> int
    {
        static_cast<mock_c_fs*>(c)->pos = 0U;
        *out_id = 1U;
        return 0;
    };
    ops.close = [](void*, uint32_t) noexcept -> int { return 0; };
    ops.write = [](void* c, uint32_t, const uint8_t* src, std::size_t len,
                   std::size_t* out_n) noexcept -> int
    {
        auto* f = static_cast<mock_c_fs*>(c);
        const std::size_t n = (len <= f->file_data.size()) ? len : f->file_data.size();
        std::memcpy(f->file_data.data(), src, n);
        f->file_size = n;
        *out_n = n;
        return 0;
    };
    ops.read = [](void* c, uint32_t, uint8_t* dst, std::size_t len,
                  std::size_t* out_n) noexcept -> int
    {
        auto* f = static_cast<mock_c_fs*>(c);
        const std::size_t n = (len <= f->file_size) ? len : f->file_size;
        std::memcpy(dst, f->file_data.data(), n);
        *out_n = n;
        return 0;
    };

    external_fs_backend ext_be(ops, &c_fs);
    vfs::vfs_instance<2U, 4U, 2U> vfs;
    ASSERT_EQ(vfs.mount("/ext", ext_be), core::error::ok);
    EXPECT_TRUE(c_fs.mounted);

    auto h = vfs.open("/ext/cfg.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    const std::array<uint8_t, 4> payload{1U, 2U, 3U, 4U};
    ASSERT_EQ(vfs.write(h.value(), payload).value(), 4U);
    std::array<uint8_t, 4> rb{};
    ASSERT_EQ(vfs.read(h.value(), rb).value(), 4U);
    EXPECT_EQ(rb, payload);
    ASSERT_EQ(vfs.close(h.value()), core::error::ok);
    ASSERT_EQ(vfs.unmount("/ext"), core::error::ok);
    EXPECT_FALSE(c_fs.mounted);
}

TEST(PlatformAdapters, NewlibBridgeLifecycleGenerationCheckAndQuiescence)
{
    struct sync_state
    {
        std::atomic<bool> in_open{false};
        std::atomic<bool> release_open{false};
        std::atomic<int> close_calls{0};
    } st{};

    compat::vfs_bridge bridge{};
    bridge.ctx = &st;
    bridge.open_fn = [](void* ctx, std::string_view,
                        fs::open_flags) noexcept -> core::result<vfs::file_handle>
    {
        auto* s = static_cast<sync_state*>(ctx);
        s->in_open.store(true, std::memory_order_release);
        while (!s->release_open.load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        return vfs::file_handle{1U, 1U};
    };
    bridge.close_fn = [](void* ctx, vfs::file_handle) noexcept -> core::error
    {
        static_cast<sync_state*>(ctx)->close_calls.fetch_add(1, std::memory_order_relaxed);
        return core::error::ok;
    };
    bridge.read_fn = [](void*, vfs::file_handle,
                        std::span<uint8_t>) noexcept -> core::result<std::size_t>
    { return std::size_t{0U}; };
    bridge.write_fn = [](void*, vfs::file_handle,
                         std::span<const uint8_t>) noexcept -> core::result<std::size_t>
    { return std::size_t{0U}; };
    bridge.seek_fn = [](void*, vfs::file_handle, int64_t,
                        fs::seek_origin) noexcept -> core::result<uint64_t>
    { return uint64_t{0U}; };
    bridge.stat_fn = [](void*, std::string_view) noexcept -> core::result<fs::file_status>
    { return fs::file_status{}; };
    bridge.unlink_fn = [](void*, std::string_view) noexcept -> core::error
    { return core::error::ok; };
    bridge.rename_fn = [](void*, std::string_view, std::string_view) noexcept -> core::error
    { return core::error::ok; };
    bridge.mkdir_fn = [](void*, std::string_view) noexcept -> core::error
    { return core::error::ok; };
    bridge.rmdir_fn = [](void*, std::string_view) noexcept -> core::error
    { return core::error::ok; };

    static posix_mutex sys_mtx;
    static posix_condvar sys_cv;
    std::array<uint8_t, 256U> arena{};
    compat::register_syscall_bridge(&bridge, arena.data(), arena.size(), &sys_mtx, &sys_cv);

    int open_fd = 0;
    int open_errno = 0;
    std::thread opener(
        [&]() { open_fd = compat::atlas_sys_open("/slow.bin", O_RDWR | O_CREAT, &open_errno); });

    while (!st.in_open.load(std::memory_order_acquire))
    {
        std::this_thread::yield();
    }
    EXPECT_GE(compat::syscall_in_flight_count(), 1U);

    // Start unregistering from a second thread; it MUST wait until opener finishes.
    std::atomic<bool> unreg_done{false};
    std::thread unreg(
        [&]()
        {
            compat::unregister_syscall_bridge();
            unreg_done.store(true, std::memory_order_release);
        });

    // Give unreg a moment to enter wait; it must NOT complete while open_fn is still blocked.
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_FALSE(unreg_done.load(std::memory_order_acquire));

    // Release open_fn; opener MUST observe generation mismatch, close the orphaned handle, and fail
    // with ENODEV.
    st.release_open.store(true, std::memory_order_release);
    opener.join();
    unreg.join();

    EXPECT_EQ(open_fd, -1);
    EXPECT_EQ(open_errno, ENODEV);
    EXPECT_EQ(st.close_calls.load(std::memory_order_relaxed), 1);
    EXPECT_EQ(compat::syscall_in_flight_count(), 0U);
}

} // namespace

} // namespace atlas::adapters
