// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
//
// Optional VFS page cache example:
// Demonstrates vfs_page_cache write-back buffering, explicit durability (sync / sync_all),
// policy switching (write_back vs write_through), and cache coherence across open handles.

#include "atlas/ext/ext_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/page_cache.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

namespace
{

/// Thin block-device wrapper that counts underlying physical reads, writes, and syncs.
class counting_block_device final : public atlas::block::block_device
{
public:
    explicit counting_block_device(atlas::block::block_device& inner) noexcept
        : m_inner(inner)
    {
    }

    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        return m_inner.info();
    }

    [[nodiscard]] bool is_present() const noexcept override { return m_inner.is_present(); }

    [[nodiscard]] atlas::core::error read_sectors(uint64_t lba,
                                                  uint32_t count,
                                                  std::span<uint8_t> out) noexcept override
    {
        ++reads;
        return m_inner.read_sectors(lba, count, out);
    }

    [[nodiscard]] atlas::core::error write_sectors(uint64_t lba,
                                                   uint32_t count,
                                                   std::span<const uint8_t> data) noexcept override
    {
        ++writes;
        return m_inner.write_sectors(lba, count, data);
    }

    [[nodiscard]] atlas::core::error sync() noexcept override
    {
        ++syncs;
        return m_inner.sync();
    }

    uint64_t reads{0U};
    uint64_t writes{0U};
    uint64_t syncs{0U};

private:
    atlas::block::block_device& m_inner;
};

} // namespace

int main()
{
    using atlas::core::error;
    using atlas::fs::open_flags;
    using atlas::vfs::cache_backpressure;
    using atlas::vfs::cache_policy;

    // 1. Backing ext4 volume (supports_stable_file_id == true, enabling vfs_page_cache)
    std::vector<uint8_t> mem(8192U * 512U, 0U);
    atlas::sim::span_ram_block_device raw_dev(mem);
    counting_block_device dev(raw_dev);
    auto arena = std::make_unique<atlas::ext::ext_arena>();
    atlas::ext::ext_volume vol(dev, *arena);
    if (vol.format(atlas::partition::destructive_authorization::authorize()) != error::ok)
    {
        std::fprintf(stderr, "format failed\n");
        return 1;
    }

    // 2. Caller-owned fixed-capacity VFS page cache (16 pages x 512 B = 8 KiB)
    atlas::vfs::vfs_page_cache<16U, 512U> page_cache(cache_policy::write_back,
                                                     cache_backpressure::flush_when_full);

    atlas::vfs::vfs_instance<2U, 8U, 4U> vfs;
    if (vfs.mount("/cached", vol, atlas::vfs::mount_options{.page_cache = &page_cache}) !=
        error::ok)
    {
        std::fprintf(stderr, "mount failed\n");
        return 1;
    }

    // 3. Write-back buffering: write 2 KiB (4 pages) and verify dirty pages stay buffered until sync
    auto hw = vfs.open("/cached/telemetry.bin",
                       open_flags::read | open_flags::write | open_flags::create |
                           open_flags::truncate,
                       atlas::vfs::share_mode::read_write);
    if (!hw.has_value())
    {
        std::fprintf(stderr, "open writer failed\n");
        return 1;
    }

    std::array<uint8_t, 2048U> pattern{};
    for (std::size_t i = 0U; i < pattern.size(); ++i)
    {
        pattern[i] = static_cast<uint8_t>((i * 7U + 3U) & 0xFFU);
    }

    const uint64_t dev_writes_before = dev.writes;
    auto nw = vfs.write(hw.value(), pattern);
    if (!nw.has_value() || nw.value() != pattern.size())
    {
        std::fprintf(stderr, "write failed\n");
        return 1;
    }

    const auto st_dirty = page_cache.stats();
    std::printf("[page_cache_durability] after write_back write: dirty_pages=%zu dev_writes_delta=%llu\n",
                st_dirty.dirty_pages,
                static_cast<unsigned long long>(dev.writes - dev_writes_before));
    if (st_dirty.dirty_pages == 0U)
    {
        std::fprintf(stderr, "expected dirty pages in write_back mode\n");
        return 1;
    }

    // 4. Cache coherence: second reader handle sees dirty buffered bytes immediately via cache hit
    auto hr = vfs.open("/cached/telemetry.bin", open_flags::read,
                       atlas::vfs::share_mode::read_write);
    if (!hr.has_value())
    {
        std::fprintf(stderr, "open reader failed\n");
        return 1;
    }

    const uint64_t dev_reads_before = dev.reads;
    std::array<uint8_t, 2048U> readback{};
    auto nr = vfs.read(hr.value(), readback);
    if (!nr.has_value() || nr.value() != pattern.size() ||
        std::memcmp(readback.data(), pattern.data(), pattern.size()) != 0)
    {
        std::fprintf(stderr, "coherent read failed\n");
        return 1;
    }
    const auto st_after_read = page_cache.stats();
    std::printf("[page_cache_durability] coherent read: read_hits=%llu dev_reads_delta=%llu\n",
                static_cast<unsigned long long>(st_after_read.read_hits),
                static_cast<unsigned long long>(dev.reads - dev_reads_before));
    if (st_after_read.read_hits == 0U)
    {
        std::fprintf(stderr, "expected cache read hits\n");
        return 1;
    }

    // 5. Explicit durability: sync file flushes all dirty pages to the underlying volume
    if (vfs.sync(hw.value()) != error::ok)
    {
        std::fprintf(stderr, "sync_file failed\n");
        return 1;
    }
    const auto st_synced = page_cache.stats();
    std::printf("[page_cache_durability] after sync_file: dirty_pages=%zu writebacks=%llu dev_syncs=%llu\n",
                st_synced.dirty_pages,
                static_cast<unsigned long long>(st_synced.writebacks),
                static_cast<unsigned long long>(dev.syncs));
    if (st_synced.dirty_pages != 0U || st_synced.writebacks == 0U)
    {
        std::fprintf(stderr, "expected dirty pages flushed on sync\n");
        return 1;
    }

    // 6. Switch policy to write_through and verify immediate persistence with zero lingering dirty pages
    page_cache.set_policy(cache_policy::write_through);
    std::array<uint8_t, 512U> patch{};
    patch.fill(0xA5U);
    if (!vfs.seek(hw.value(), 0, atlas::fs::seek_origin::set).has_value() ||
        !vfs.write(hw.value(), patch).has_value())
    {
        std::fprintf(stderr, "write_through update failed\n");
        return 1;
    }
    const auto st_wt = page_cache.stats();
    if (st_wt.dirty_pages != 0U)
    {
        std::fprintf(stderr, "expected 0 dirty pages in write_through mode\n");
        return 1;
    }

    // 7. Volume-wide durability and clean unmount
    (void)vfs.close(hr.value());
    (void)vfs.close(hw.value());
    if (vfs.sync_all() != error::ok || vfs.unmount("/cached") != error::ok)
    {
        std::fprintf(stderr, "sync_all / unmount failed\n");
        return 1;
    }

    std::printf("[page_cache_durability] PASS: write_back, coherence, sync_file, write_through, sync_all\n");
    return 0;
}
