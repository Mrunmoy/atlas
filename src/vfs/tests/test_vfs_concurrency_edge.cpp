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

    [[nodiscard]] core::error read_sectors(uint64_t lba,
                                           uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        const core::scoped_lock g(&m_mtx);
        return m_dev.read_sectors(lba, count, out);
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba,
                                            uint32_t count,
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

// 1. Case-insensitive and equivalent-path sharing conflicts (FAT/HFS+ case insensitivity + // normalization)
TEST(VfsEdgeCases, CaseInsensitiveAndEquivalentPathSharingConflicts)
{
    std::vector<uint8_t> fat_mem(16384U * 512U, 0U);
    sim::span_ram_block_device dev(fat_mem);
    fat::fat_volume fat_vol(dev);
    ASSERT_EQ(fat_vol.format(partition::destructive_authorization::authorize()), core::error::ok);

    vfs_instance<2U, 8U, 4U> vfs;
    ASSERT_EQ(vfs.mount("/sd", fat_vol), core::error::ok);

    auto h1 = vfs.open("/sd//DATA.TXT", fs::open_flags::write | fs::open_flags::create,
                       share_mode::none);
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

        std::thread writer([&]() {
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
    std::thread io_thread([&]() {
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

// 5. Multiple independent volumes sharing ONE physical device via partition_block_device + device lock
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
    auto worker = [&](const char* mp, uint8_t tag) {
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

// 6. Failed sync/close/device-removal during I/O propagates errors explicitly without leaking handles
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
    auto h = vfs.open("/seq.bin", fs::open_flags::read | fs::open_flags::write |
                                      fs::open_flags::create);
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
        [[nodiscard]] core::error read_sectors(uint64_t lba,
                                               uint32_t count,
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
        [[nodiscard]] core::error write_sectors(uint64_t lba,
                                                uint32_t count,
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

    auto h = vfs.open("/slow.bin", fs::open_flags::read | fs::open_flags::write |
                                       fs::open_flags::create);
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
    std::thread worker([&]() {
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
        auto h = vfs.open("/shared.txt",
                          fs::open_flags::read | fs::open_flags::create,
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
    std::thread b_checker([&]() {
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
        auto fa = vfs.open("/a.bin",
                           fs::open_flags::write | fs::open_flags::create |
                               fs::open_flags::truncate,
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

} // namespace

} // namespace atlas::vfs
