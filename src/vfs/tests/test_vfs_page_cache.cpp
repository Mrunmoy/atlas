// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/fault_block_device.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/page_cache.hpp"
#include "atlas/vfs/stream_writer.hpp"
#include "atlas/vfs/vfs.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>

namespace atlas::vfs
{

namespace
{

TEST(VfsPageCache, BackendCapabilityNegotiationOptsOutLittleFsAndOptsInHfsPlus)
{
    sim::static_ram_block_device<64U> lfs_disk;
    littlefs::littlefs_volume lfs(lfs_disk);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);
    EXPECT_FALSE(lfs.capabilities().supports_stable_file_id);

    sim::static_ram_block_device<2048U> hfs_disk;
    hfsplus::hfsplus_arena arena{};
    hfsplus::hfsplus_backend hfs(hfs_disk, arena, false);
    ASSERT_EQ(hfs.format(partition::destructive_authorization::authorize()), core::error::ok);
    EXPECT_TRUE(hfs.capabilities().supports_stable_file_id);

    vfs_page_cache<8U, 512U> lfs_cache(cache_policy::write_back);
    vfs_page_cache<8U, 512U> hfs_cache(cache_policy::write_back);

    vfs_instance<2U, 8U, 4U> vfs;
    ASSERT_EQ(vfs.mount("/lfs", lfs, mount_options{.page_cache = &lfs_cache}), core::error::ok);
    ASSERT_EQ(vfs.mount("/hfs", hfs, mount_options{.page_cache = &hfs_cache}), core::error::ok);

    // LittleFS opts out cleanly: direct path works, page cache stays untouched (0 stats).
    {
        auto h = vfs.open("/lfs/direct.bin",
                          fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        const std::array<uint8_t, 16> data{1, 2, 3, 4, 5, 6, 7, 8};
        ASSERT_EQ(vfs.write(h.value(), data).value(), 16U);
        ASSERT_EQ(vfs.close(h.value()), core::error::ok);
        const auto st = lfs_cache.stats();
        EXPECT_EQ(st.write_hits + st.write_misses + st.read_hits + st.read_misses, 0U);
    }

    // HFS+ opts in via persistent CNID: buffered writes & cached reads hit page cache!
    {
        auto h = vfs.open("/hfs/cached.bin",
                          fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        std::array<uint8_t, 512> page{};
        page.fill(0xA5U);
        ASSERT_EQ(vfs.write(h.value(), page).value(), 512U);
        EXPECT_EQ(hfs_cache.stats().dirty_pages, 1U);

        ASSERT_EQ(vfs.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
        std::array<uint8_t, 512> rb{};
        ASSERT_EQ(vfs.read(h.value(), rb).value(), 512U);
        EXPECT_EQ(rb, page);
        EXPECT_GE(hfs_cache.stats().read_hits, 1U);

        ASSERT_EQ(vfs.sync(h.value()), core::error::ok);
        EXPECT_EQ(hfs_cache.stats().dirty_pages, 0U);
        EXPECT_GE(hfs_cache.stats().writebacks, 1U);
        ASSERT_EQ(vfs.close(h.value()), core::error::ok);
    }

    ASSERT_EQ(vfs.unmount("/lfs"), core::error::ok);
    ASSERT_EQ(vfs.unmount("/hfs"), core::error::ok);
}

TEST(VfsPageCache, ConcurrentModificationDuringWritebackNeverMarksNewDirtyDataClean)
{
    vfs_page_cache<4U, 256U> cache(cache_policy::write_back);
    const page_key k{.mount_gen = 1U, .file_id = 42U, .page_index = 0U};

    std::array<uint8_t, 256U> v1{};
    v1.fill(0x11U);
    ASSERT_EQ(cache.write_page(k, 0U, v1, true, true, 256U), core::error::ok);
    EXPECT_EQ(cache.stats().dirty_pages, 1U);

    // Begin writeback of v1 (takes snapshot + version 1, transitions slot to flushing).
    std::array<uint8_t, 256U> snap_buf{};
    const dirty_page_snapshot snap = cache.begin_flush_next_dirty(1U, true, 42U, snap_buf);
    ASSERT_TRUE(snap.found);
    EXPECT_EQ(snap_buf[0], 0x11U);

    // Concurrent writer mutates the same page to v2 WHILE v1 writeback is still in flight!
    std::array<uint8_t, 256U> v2{};
    v2.fill(0x22U);
    ASSERT_EQ(cache.write_page(k, 0U, v2, true, false, 256U), core::error::ok);

    // Stale/wrong slot_gen MUST be ignored (ABA immunity).
    cache.complete_flush_page(snap.slot_index, snap.slot_gen + 999U, snap.version,
                              core::error::io_error);
    EXPECT_FALSE(cache.has_errors(1U));

    // Older v1 writeback now finishes successfully -> transitions flushing -> dirty (NOT clean)!
    cache.complete_flush_page(snap.slot_index, snap.slot_gen, snap.version, core::error::ok);
    EXPECT_EQ(cache.stats().dirty_pages, 1U);

    // Second flush MUST observe v2 and transition cleanly to 0 dirty pages.
    std::array<uint8_t, 256U> snap_buf2{};
    const dirty_page_snapshot snap2 = cache.begin_flush_next_dirty(1U, true, 42U, snap_buf2);
    ASSERT_TRUE(snap2.found);
    EXPECT_EQ(snap_buf2[0], 0x22U);
    cache.complete_flush_page(snap2.slot_index, snap2.slot_gen, snap2.version, core::error::ok);
    EXPECT_EQ(cache.stats().dirty_pages, 0U);
}

TEST(VfsPageCache, PoliciesBackpressureAliasCoherenceTruncateAndFailureRecovery)
{
    sim::static_ram_block_device<2048U> raw_disk;
    sim::fault_block_device<> disk(raw_disk);
    hfsplus::hfsplus_arena arena{};
    hfsplus::hfsplus_backend hfs(disk, arena, false);
    ASSERT_EQ(hfs.format(partition::destructive_authorization::authorize()), core::error::ok);

    adapters::posix_mutex table_mtx;
    adapters::posix_mutex vol_mtx;
    adapters::posix_mutex cache_mtx;
    adapters::posix_condvar cache_cv;

    vfs_page_cache<2U, 512U> cache(cache_policy::write_back, cache_backpressure::reject_when_full,
                                   &cache_mtx, &cache_cv);
    vfs_instance<2U, 8U, 4U> vfs(&table_mtx);
    ASSERT_EQ(vfs.mount("/vol", hfs,
                        mount_options{.volume_mutex = &vol_mtx, .page_cache = &cache}),
              core::error::ok);

    // 1. Backpressure: 2-page cache accepts 2 dirty pages, rejects 3rd with cache_full.
    auto h1 = vfs.open("/vol/Report.txt",
                       fs::open_flags::read | fs::open_flags::write | fs::open_flags::create,
                       share_mode::read_write);
    ASSERT_TRUE(h1.has_value());
    std::array<uint8_t, 512U> p0{};
    std::array<uint8_t, 512U> p1{};
    std::array<uint8_t, 512U> p2{};
    p0.fill(0xAAU);
    p1.fill(0xBBU);
    p2.fill(0xCCU);
    ASSERT_EQ(vfs.write(h1.value(), p0).value(), 512U);
    ASSERT_EQ(vfs.write(h1.value(), p1).value(), 512U);
    auto over = vfs.write(h1.value(), p2);
    ASSERT_FALSE(over.has_value());
    EXPECT_EQ(over.err(), core::error::cache_full);
    EXPECT_GE(cache.stats().backpressure_rejects, 1U);

    // 2. Alias coherence: open case-insensitive alias `/report.txt` and read buffered dirty data!
    auto h2 = vfs.open("/vol/report.txt", fs::open_flags::read, share_mode::read_write);
    ASSERT_TRUE(h2.has_value());
    std::array<uint8_t, 512U> alias_rb{};
    ASSERT_EQ(vfs.read(h2.value(), alias_rb).value(), 512U);
    EXPECT_EQ(alias_rb, p0);
    ASSERT_EQ(vfs.close(h2.value()), core::error::ok);

    // 3. Switch backpressure to flush_when_full -> 3rd page succeeds via automatic writeback!
    cache.set_backpressure(cache_backpressure::flush_when_full);
    ASSERT_EQ(vfs.write(h1.value(), p2).value(), 512U);
    ASSERT_EQ(vfs.sync(h1.value()), core::error::ok);
    EXPECT_EQ(cache.stats().dirty_pages, 0U);

    // 4. Truncate shrinks cached pages and persists accurately.
    ASSERT_EQ(vfs.truncate(h1.value(), 600U), core::error::ok);
    ASSERT_EQ(vfs.seek(h1.value(), 0, fs::seek_origin::end).value(), 600U);

    // 5. Write-through & read-only policies keep cache coherent.
    cache.set_policy(cache_policy::write_through);
    ASSERT_EQ(vfs.seek(h1.value(), 0, fs::seek_origin::set).value(), 0U);
    std::array<uint8_t, 64U> wt{};
    wt.fill(0x55U);
    ASSERT_EQ(vfs.write(h1.value(), wt).value(), 64U);
    EXPECT_EQ(cache.stats().dirty_pages, 0U);

    // 6. Writeback failure marks indeterminate_write (never silently drops dirty data!).
    cache.set_policy(cache_policy::write_back);
    ASSERT_EQ(vfs.seek(h1.value(), 0, fs::seek_origin::set).value(), 0U);
    std::array<uint8_t, 512U> dirty_fail{};
    dirty_fail.fill(0xEEU);
    ASSERT_EQ(vfs.write(h1.value(), dirty_fail).value(), 512U);
    disk.config().fail_next_writes = 1U;
    const core::error serr = vfs.sync(h1.value());
    EXPECT_EQ(serr, core::error::indeterminate_write);
    EXPECT_GE(cache.stats().writeback_errors, 1U);

    // Forced unmount clears indeterminate state cleanly.
    ASSERT_EQ(vfs.unmount("/vol", true), core::error::ok);
}

TEST(VfsStreamWriter, BoundedZeroCopyLeasesBackpressureCancellationAndDurability)
{
    sim::static_ram_block_device<2048U> disk;
    hfsplus::hfsplus_arena arena{};
    hfsplus::hfsplus_backend hfs(disk, arena, false);
    ASSERT_EQ(hfs.format(partition::destructive_authorization::authorize()), core::error::ok);

    adapters::posix_mutex table_mtx;
    adapters::posix_mutex vol_mtx;
    adapters::posix_mutex cache_mtx;
    adapters::posix_mutex stream_mtx;
    vfs_page_cache<8U, 512U> cache(cache_policy::sequential_streaming,
                                   cache_backpressure::flush_when_full, &cache_mtx);
    vfs_instance<2U, 8U, 4U> vfs(&table_mtx);
    ASSERT_EQ(vfs.mount("/daq", hfs,
                        mount_options{.volume_mutex = &vol_mtx, .page_cache = &cache}),
              core::error::ok);

    auto fh = vfs.open("/daq/capture.bin",
                       fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(fh.has_value());

    sequential_stream_writer<decltype(vfs), 3U, 512U> writer(vfs, fh.value(), &stream_mtx);

    // Acquire all 3 leases -> 4th MUST fail with explicit queue_full backpressure.
    auto l0 = writer.acquire_lease();
    auto l1 = writer.acquire_lease();
    auto l2 = writer.acquire_lease();
    ASSERT_TRUE(l0.has_value() && l1.has_value() && l2.has_value());
    auto l3 = writer.acquire_lease();
    ASSERT_FALSE(l3.has_value());
    EXPECT_EQ(l3.err(), core::error::queue_full);

    // Fill l0 and l1 zero-copy, cancel l2.
    std::memset(l0.value().buffer.data(), 0x31, 512U);
    std::memset(l1.value().buffer.data(), 0x32, 256U);
    ASSERT_EQ(writer.commit_lease(l0.value(), 512U), core::error::ok);
    ASSERT_EQ(writer.commit_lease(l1.value(), 256U), core::error::ok);
    ASSERT_EQ(writer.cancel_lease(l2.value()), core::error::ok);

    // Flush & sync persists all 768 bytes durably.
    ASSERT_EQ(writer.flush_and_sync(), core::error::ok);
    const auto st = writer.stats();
    EXPECT_EQ(st.leases_written, 2U);
    EXPECT_EQ(st.leases_cancelled, 1U);
    EXPECT_EQ(st.bytes_written, 768U);
    EXPECT_EQ(st.backpressure_rejects, 1U);

    // Verify exact persisted contents.
    ASSERT_EQ(vfs.seek(fh.value(), 0, fs::seek_origin::set).value(), 0U);
    std::array<uint8_t, 768U> verify{};
    ASSERT_EQ(vfs.read(fh.value(), verify).value(), 768U);
    EXPECT_EQ(verify[0], 0x31U);
    EXPECT_EQ(verify[511], 0x31U);
    EXPECT_EQ(verify[512], 0x32U);
    EXPECT_EQ(verify[767], 0x32U);

    writer.cancel_all();
    EXPECT_EQ(writer.acquire_lease().err(), core::error::cancelled);

    ASSERT_EQ(vfs.close(fh.value()), core::error::ok);
    ASSERT_EQ(vfs.unmount("/daq"), core::error::ok);
}

} // namespace

} // namespace atlas::vfs
