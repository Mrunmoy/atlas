// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/block/block_device.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/scheduler/request_scheduler.hpp"
#include "atlas/sim/fault_block_device.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace atlas::vfs
{

namespace
{

// Thread-safe locked block_device wrapper for testing multiple volumes sharing one physical device.
class locked_block_device final : public block::block_device
{
public:
    locked_block_device(block::block_device& dev, core::mutex_interface& mtx) noexcept
        : m_dev(dev)
        , m_mtx(mtx)
    {
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        const core::scoped_lock g(&m_mtx);
        return m_dev.info();
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        const core::scoped_lock g(&m_mtx);
        return m_dev.is_present();
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba, uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        const core::scoped_lock g(&m_mtx);
        return m_dev.read_sectors(lba, count, out);
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba, uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        const core::scoped_lock g(&m_mtx);
        return m_dev.write_sectors(lba, count, data);
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        const core::scoped_lock g(&m_mtx);
        return m_dev.sync();
    }

private:
    block::block_device& m_dev;
    core::mutex_interface& m_mtx;
};

// 1. Case-insensitive and equivalent-path sharing conflicts (FAT/HFS+ case insensitivity + //
// normalization)
TEST(VfsEdgeCases, CaseInsensitiveAndEquivalentPathSharingConflicts)
{
    std::vector<uint8_t> fat_mem(16384U * 512U, 0U);
    sim::span_ram_block_device dev(fat_mem);
    fat::fat_volume fat_vol(dev);
    ASSERT_EQ(fat_vol.format(partition::destructive_authorization::authorize()), core::error::ok);

    vfs_instance<2U, 8U, 4U> vfs;
    ASSERT_EQ(vfs.mount("/sd", fat_vol), core::error::ok);

    auto h1 =
        vfs.open("/sd//DATA.TXT", fs::open_flags::write | fs::open_flags::create, share_mode::none);
    ASSERT_TRUE(h1.has_value());

    // Equivalent lowercase path on case-insensitive FAT MUST hit sharing_violation
    EXPECT_EQ(vfs.open("/sd/data.txt", fs::open_flags::read, share_mode::read).err(),
              core::error::sharing_violation);
    EXPECT_EQ(vfs.unlink("/sd/Data.Txt"), core::error::busy);

    ASSERT_EQ(vfs.close(h1.value()), core::error::ok);
    ASSERT_EQ(vfs.unlink("/sd/data.txt"), core::error::ok);
}

// 2. Mount-slot and handle reuse (generational rejection of stale handles)
TEST(VfsEdgeCases, MountSlotAndHandleReuseRejectsStaleHandles)
{
    sim::static_ram_block_device<64U> disk;
    littlefs::littlefs_volume lfs(disk);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);

    vfs_instance<1U, 1U, 1U> vfs;
    ASSERT_EQ(vfs.mount("/m", lfs), core::error::ok);

    auto h1 = vfs.open("/m/a", fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h1.has_value());
    // Handle pool exhausted (MaxOpenFiles=1)
    EXPECT_EQ(vfs.open("/m/b", fs::open_flags::write | fs::open_flags::create).err(),
              core::error::handle_exhausted);
    ASSERT_EQ(vfs.close(h1.value()), core::error::ok);

    // Reuse slot 0 with a new file; old handle h1 has stale generation and MUST fail!
    auto h2 = vfs.open("/m/b", fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h2.has_value());
    EXPECT_EQ(h2.value().slot, h1.value().slot);
    EXPECT_NE(h2.value().generation, h1.value().generation);
    std::array<uint8_t, 4> buf{1U, 2U, 3U, 4U};
    EXPECT_EQ(vfs.write(h1.value(), buf).err(), core::error::invalid_argument);
    EXPECT_EQ(vfs.close(h1.value()), core::error::invalid_argument);
    ASSERT_EQ(vfs.close(h2.value()), core::error::ok);

    // Mount-slot reuse after unmount
    ASSERT_EQ(vfs.unmount("/m", false), core::error::ok);
    ASSERT_EQ(vfs.mount("/m2", lfs), core::error::ok);
    ASSERT_EQ(vfs.unmount("/m2", false), core::error::ok);
}

// 3. Concurrent read/write racing with close() on the same handle
TEST(VfsEdgeCases, ConcurrentIoAndCloseIsRaceFree)
{
    sim::static_ram_block_device<64U> disk;
    littlefs::littlefs_volume lfs(disk);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);

    adapters::posix_mutex table_mtx;
    adapters::posix_mutex vol_mtx;
    vfs_instance<2U, 8U, 4U> vfs(&table_mtx);
    ASSERT_EQ(vfs.mount("/", lfs, mount_options{.volume_mutex = &vol_mtx}), core::error::ok);

    for (int round = 0; round < 20; ++round)
    {
        auto h = vfs.open("/race.bin", fs::open_flags::read | fs::open_flags::write |
                                           fs::open_flags::create | fs::open_flags::truncate);
        ASSERT_TRUE(h.has_value());
        const file_handle fh = h.value();

        std::thread writer(
            [&]()
            {
                std::array<uint8_t, 32> payload{};
                payload.fill(0x42U);
                for (int i = 0; i < 10; ++i)
                {
                    auto r = vfs.write(fh, payload);
                    if (!r.has_value())
                    {
                        EXPECT_TRUE(r.err() == core::error::invalid_argument ||
                                    r.err() == core::error::not_mounted);
                        break;
                    }
                }
            });
        std::thread closer([&]() { (void)vfs.close(fh); });
        writer.join();
        closer.join();
    }
    EXPECT_EQ(vfs.active_open_files(), 0U);
}

// 4. Forced unmount during outstanding concurrent I/O
TEST(VfsEdgeCases, ForcedUnmountDuringOutstandingIoCompletesSafely)
{
    sim::static_ram_block_device<64U> disk;
    littlefs::littlefs_volume lfs(disk);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);

    adapters::posix_mutex table_mtx;
    adapters::posix_mutex vol_mtx;
    vfs_instance<2U, 8U, 4U> vfs(&table_mtx);
    ASSERT_EQ(vfs.mount("/vol", lfs, mount_options{.volume_mutex = &vol_mtx}), core::error::ok);

    auto h = vfs.open("/vol/stream.bin", fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    std::atomic<bool> started{false};
    std::thread io_thread(
        [&]()
        {
            started.store(true, std::memory_order_release);
            std::array<uint8_t, 16> data{};
            data.fill(0xABU);
            for (int i = 0; i < 50; ++i)
            {
                auto r = vfs.write(h.value(), data);
                if (!r.has_value())
                {
                    break;
                }
            }
        });

    while (!started.load(std::memory_order_acquire))
    {
    }
    ASSERT_EQ(vfs.unmount("/vol", true), core::error::ok);
    io_thread.join();
    EXPECT_EQ(vfs.active_open_files(), 0U);
}

// 5. Multiple independent volumes sharing ONE physical device via partition_block_device + device
// lock
TEST(VfsEdgeCases, MultipleVolumesSharingOnePhysicalDevice)
{
    sim::static_ram_block_device<256U> raw_phys;
    adapters::posix_mutex phys_mtx;
    locked_block_device phys(raw_phys, phys_mtx);

    block::partition_block_device part_a(phys, 0U, 128U);
    block::partition_block_device part_b(phys, 128U, 128U);

    littlefs::littlefs_volume vol_a(part_a);
    littlefs::littlefs_volume vol_b(part_b);
    ASSERT_EQ(vol_a.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol_b.format(partition::destructive_authorization::authorize()), core::error::ok);

    adapters::posix_mutex table_mtx;
    adapters::posix_mutex mtx_a;
    adapters::posix_mutex mtx_b;
    vfs_instance<4U, 16U, 4U> vfs(&table_mtx);
    ASSERT_EQ(vfs.mount("/p1", vol_a, mount_options{.volume_mutex = &mtx_a}), core::error::ok);
    ASSERT_EQ(vfs.mount("/p2", vol_b, mount_options{.volume_mutex = &mtx_b}), core::error::ok);

    std::atomic<int> errs{0};
    auto worker = [&](const char* mp, uint8_t tag)
    {
        for (int i = 0; i < 15; ++i)
        {
            const std::string p = std::string(mp) + "/f" + std::to_string(i);
            auto h = vfs.open(p, fs::open_flags::write | fs::open_flags::create |
                                     fs::open_flags::truncate);
            if (!h.has_value())
            {
                errs.fetch_add(1);
                continue;
            }
            std::array<uint8_t, 32> buf{};
            buf.fill(tag);
            if (!vfs.write(h.value(), buf).has_value() || vfs.close(h.value()) != core::error::ok)
            {
                errs.fetch_add(1);
            }
        }
    };

    std::thread ta(worker, "/p1", 0x11U);
    std::thread tb(worker, "/p2", 0x22U);
    ta.join();
    tb.join();
    EXPECT_EQ(errs.load(), 0);
}

// 6. Failed sync/close/device-removal during I/O propagates errors explicitly without leaking
// handles
TEST(VfsEdgeCases, FailedSyncAndDeviceRemovalDuringIoNoHandleLeak)
{
    sim::static_ram_block_device<64U> backing;
    sim::fault_block_device<64U> fault(backing);
    littlefs::littlefs_volume lfs(fault);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);

    vfs_instance<2U, 4U, 2U> vfs;
    ASSERT_EQ(vfs.mount("/d", lfs), core::error::ok);

    auto h = vfs.open("/d/file.bin", fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    std::array<uint8_t, 16> data{};
    data.fill(0x55U);
    ASSERT_TRUE(vfs.write(h.value(), data).has_value());

    // Inject device removal before sync & close
    fault.set_removed(true);
    EXPECT_NE(vfs.sync(h.value()), core::error::ok);
    (void)vfs.close(h.value());
    // Handle slot MUST be released even though backend close failed!
    EXPECT_EQ(vfs.active_open_files(), 0U);
}

// 7. FIFO request ordering on the same file handle in request_scheduler
TEST(VfsEdgeCases, RequestSchedulerPreservesFifoOrderingOnSameHandle)
{
    sim::static_ram_block_device<64U> disk;
    littlefs::littlefs_volume lfs(disk);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);

    vfs_instance<2U, 8U, 4U> vfs;
    ASSERT_EQ(vfs.mount("/", lfs), core::error::ok);
    auto h =
        vfs.open("/seq.bin", fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    scheduler::request_scheduler<decltype(vfs), 8U, 64U> sched(vfs);
    const std::array<uint8_t, 2> a{'A', '1'};
    const std::array<uint8_t, 2> b{'B', '2'};
    const std::array<uint8_t, 2> c{'C', '3'};
    const auto r1 = sched.submit_write(h.value(), a, scheduler::priority::normal).value();
    const auto r2 = sched.submit_write(h.value(), b, scheduler::priority::normal).value();
    const auto r3 = sched.submit_write(h.value(), c, scheduler::priority::normal).value();

    while (sched.step_one())
    {
    }
    EXPECT_EQ(sched.poll(r1).value().err, core::error::ok);
    EXPECT_EQ(sched.poll(r2).value().err, core::error::ok);
    EXPECT_EQ(sched.poll(r3).value().err, core::error::ok);

    ASSERT_TRUE(vfs.seek(h.value(), 0, fs::seek_origin::set).has_value());
    std::array<uint8_t, 6> out{};
    auto rn = vfs.read(h.value(), out);
    ASSERT_TRUE(rn.has_value());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(out.data()), rn.value()), "A1B2C3");
    ASSERT_EQ(vfs.close(h.value()), core::error::ok);
}

// 8. In-flight cancellation returns busy and enforces caller-buffer quiescence
TEST(VfsEdgeCases, InFlightCancellationAndCallerBufferQuiescence)
{
    struct gated_block_device final : public block::block_device
    {
        block::block_device& inner;
        std::atomic<bool> gate_reads{false};
        std::atomic<bool> in_read{false};
        std::atomic<bool> release_read{false};

        explicit gated_block_device(block::block_device& d) noexcept
            : inner(d)
        {
        }
        [[nodiscard]] block::block_device_info info() const noexcept override
        {
            return inner.info();
        }
        [[nodiscard]] bool is_present() const noexcept override
        {
            return inner.is_present();
        }
        [[nodiscard]] core::error read_sectors(uint64_t lba, uint32_t count,
                                               std::span<uint8_t> dst) noexcept override
        {
            if (gate_reads.load(std::memory_order_acquire))
            {
                in_read.store(true, std::memory_order_release);
                while (!release_read.load(std::memory_order_acquire))
                {
                    std::this_thread::yield();
                }
            }
            return inner.read_sectors(lba, count, dst);
        }
        [[nodiscard]] core::error write_sectors(uint64_t lba, uint32_t count,
                                                std::span<const uint8_t> src) noexcept override
        {
            return inner.write_sectors(lba, count, src);
        }
        [[nodiscard]] core::error sync() noexcept override
        {
            return inner.sync();
        }
    };

    sim::static_ram_block_device<64U> disk;
    gated_block_device gated(disk);
    littlefs::littlefs_volume lfs(gated);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);

    adapters::posix_mutex tbl_mtx;
    adapters::posix_mutex vol_mtx;
    adapters::posix_mutex sched_mtx;
    vfs_instance<2U, 8U, 4U> vfs(&tbl_mtx);
    ASSERT_EQ(vfs.mount("/", lfs, mount_options{.volume_mutex = &vol_mtx}), core::error::ok);

    auto h = vfs.open("/slow.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    std::array<uint8_t, 1024> payload{};
    for (std::size_t i = 0; i < payload.size(); ++i)
    {
        payload[i] = static_cast<uint8_t>((i * 37U + 11U) & 0xFFU);
    }
    ASSERT_TRUE(vfs.write(h.value(), payload).has_value());
    ASSERT_EQ(vfs.sync(h.value()), core::error::ok);
    ASSERT_EQ(vfs.close(h.value()), core::error::ok);

    // Reopen fresh so LittleFS must fetch file blocks from the block device
    auto rh = vfs.open("/slow.bin", fs::open_flags::read);
    ASSERT_TRUE(rh.has_value());

    // Arm read gate so the worker deterministically pauses inside the backend read
    gated.gate_reads.store(true, std::memory_order_release);

    scheduler::request_scheduler<decltype(vfs), 8U, 64U> sched(vfs, &sched_mtx);
    std::array<uint8_t, 1024> read_buf{};
    auto rid = sched.submit_read(rh.value(), read_buf);
    ASSERT_TRUE(rid.has_value());

    std::atomic<bool> worker_done{false};
    std::thread worker(
        [&]()
        {
            (void)sched.step_one();
            worker_done.store(true, std::memory_order_release);
        });

    // Wait until worker is genuinely in-flight inside the block read (bounded by worker_done)
    while (!gated.in_read.load(std::memory_order_acquire) &&
           !worker_done.load(std::memory_order_acquire))
    {
        std::this_thread::yield();
    }

    ASSERT_TRUE(gated.in_read.load(std::memory_order_acquire));
    auto p = sched.poll(rid.value(), false);
    ASSERT_TRUE(p.has_value());
    EXPECT_EQ(p.value().state, scheduler::request_state::in_flight);
    // Cancelling while in-flight MUST return busy so caller knows not to free read_buf yet
    EXPECT_EQ(sched.cancel(rid.value()), core::error::busy);

    // Release block read and quiesce before destroying read_buf
    gated.release_read.store(true, std::memory_order_release);
    worker.join();

    auto final_res = sched.poll(rid.value(), true);
    ASSERT_TRUE(final_res.has_value());
    EXPECT_EQ(final_res.value().state, scheduler::request_state::completed);
    EXPECT_EQ(final_res.value().err, core::error::ok);
    EXPECT_EQ(final_res.value().bytes_transferred, payload.size());
    EXPECT_EQ(read_buf, payload);

    gated.gate_reads.store(false, std::memory_order_release);
    ASSERT_EQ(vfs.close(rh.value()), core::error::ok);
}

// 9. Handle and scheduler request exhaustion and full recovery
TEST(VfsEdgeCases, HandleAndRequestExhaustionRecovery)
{
    sim::static_ram_block_device<64U> disk;
    littlefs::littlefs_volume lfs(disk);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);

    vfs_instance<2U, 4U, 4U> vfs;
    ASSERT_EQ(vfs.mount("/", lfs), core::error::ok);

    std::array<file_handle, 4> handles{};
    for (std::size_t i = 0; i < 4; ++i)
    {
        auto h = vfs.open("/shared.txt", fs::open_flags::read | fs::open_flags::create,
                          share_mode::read_write);
        ASSERT_TRUE(h.has_value());
        handles[i] = h.value();
    }
    // 5th open must fail cleanly with handle_exhausted
    auto overflow_h = vfs.open("/shared.txt", fs::open_flags::read, share_mode::read_write);
    ASSERT_FALSE(overflow_h.has_value());
    EXPECT_EQ(overflow_h.err(), core::error::handle_exhausted);

    // Exhaust scheduler queue (capacity = 3)
    scheduler::request_scheduler<decltype(vfs), 3U, 32U> sched(vfs);
    std::array<uint8_t, 4> buf{};
    std::array<scheduler::request_id, 3> rids{};
    for (std::size_t i = 0; i < 3; ++i)
    {
        auto r = sched.submit_read(handles[0], buf);
        ASSERT_TRUE(r.has_value());
        rids[i] = r.value();
    }
    auto overflow_r = sched.submit_read(handles[0], buf);
    ASSERT_FALSE(overflow_r.has_value());
    EXPECT_EQ(overflow_r.err(), core::error::queue_full);

    // Drain and recover
    while (sched.step_one())
    {
    }
    for (auto rid : rids)
    {
        ASSERT_TRUE(sched.poll(rid, true).has_value());
    }
    EXPECT_TRUE(sched.submit_sync(handles[0]).has_value());
    while (sched.step_one())
    {
    }

    for (auto h : handles)
    {
        ASSERT_EQ(vfs.close(h), core::error::ok);
    }
    EXPECT_EQ(vfs.active_open_files(), 0U);
    auto recovered = vfs.open("/shared.txt", fs::open_flags::read);
    ASSERT_TRUE(recovered.has_value());
    ASSERT_EQ(vfs.close(recovered.value()), core::error::ok);
}

TEST(VfsEdgeCases, ConcurrentCloseAndHandleReuseNeverCorruptsNewFile)
{
    sim::static_ram_block_device<128U> disk;
    littlefs::littlefs_volume lfs(disk);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);

    adapters::posix_mutex tbl_mtx;
    adapters::posix_mutex vol_mtx;
    vfs_instance<2U, 8U, 4U> vfs(&tbl_mtx);
    ASSERT_EQ(vfs.mount("/", lfs, mount_options{.volume_mutex = &vol_mtx}), core::error::ok);

    // Seed /b.bin with all 'B' bytes; any stale write from /a.bin hitting a reused backend
    // handle would overwrite /b.bin with 'A' bytes!
    std::array<uint8_t, 256> b_pattern{};
    b_pattern.fill('B');
    {
        auto fb = vfs.open("/b.bin", fs::open_flags::write | fs::open_flags::create |
                                         fs::open_flags::truncate);
        ASSERT_TRUE(fb.has_value());
        ASSERT_TRUE(vfs.write(fb.value(), b_pattern).has_value());
        ASSERT_EQ(vfs.close(fb.value()), core::error::ok);
    }

    std::atomic<bool> stop{false};
    std::atomic<int> b_corruptions{0};
    std::array<uint8_t, 256> a_pattern{};
    a_pattern.fill('A');

    // Thread C aggressively opens/reads/closes /b.bin to trigger backend handle slot reuse
    std::thread b_checker(
        [&]()
        {
            std::array<uint8_t, 256> rbuf{};
            while (!stop.load(std::memory_order_acquire))
            {
                auto fb = vfs.open("/b.bin", fs::open_flags::read, share_mode::read_write);
                if (!fb.has_value())
                {
                    continue;
                }
                auto nr = vfs.read(fb.value(), rbuf);
                (void)vfs.close(fb.value());
                if (nr.has_value() && nr.value() == b_pattern.size())
                {
                    for (uint8_t byte : rbuf)
                    {
                        if (byte != 'B')
                        {
                            b_corruptions.fetch_add(1, std::memory_order_relaxed);
                            break;
                        }
                    }
                }
            }
        });

    // Race concurrent write(h_a) against close(h_a) for 150 rounds while Thread C reuses handles
    for (int round = 0; round < 150; ++round)
    {
        auto fa = vfs.open(
            "/a.bin", fs::open_flags::write | fs::open_flags::create | fs::open_flags::truncate,
            share_mode::read_write);
        ASSERT_TRUE(fa.has_value());
        const file_handle h = fa.value();

        std::thread writer([&]() { (void)vfs.write(h, a_pattern); });
        std::thread closer([&]() { (void)vfs.close(h); });
        writer.join();
        closer.join();
    }

    stop.store(true, std::memory_order_release);
    b_checker.join();

    EXPECT_EQ(b_corruptions.load(), 0);
    EXPECT_EQ(vfs.active_open_files(), 0U);
}

TEST(VfsEdgeCases, RequestSchedulerEnforcesMixedPriorityDependenciesAndPriorityInheritance)
{
    sim::static_ram_block_device<128U> disk;
    littlefs::littlefs_volume lfs(disk);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);

    adapters::posix_mutex tbl_mtx;
    adapters::posix_mutex vol_mtx;
    adapters::posix_mutex sched_mtx;
    adapters::posix_condvar quiesce_cv;
    vfs_instance<2U, 8U, 4U> vfs(&tbl_mtx, nullptr, nullptr, &quiesce_cv);
    ASSERT_EQ(vfs.mount("/", lfs, mount_options{.volume_mutex = &vol_mtx}), core::error::ok);

    auto h1 = vfs.open("/dep.bin", fs::open_flags::read | fs::open_flags::write |
                                       fs::open_flags::create | fs::open_flags::truncate);
    auto h2 = vfs.open("/other.bin", fs::open_flags::read | fs::open_flags::write |
                                         fs::open_flags::create | fs::open_flags::truncate);
    ASSERT_TRUE(h1.has_value());
    ASSERT_TRUE(h2.has_value());

    scheduler::request_scheduler<decltype(vfs), 16U, 64U> sched(vfs, &sched_mtx);

    std::vector<int> exec_order;
    auto record_cb = [](void* ctx, scheduler::request_id, scheduler::completion_result) noexcept
    {
        // Not used directly; per-tag callback wrapper below records exact completion order.
        (void)ctx;
    };
    (void)record_cb;

    struct tag_ctx
    {
        std::vector<int>* log;
        int tag;
    };
    auto tag_cb = [](void* v, scheduler::request_id, scheduler::completion_result) noexcept
    {
        auto* c = static_cast<tag_ctx*>(v);
        c->log->push_back(c->tag);
    };

    tag_ctx c_w1{&exec_order, 1};
    tag_ctx c_other{&exec_order, 99};
    tag_ctx c_w2{&exec_order, 2};
    tag_ctx c_sync{&exec_order, 3};

    const std::array<uint8_t, 5> first = {'F', 'I', 'R', 'S', 'T'};
    const std::array<uint8_t, 6> second = {'S', 'E', 'C', 'O', 'N', 'D'};
    const std::array<uint8_t, 3> other = {'O', 'T', 'H'};

    // Submit: background write1(h1), normal write(h2), critical write2(h1), critical sync(h1)
    auto r1 =
        sched.submit_write(h1.value(), first, scheduler::priority::background, 0U, tag_cb, &c_w1);
    auto ro =
        sched.submit_write(h2.value(), other, scheduler::priority::normal, 0U, tag_cb, &c_other);
    auto r2 =
        sched.submit_write(h1.value(), second, scheduler::priority::critical, 0U, tag_cb, &c_w2);
    auto rs = sched.submit_sync(h1.value(), scheduler::priority::critical, 0U, tag_cb, &c_sync);
    ASSERT_TRUE(r1.has_value() && ro.has_value() && r2.has_value() && rs.has_value());

    while (sched.step_one())
    {
    }
    ASSERT_TRUE(sched.poll(r1.value(), true).has_value());
    ASSERT_TRUE(sched.poll(ro.value(), true).has_value());
    ASSERT_TRUE(sched.poll(r2.value(), true).has_value());
    ASSERT_TRUE(sched.poll(rs.value(), true).has_value());

    // Priority inheritance + dependency ordering:
    // w1 (background) inherited critical priority from w2/sync -> ran BEFORE unrelated normal h2!
    // Exact execution order must be: [1 (w1), 2 (w2), 3 (sync), 99 (other)]
    ASSERT_EQ(exec_order.size(), 4U);
    EXPECT_EQ(exec_order[0], 1);
    EXPECT_EQ(exec_order[1], 2);
    EXPECT_EQ(exec_order[2], 3);
    EXPECT_EQ(exec_order[3], 99);

    // Verify exact on-disk file content is "FIRSTSECOND" (never reordered to "SECONDFIRST")
    ASSERT_TRUE(vfs.seek(h1.value(), 0, fs::seek_origin::set).has_value());
    std::array<uint8_t, 11> verify{};
    auto nr = vfs.read(h1.value(), verify);
    ASSERT_TRUE(nr.has_value());
    EXPECT_EQ(nr.value(), 11U);
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(verify.data()), verify.size()),
              "FIRSTSECOND");

    // Verify cancellation of an older queued op immediately unblocks a newer dependent op
    const std::array<uint8_t, 1> x = {'X'};
    const std::array<uint8_t, 1> y = {'Y'};
    auto rc1 = sched.submit_write(h2.value(), x, scheduler::priority::background);
    auto rc2 = sched.submit_write(h2.value(), y, scheduler::priority::high);
    ASSERT_TRUE(rc1.has_value() && rc2.has_value());
    ASSERT_EQ(sched.cancel(rc1.value()), core::error::ok);
    EXPECT_TRUE(sched.step_one());
    auto p2 = sched.poll(rc2.value(), true);
    ASSERT_TRUE(p2.has_value());
    EXPECT_EQ(p2.value().state, scheduler::request_state::completed);
    ASSERT_TRUE(sched.poll(rc1.value(), true).has_value());

    // Multi-worker same-handle ordering: 2 concurrent workers draining 8 writes produce "01234567"
    auto h3 = vfs.open("/mw.bin", fs::open_flags::read | fs::open_flags::write |
                                      fs::open_flags::create | fs::open_flags::truncate);
    ASSERT_TRUE(h3.has_value());
    std::array<uint8_t, 8> digits = {'0', '1', '2', '3', '4', '5', '6', '7'};
    std::array<scheduler::request_id, 8> ids{};
    for (std::size_t i = 0; i < 8U; ++i)
    {
        // Alternate priorities to aggressively test dependency blocking across 2 worker threads
        const auto prio =
            (i % 2U == 0U) ? scheduler::priority::background : scheduler::priority::critical;
        auto rid = sched.submit_write(h3.value(), std::span<const uint8_t>(&digits[i], 1U), prio);
        ASSERT_TRUE(rid.has_value());
        ids[i] = rid.value();
    }
    std::thread w_a(
        [&]()
        {
            while (sched.pending_count() > 0U)
            {
                (void)sched.step_one();
                std::this_thread::yield();
            }
        });
    std::thread w_b(
        [&]()
        {
            while (sched.pending_count() > 0U)
            {
                (void)sched.step_one();
                std::this_thread::yield();
            }
        });
    w_a.join();
    w_b.join();
    for (auto id : ids)
    {
        auto res = sched.poll(id, true);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res.value().state, scheduler::request_state::completed);
    }
    ASSERT_TRUE(vfs.seek(h3.value(), 0, fs::seek_origin::set).has_value());
    std::array<uint8_t, 8> mw_out{};
    auto mn = vfs.read(h3.value(), mw_out);
    ASSERT_TRUE(mn.has_value());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(mw_out.data()), mn.value()),
              "01234567");

    EXPECT_EQ(vfs.close(h1.value()), core::error::ok);
    EXPECT_EQ(vfs.close(h2.value()), core::error::ok);
    EXPECT_EQ(vfs.close(h3.value()), core::error::ok);
}

} // namespace

} // namespace atlas::vfs
