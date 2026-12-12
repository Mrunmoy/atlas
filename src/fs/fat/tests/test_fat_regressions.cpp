// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/core/byte_order.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <vector>

namespace atlas::fat
{

namespace
{

class constrained_block_device final : public block::block_device
{
public:
    constrained_block_device(block::block_device& inner, uint32_t max_xfer_sectors) noexcept
        : m_inner(inner)
        , m_max_xfer(max_xfer_sectors)
    {
    }

    void set_fail_writes(bool fail) noexcept
    {
        m_fail_writes = fail;
    }

    void set_fail_sync(bool fail) noexcept
    {
        m_fail_sync = fail;
    }

    [[nodiscard]] uint64_t read_ops() const noexcept
    {
        return m_read_ops;
    }
    [[nodiscard]] uint64_t multi_read_ops() const noexcept
    {
        return m_multi_read_ops;
    }
    [[nodiscard]] uint64_t write_ops() const noexcept
    {
        return m_write_ops;
    }
    [[nodiscard]] uint64_t multi_write_ops() const noexcept
    {
        return m_multi_write_ops;
    }
    [[nodiscard]] uint32_t max_observed_xfer() const noexcept
    {
        return m_max_observed_xfer;
    }
    [[nodiscard]] uint64_t sectors_read() const noexcept
    {
        return m_sectors_read;
    }

    void reset_counters() noexcept
    {
        m_read_ops = 0U;
        m_multi_read_ops = 0U;
        m_write_ops = 0U;
        m_multi_write_ops = 0U;
        m_max_observed_xfer = 0U;
        m_sectors_read = 0U;
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        block::block_device_info bi = m_inner.info();
        bi.max_transfer_sectors = m_max_xfer;
        return bi;
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba, uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        if (m_max_xfer > 0U)
        {
            EXPECT_LE(count, m_max_xfer);
        }
        ++m_read_ops;
        if (count > 1U)
        {
            ++m_multi_read_ops;
        }
        if (count > m_max_observed_xfer)
        {
            m_max_observed_xfer = count;
        }
        m_sectors_read += count;
        return m_inner.read_sectors(lba, count, out);
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba, uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        if (m_fail_writes)
        {
            return core::error::io_error;
        }
        if (m_max_xfer > 0U)
        {
            EXPECT_LE(count, m_max_xfer);
        }
        ++m_write_ops;
        if (count > 1U)
        {
            ++m_multi_write_ops;
        }
        if (count > m_max_observed_xfer)
        {
            m_max_observed_xfer = count;
        }
        return m_inner.write_sectors(lba, count, data);
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        if (m_fail_sync)
        {
            return core::error::io_error;
        }
        return m_inner.sync();
    }

private:
    block::block_device& m_inner;
    uint32_t m_max_xfer{0U};
    bool m_fail_writes{false};
    bool m_fail_sync{false};
    uint64_t m_read_ops{0U};
    uint64_t m_multi_read_ops{0U};
    uint64_t m_write_ops{0U};
    uint64_t m_multi_write_ops{0U};
    uint32_t m_max_observed_xfer{0U};
    uint64_t m_sectors_read{0U};
};

void verify_fats_equal(const std::vector<uint8_t>& img) noexcept
{
    const uint16_t rsvd = core::read_le16_unchecked(img.data() + 14U);
    const uint8_t nfats = img[16];
    ASSERT_EQ(nfats, 2U);
    const uint16_t fsz16 = core::read_le16_unchecked(img.data() + 22U);
    const uint32_t fsz32 = core::read_le32_unchecked(img.data() + 36U);
    const uint32_t fsz = (fsz16 != 0U) ? static_cast<uint32_t>(fsz16) : fsz32;
    const std::size_t fat_bytes = static_cast<std::size_t>(fsz) * 512U;
    const std::size_t fat1_off = static_cast<std::size_t>(rsvd) * 512U;
    const std::size_t fat2_off = fat1_off + fat_bytes;
    ASSERT_LE(fat2_off + fat_bytes, img.size());
    EXPECT_EQ(std::memcmp(img.data() + fat1_off, img.data() + fat2_off, fat_bytes), 0)
        << "FAT1 and FAT2 mirror mismatch";
}

void verify_fsck_vfat(const std::vector<uint8_t>& img, const char* path) noexcept
{
    if (std::system("command -v fsck.vfat >/dev/null 2>&1") != 0)
    {
        return;
    }
    std::FILE* fp = std::fopen(path, "wb");
    ASSERT_NE(fp, nullptr);
    ASSERT_EQ(std::fwrite(img.data(), 1U, img.size(), fp), img.size());
    std::fclose(fp);
    const std::string cmd = std::string("fsck.vfat -n ") + path + " >/dev/null 2>&1";
    const int rc = std::system(cmd.c_str());
    std::remove(path);
    EXPECT_EQ(rc, 0) << "fsck.vfat -n failed for " << path;
}

TEST(FatVolumeRegressions, ContiguousMultiSectorIoAndMaxTransferLimit)
{
    // 16 MiB FAT16 volume with max_transfer_sectors = 4
    std::vector<uint8_t> mem(32768U * 512U, 0U);
    sim::span_ram_block_device raw(mem);
    constrained_block_device dev(raw, 4U);

    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);
    EXPECT_EQ(vol.capabilities().fs_name, "fat16");

    dev.reset_counters();
    auto hw = vol.open("/multi.bin",
                       fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(hw.has_value());

    std::vector<uint8_t> payload(16384U + 300U);
    for (std::size_t i = 0U; i < payload.size(); ++i)
    {
        payload[i] = static_cast<uint8_t>((i * 29U + 7U) & 0xFFU);
    }

    auto wn = vol.write(hw.value(), payload);
    ASSERT_TRUE(wn.has_value());
    EXPECT_EQ(wn.value(), payload.size());
    EXPECT_GT(dev.multi_write_ops(), 0U);
    EXPECT_LE(dev.max_observed_xfer(), 4U);
    ASSERT_EQ(vol.close(hw.value()), core::error::ok);

    dev.reset_counters();
    auto hr = vol.open("/multi.bin", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::vector<uint8_t> actual(payload.size(), 0U);
    auto rn = vol.read(hr.value(), actual);
    ASSERT_TRUE(rn.has_value());
    EXPECT_EQ(rn.value(), payload.size());
    EXPECT_GT(dev.multi_read_ops(), 0U);
    EXPECT_LE(dev.max_observed_xfer(), 4U);
    EXPECT_EQ(actual, payload);
    ASSERT_EQ(vol.close(hr.value()), core::error::ok);

    ASSERT_EQ(vol.unmount(), core::error::ok);
    verify_fats_equal(mem);
    verify_fsck_vfat(mem, "/tmp/atlas_fat_max_xfer_test.img");
}

TEST(FatVolumeRegressions, FragmentedClusterChainsAndMixedExtents)
{
    // 70 MiB FAT32 volume
    std::vector<uint8_t> mem(143360U * 512U, 0U);
    sim::span_ram_block_device raw(mem);
    fat_volume vol(raw);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);
    ASSERT_EQ(vol.capabilities().fs_name, "fat32");

    auto ha = vol.open("/frag_a.bin",
                       fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    auto hb = vol.open("/frag_b.bin",
                       fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(ha.has_value());
    ASSERT_TRUE(hb.has_value());

    std::vector<uint8_t> exp_a;
    std::vector<uint8_t> exp_b;
    std::array<uint8_t, 8192U> chunk{};

    // Alternate 4 KiB and 8 KiB allocations between two files to create mixed contiguous +
    // non-contiguous extents
    for (uint32_t round = 0U; round < 12U; ++round)
    {
        const std::size_t sz_a = (round % 2U == 0U) ? 4096U : 8192U;
        for (std::size_t i = 0U; i < sz_a; ++i)
        {
            chunk[i] = static_cast<uint8_t>((0xA0U + round + i) & 0xFFU);
        }
        ASSERT_EQ(vol.write(ha.value(), std::span<const uint8_t>(chunk.data(), sz_a)).value(),
                  sz_a);
        exp_a.insert(exp_a.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(sz_a));

        const std::size_t sz_b = (round % 3U == 0U) ? 8192U : 4096U;
        for (std::size_t i = 0U; i < sz_b; ++i)
        {
            chunk[i] = static_cast<uint8_t>((0x30U + round * 3U + i) & 0xFFU);
        }
        ASSERT_EQ(vol.write(hb.value(), std::span<const uint8_t>(chunk.data(), sz_b)).value(),
                  sz_b);
        exp_b.insert(exp_b.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(sz_b));
    }

    // Overwrite across fragmented cluster boundaries starting at an unaligned offset
    std::vector<uint8_t> patch(17333U);
    for (std::size_t i = 0U; i < patch.size(); ++i)
    {
        patch[i] = static_cast<uint8_t>((i * 53U + 11U) & 0xFFU);
    }
    const std::size_t patch_off = 3500U;
    ASSERT_EQ(vol.seek(ha.value(), static_cast<int64_t>(patch_off), fs::seek_origin::set).value(),
              patch_off);
    ASSERT_EQ(vol.write(ha.value(), patch).value(), patch.size());
    std::memcpy(exp_a.data() + patch_off, patch.data(), patch.size());

    ASSERT_EQ(vol.close(ha.value()), core::error::ok);
    ASSERT_EQ(vol.close(hb.value()), core::error::ok);

    // Read entire fragmented files back in one multi-extent read() call each
    auto ra = vol.open("/frag_a.bin", fs::open_flags::read);
    auto rb = vol.open("/frag_b.bin", fs::open_flags::read);
    ASSERT_TRUE(ra.has_value());
    ASSERT_TRUE(rb.has_value());

    std::vector<uint8_t> got_a(exp_a.size(), 0U);
    std::vector<uint8_t> got_b(exp_b.size(), 0U);
    ASSERT_EQ(vol.read(ra.value(), got_a).value(), got_a.size());
    ASSERT_EQ(vol.read(rb.value(), got_b).value(), got_b.size());
    EXPECT_EQ(got_a, exp_a);
    EXPECT_EQ(got_b, exp_b);

    ASSERT_EQ(vol.close(ra.value()), core::error::ok);
    ASSERT_EQ(vol.close(rb.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);

    verify_fats_equal(mem);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_frag_test.img");
}

TEST(FatVolumeRegressions, UnalignedWritesPartialOverwritesAndTwoHandleCoherence)
{
    std::vector<uint8_t> mem(32768U * 512U, 0U);
    sim::span_ram_block_device raw(mem);
    fat_volume vol(raw);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    auto h1 = vol.open("/coherence.bin",
                       fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h1.has_value());

    std::vector<uint8_t> expected(2400U);
    for (std::size_t i = 0U; i < expected.size(); ++i)
    {
        expected[i] = static_cast<uint8_t>((i * 19U + 5U) & 0xFFU);
    }
    ASSERT_EQ(vol.write(h1.value(), expected).value(), expected.size());
    ASSERT_EQ(vol.sync_file(h1.value()), core::error::ok);

    // Open second handle read-only while h1 continues writing (including uncommitted tail in cache)
    auto h2 = vol.open("/coherence.bin", fs::open_flags::read);
    ASSERT_TRUE(h2.has_value());

    // Partial write inside sector 0 via h1 (remains dirty in data_cache)
    const std::array<uint8_t, 173> mid_patch = []()
    {
        std::array<uint8_t, 173> a{};
        for (std::size_t i = 0U; i < a.size(); ++i)
        {
            a[i] = static_cast<uint8_t>(0xEEU ^ i);
        }
        return a;
    }();
    ASSERT_EQ(vol.seek(h1.value(), 100, fs::seek_origin::set).value(), 100U);
    ASSERT_EQ(vol.write(h1.value(), mid_patch).value(), mid_patch.size());
    std::memcpy(expected.data() + 100U, mid_patch.data(), mid_patch.size());

    // Read via h2 BEFORE sync/close: must see dirty cached sector 0!
    std::array<uint8_t, 300> partial_read{};
    ASSERT_EQ(vol.read(h2.value(), partial_read).value(), partial_read.size());
    EXPECT_EQ(std::memcmp(partial_read.data(), expected.data(), partial_read.size()), 0);

    // Full-sector aligned write via h1 at sector 0 must invalidate data_cache slot cleanly
    std::array<uint8_t, 1024> full_two_secs{};
    for (std::size_t i = 0U; i < full_two_secs.size(); ++i)
    {
        full_two_secs[i] = static_cast<uint8_t>((i + 0x41U) & 0xFFU);
    }
    ASSERT_EQ(vol.seek(h1.value(), 0, fs::seek_origin::set).value(), 0U);
    ASSERT_EQ(vol.write(h1.value(), full_two_secs).value(), full_two_secs.size());
    std::memcpy(expected.data(), full_two_secs.data(), full_two_secs.size());

    // Multi-sector read via h2 must flush/see updated bytes
    ASSERT_EQ(vol.seek(h2.value(), 0, fs::seek_origin::set).value(), 0U);
    std::vector<uint8_t> full_read(expected.size(), 0U);
    ASSERT_EQ(vol.read(h2.value(), full_read).value(), full_read.size());
    EXPECT_EQ(full_read, expected);

    ASSERT_EQ(vol.close(h2.value()), core::error::ok);
    ASSERT_EQ(vol.close(h1.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);

    verify_fats_equal(mem);
    verify_fsck_vfat(mem, "/tmp/atlas_fat_coherence_test.img");
}

TEST(FatVolumeRegressions, DirtyFatCacheEvictionLargeFilesFat16AndFat32)
{
    // Test FAT32 with a 6 MiB file (1,536 clusters = 12 FAT sectors > 10 cache slots -> forces LRU
    // eviction during BOTH allocation and O_TRUNC freeing!)
    std::vector<uint8_t> mem(143360U * 512U, 0U); // 70 MiB FAT32
    sim::span_ram_block_device raw(mem);
    fat_volume vol(raw);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);
    ASSERT_EQ(vol.capabilities().fs_name, "fat32");

    std::vector<uint8_t> big(6U * 1024U * 1024U);
    for (std::size_t i = 0U; i < big.size(); ++i)
    {
        big[i] = static_cast<uint8_t>((i * 11U + (i >> 12U)) & 0xFFU);
    }

    {
        auto h = vol.open("/big6m.bin", fs::open_flags::write | fs::open_flags::create |
                                            fs::open_flags::truncate);
        ASSERT_TRUE(h.has_value());
        ASSERT_EQ(vol.write(h.value(), big).value(), big.size());
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
        verify_fats_equal(mem);
    }

    // Reopen with O_TRUNC (forces free_chain across 12 FAT sectors -> eviction!) and write smaller
    // file
    {
        auto h = vol.open("/big6m.bin", fs::open_flags::write | fs::open_flags::truncate);
        ASSERT_TRUE(h.has_value());
        const std::array<uint8_t, 5000U> small_data = []()
        {
            std::array<uint8_t, 5000U> a{};
            for (std::size_t i = 0U; i < a.size(); ++i)
            {
                a[i] = static_cast<uint8_t>((i + 99U) & 0xFFU);
            }
            return a;
        }();
        ASSERT_EQ(vol.write(h.value(), small_data).value(), small_data.size());
        ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
        verify_fats_equal(mem);
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
    }

    ASSERT_EQ(vol.unmount(), core::error::ok);
    verify_fats_equal(mem);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_evict_test.img");

    // Also test FAT16 (> 10 FAT16 sectors = > 2560 clusters = > 5 MiB on 2 KiB clusters -> 16 MiB
    // FAT16 volume)
    std::vector<uint8_t> mem16(32768U * 512U, 0U);
    sim::span_ram_block_device raw16(mem16);
    fat_volume vol16(raw16);
    ASSERT_EQ(vol16.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol16.mount(false), core::error::ok);
    ASSERT_EQ(vol16.capabilities().fs_name, "fat16");

    {
        auto h = vol16.open("/big16.bin", fs::open_flags::write | fs::open_flags::create |
                                              fs::open_flags::truncate);
        ASSERT_TRUE(h.has_value());
        // 6 MiB on FAT16 (2 KiB clusters = 3072 clusters = 12 FAT16 sectors > 10 cache slots)
        ASSERT_EQ(vol16.write(h.value(), big).value(), big.size());
        ASSERT_EQ(vol16.close(h.value()), core::error::ok);
        verify_fats_equal(mem16);

        // Truncate to 0 via O_TRUNC and close without writing
        auto h2 = vol16.open("/big16.bin", fs::open_flags::write | fs::open_flags::truncate);
        ASSERT_TRUE(h2.has_value());
        ASSERT_EQ(vol16.close(h2.value()), core::error::ok);
        verify_fats_equal(mem16);
    }

    ASSERT_EQ(vol16.unmount(), core::error::ok);
    verify_fats_equal(mem16);
    verify_fsck_vfat(mem16, "/tmp/atlas_fat16_evict_test.img");
}

TEST(FatVolumeRegressions, CrashDurabilitySyncBoundariesAndUnmountErrorCleanup)
{
    std::vector<uint8_t> mem(143360U * 512U, 0U); // 70 MiB FAT32
    sim::span_ram_block_device raw(mem);
    constrained_block_device dev(raw, 0U);

    std::vector<uint8_t> snapshot_after_sync;
    std::vector<uint8_t> snapshot_after_close;
    const std::array<uint8_t, 1640U> frame = []()
    {
        std::array<uint8_t, 1640U> a{};
        for (std::size_t i = 0U; i < a.size(); ++i)
        {
            a[i] = static_cast<uint8_t>((i * 7U + 3U) & 0xFFU);
        }
        return a;
    }();

    {
        fat_volume vol(dev);
        ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);

        auto h1 = vol.open("/durable_sync.bin", fs::open_flags::write | fs::open_flags::create |
                                                    fs::open_flags::truncate);
        ASSERT_TRUE(h1.has_value());
        ASSERT_EQ(vol.write(h1.value(), frame).value(), frame.size());
        ASSERT_EQ(vol.sync_file(h1.value()), core::error::ok);

        // Power-loss snapshot right after sync_file (without close or unmount!)
        snapshot_after_sync = mem;
        verify_fats_equal(snapshot_after_sync);

        // Write more and close() without unmount
        ASSERT_EQ(vol.write(h1.value(), frame).value(), frame.size());
        ASSERT_EQ(vol.close(h1.value()), core::error::ok);
        snapshot_after_close = mem;
        verify_fats_equal(snapshot_after_close);

        // Now dirty another file and trigger I/O failure on unmount()
        auto h2 = vol.open("/aborted.bin", fs::open_flags::write | fs::open_flags::create |
                                               fs::open_flags::truncate);
        ASSERT_TRUE(h2.has_value());
        ASSERT_EQ(vol.write(h2.value(), frame).value(), frame.size());

        dev.set_fail_writes(true);
        dev.set_fail_sync(true);
        EXPECT_EQ(vol.unmount(), core::error::io_error);
        EXPECT_FALSE(vol.is_mounted());

        // Clear fault and verify fresh mount works cleanly with zero leaked dirty state
        dev.set_fail_writes(false);
        dev.set_fail_sync(false);
        ASSERT_EQ(vol.mount(false), core::error::ok);
        auto st = vol.stat("/durable_sync.bin");
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st.value().size, frame.size() * 2U);
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }

    // Verify crash-recovery snapshot after sync_file()
    {
        sim::span_ram_block_device snap_dev(snapshot_after_sync);
        fat_volume recovery(snap_dev);
        ASSERT_EQ(recovery.mount(true), core::error::ok);
        auto st = recovery.stat("/durable_sync.bin");
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st.value().size, frame.size());
        auto hr = recovery.open("/durable_sync.bin", fs::open_flags::read);
        ASSERT_TRUE(hr.has_value());
        std::array<uint8_t, 1640U> got{};
        ASSERT_EQ(recovery.read(hr.value(), got).value(), got.size());
        EXPECT_EQ(got, frame);
        ASSERT_EQ(recovery.close(hr.value()), core::error::ok);
        ASSERT_EQ(recovery.unmount(), core::error::ok);
        verify_fsck_vfat(snapshot_after_sync, "/tmp/atlas_fat32_snap_sync.img");
    }

    // Verify crash-recovery snapshot after close()
    {
        sim::span_ram_block_device snap_dev(snapshot_after_close);
        fat_volume recovery(snap_dev);
        ASSERT_EQ(recovery.mount(true), core::error::ok);
        auto st = recovery.stat("/durable_sync.bin");
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st.value().size, frame.size() * 2U);
        ASSERT_EQ(recovery.unmount(), core::error::ok);
        verify_fsck_vfat(snapshot_after_close, "/tmp/atlas_fat32_snap_close.img");
    }
}

TEST(FatVolumeRegressions, TruncateShrinkGrowMidSectorAndZeroExtend)
{
    std::vector<uint8_t> mem(32768U * 512U, 0U);
    sim::span_ram_block_device raw(mem);
    fat_volume vol(raw);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    const auto space0 = vol.statvfs();
    ASSERT_TRUE(space0.has_value());

    auto h = vol.open("/trunc.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    std::array<uint8_t, 123U> seed{};
    for (std::size_t i = 0U; i < seed.size(); ++i)
    {
        seed[i] = static_cast<uint8_t>(i + 1U);
    }
    ASSERT_EQ(vol.write(h.value(), seed).value(), seed.size());

    // Grow to 65,700 bytes (zero-extended)
    constexpr uint32_t k_grown = 65700U;
    ASSERT_EQ(vol.truncate(h.value(), k_grown), core::error::ok);
    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    std::vector<uint8_t> buf(k_grown, 0xFFU);
    ASSERT_EQ(vol.read(h.value(), buf).value(), k_grown);
    EXPECT_EQ(std::memcmp(buf.data(), seed.data(), seed.size()), 0);
    for (std::size_t i = seed.size(); i < k_grown; ++i)
    {
        ASSERT_EQ(buf[i], 0U);
    }

    // Shrink mid-sector/mid-cluster
    ASSERT_EQ(vol.truncate(h.value(), 12345U), core::error::ok);
    ASSERT_EQ(vol.truncate(h.value(), 100U), core::error::ok);
    ASSERT_EQ(vol.truncate(h.value(), 0U), core::error::ok);
    ASSERT_EQ(vol.close(h.value()), core::error::ok);

    const auto space_end = vol.statvfs();
    ASSERT_TRUE(space_end.has_value());
    EXPECT_EQ(space_end.value().free_bytes, space0.value().free_bytes);

    ASSERT_EQ(vol.unmount(), core::error::ok);
    verify_fats_equal(mem);
    verify_fsck_vfat(mem, "/tmp/atlas_fat_trunc_test.img");
}

TEST(FatVolumeRegressions, FsInfoNextFreeHintPersistsAcrossRemount)
{
    std::vector<uint8_t> mem(143360U * 512U, 0U); // 70 MiB FAT32
    sim::span_ram_block_device raw(mem);
    constrained_block_device dev(raw, 0U);

    {
        fat_volume vol(dev);
        ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);
        auto h = vol.open("/file1.bin", fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        // Write 2 MiB (512 clusters = 4 FAT32 sectors) so next_free_cluster > 514
        std::array<uint8_t, 4096U> blk{};
        blk.fill(0x5AU);
        for (uint32_t i = 0U; i < 512U; ++i)
        {
            ASSERT_EQ(vol.write(h.value(), blk).value(), blk.size());
        }
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }

    // Cold remount and allocate 1 cluster for /file2.bin; must NOT rescan FAT sectors 0..3!
    {
        fat_volume vol2(dev);
        ASSERT_EQ(vol2.mount(false), core::error::ok);
        auto h2 = vol2.open("/file2.bin", fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h2.has_value());
        dev.reset_counters();
        const std::array<uint8_t, 16U> tiny = {1, 2, 3, 4};
        ASSERT_EQ(vol2.write(h2.value(), tiny).value(), tiny.size());
        // Should read only 1 FAT sector (the one containing FSI_Nxt_Free), NOT 4+ sectors from
        // cluster 2
        EXPECT_LE(dev.sectors_read(), 2U);
        ASSERT_EQ(vol2.close(h2.value()), core::error::ok);
        ASSERT_EQ(vol2.unmount(), core::error::ok);
    }

    verify_fats_equal(mem);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_fsinfo_hint.img");
}

// Host fault injector for write-back cache durability. A failed write does not mutate the
// image. A torn multi-sector write commits a whole-sector prefix and then returns io_error.
// FAT32 itself is not transactional; these knobs only make that window deterministic.
class faulting_block_device final : public block::block_device
{
public:
    explicit faulting_block_device(block::block_device& inner) noexcept
        : m_inner(inner)
    {
    }

    void fail_all_writes(bool fail) noexcept
    {
        m_fail_all_writes = fail;
    }

    void fail_writes_overlapping(uint64_t lba, uint32_t count, bool enable) noexcept
    {
        m_fail_range = enable;
        m_fail_lba = lba;
        m_fail_n = count;
    }

    void fail_next_syncs(uint32_t n) noexcept
    {
        m_sync_fails_left = n;
    }

    void arm_torn_multisector(uint32_t commit_sectors) noexcept
    {
        m_tear_commit = commit_sectors;
        m_tear_armed = commit_sectors > 0U;
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        return m_inner.info();
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba, uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        return m_inner.read_sectors(lba, count, out);
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba, uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        if (m_fail_all_writes)
        {
            return core::error::io_error;
        }
        if (overlaps_fail_range(lba, count))
        {
            return core::error::io_error;
        }
        if (m_tear_armed && m_tear_commit > 0U && count > m_tear_commit)
        {
            m_tear_armed = false;
            const uint32_t prefix = m_tear_commit;
            const core::error err = m_inner.write_sectors(
                lba, prefix, data.first(static_cast<std::size_t>(prefix) * 512U));
            if (err != core::error::ok)
            {
                return err;
            }
            return core::error::io_error;
        }
        return m_inner.write_sectors(lba, count, data);
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        if (m_sync_fails_left > 0U)
        {
            --m_sync_fails_left;
            return core::error::io_error;
        }
        return m_inner.sync();
    }

private:
    [[nodiscard]] bool overlaps_fail_range(uint64_t lba, uint32_t count) const noexcept
    {
        if (!m_fail_range || count == 0U || m_fail_n == 0U)
        {
            return false;
        }
        const uint64_t end = lba + static_cast<uint64_t>(count);
        const uint64_t fail_end = m_fail_lba + static_cast<uint64_t>(m_fail_n);
        return lba < fail_end && end > m_fail_lba;
    }

    block::block_device& m_inner;
    bool m_fail_all_writes{false};
    bool m_fail_range{false};
    bool m_tear_armed{false};
    uint64_t m_fail_lba{0U};
    uint32_t m_fail_n{0U};
    uint32_t m_tear_commit{0U};
    uint32_t m_sync_fails_left{0U};
};

struct fat_layout
{
    uint32_t fat_start{0U};
    uint32_t fat_sectors{0U};
    uint32_t num_fats{0U};
    uint32_t data_start{0U};
};

fat_layout read_fat_layout(const std::vector<uint8_t>& img)
{
    fat_layout lay{};
    const uint32_t rsvd = core::read_le16_unchecked(img.data() + 14U);
    lay.num_fats = img[16];
    const uint32_t fsz16 = core::read_le16_unchecked(img.data() + 22U);
    const uint32_t fsz32 = core::read_le32_unchecked(img.data() + 36U);
    lay.fat_sectors = (fsz16 != 0U) ? fsz16 : fsz32;
    const uint32_t root_ents = core::read_le16_unchecked(img.data() + 17U);
    const uint32_t root_secs = ((root_ents * 32U) + 511U) / 512U;
    lay.fat_start = rsvd;
    lay.data_start = rsvd + (lay.num_fats * lay.fat_sectors) + root_secs;
    return lay;
}

bool fat_mirrors_equal(const std::vector<uint8_t>& img)
{
    const fat_layout lay = read_fat_layout(img);
    if (lay.num_fats < 2U || lay.fat_sectors == 0U)
    {
        return false;
    }
    const std::size_t fat_bytes = static_cast<std::size_t>(lay.fat_sectors) * 512U;
    const std::size_t fat1 = static_cast<std::size_t>(lay.fat_start) * 512U;
    const std::size_t fat2 = fat1 + fat_bytes;
    if (fat2 + fat_bytes > img.size())
    {
        return false;
    }
    return std::memcmp(img.data() + fat1, img.data() + fat2, fat_bytes) == 0;
}

std::vector<uint8_t> make_fat32_image()
{
    // format() selects FAT32 at >= 131072 sectors. 143360 matches the existing FAT32 fixtures.
    return std::vector<uint8_t>(143360U * 512U, 0U);
}

void fill_pattern(std::span<uint8_t> out, uint32_t seed) noexcept
{
    for (std::size_t i = 0U; i < out.size(); ++i)
    {
        out[i] =
            static_cast<uint8_t>((seed + (static_cast<uint32_t>(i) * 17U) + (i >> 8U)) & 0xFFU);
    }
}

TEST(Fat32WriteBackDurability, FailedFullSectorOverwriteKeepsAcceptedPartial)
{
    auto mem = make_fat32_image();
    sim::span_ram_block_device raw(mem);
    faulting_block_device dev(raw);
    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    auto h = vol.open("/partial.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    std::array<uint8_t, 100> accepted{};
    fill_pattern(accepted, 0x5AU);
    ASSERT_EQ(vol.write(h.value(), accepted).value(), accepted.size());

    dev.fail_all_writes(true);
    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    std::array<uint8_t, 512> replacement{};
    replacement.fill(0xA5U);
    const auto rejected = vol.write(h.value(), replacement);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.err(), core::error::io_error);
    dev.fail_all_writes(false);

    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    std::array<uint8_t, 200> got{};
    const auto nread = vol.read(h.value(), got);
    ASSERT_TRUE(nread.has_value());
    EXPECT_EQ(nread.value(), accepted.size());
    EXPECT_EQ(std::memcmp(got.data(), accepted.data(), accepted.size()), 0);

    ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);
    EXPECT_TRUE(fat_mirrors_equal(mem));

    sim::span_ram_block_device raw2(mem);
    fat_volume again(raw2);
    ASSERT_EQ(again.mount(true), core::error::ok);
    auto st = again.stat("/partial.bin");
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st.value().size, accepted.size());
    auto hr = again.open("/partial.bin", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::array<uint8_t, 100> persisted{};
    ASSERT_EQ(again.read(hr.value(), persisted).value(), persisted.size());
    EXPECT_EQ(persisted, accepted);
    ASSERT_EQ(again.close(hr.value()), core::error::ok);
    ASSERT_EQ(again.unmount(), core::error::ok);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_partial_overwrite_fail.img");
}

TEST(Fat32WriteBackDurability, CloseWriteFailureKeepsHandleAndRetryPersists)
{
    auto mem = make_fat32_image();
    sim::span_ram_block_device raw(mem);
    faulting_block_device dev(raw);
    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    auto h = vol.open("/retry_close.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    std::array<uint8_t, 100> payload{};
    fill_pattern(payload, 0x33U);
    ASSERT_EQ(vol.write(h.value(), payload).value(), payload.size());

    dev.fail_all_writes(true);
    EXPECT_EQ(vol.close(h.value()), core::error::io_error);
    dev.fail_all_writes(false);

    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    std::array<uint8_t, 100> got{};
    ASSERT_EQ(vol.read(h.value(), got).value(), got.size());
    EXPECT_EQ(got, payload);

    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);
    EXPECT_TRUE(fat_mirrors_equal(mem));

    sim::span_ram_block_device raw2(mem);
    fat_volume again(raw2);
    ASSERT_EQ(again.mount(true), core::error::ok);
    auto hr = again.open("/retry_close.bin", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::array<uint8_t, 100> persisted{};
    ASSERT_EQ(again.read(hr.value(), persisted).value(), persisted.size());
    EXPECT_EQ(persisted, payload);
    ASSERT_EQ(again.close(hr.value()), core::error::ok);
    ASSERT_EQ(again.unmount(), core::error::ok);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_close_retry.img");
}

TEST(Fat32WriteBackDurability, SyncFailureThenRetry)
{
    auto mem = make_fat32_image();
    sim::span_ram_block_device raw(mem);
    faulting_block_device dev(raw);
    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    auto h = vol.open("/sync_retry.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    std::array<uint8_t, 1640> frame{};
    fill_pattern(frame, 0x71U);
    ASSERT_EQ(vol.write(h.value(), frame).value(), frame.size());

    dev.fail_next_syncs(1U);
    EXPECT_EQ(vol.sync_file(h.value()), core::error::io_error);
    // Cache flush already reached the RAM image. Durability still requires sync() to succeed.
    EXPECT_EQ(vol.sync_file(h.value()), core::error::ok);

    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);
    EXPECT_TRUE(fat_mirrors_equal(mem));

    sim::span_ram_block_device raw2(mem);
    fat_volume again(raw2);
    ASSERT_EQ(again.mount(true), core::error::ok);
    auto hr = again.open("/sync_retry.bin", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::array<uint8_t, 1640> got{};
    ASSERT_EQ(again.read(hr.value(), got).value(), got.size());
    EXPECT_EQ(got, frame);
    ASSERT_EQ(again.close(hr.value()), core::error::ok);
    ASSERT_EQ(again.unmount(), core::error::ok);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_sync_retry.img");
}

TEST(Fat32WriteBackDurability, CoalescedDataFlushFailureThenRetry)
{
    auto mem = make_fat32_image();
    sim::span_ram_block_device raw(mem);
    faulting_block_device dev(raw);
    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    auto h = vol.open("/coalesce.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    std::array<uint8_t, 100> sector0{};
    std::array<uint8_t, 100> sector1{};
    fill_pattern(sector0, 0x10U);
    fill_pattern(sector1, 0x20U);
    // Seek cannot pass EOF. Lay down two sectors, then dirty them partial and reversed
    // so flush must swap the adjacent pair before the failing write.
    std::array<uint8_t, 1024> seeded{};
    fill_pattern(seeded, 0x01U);
    ASSERT_EQ(vol.write(h.value(), seeded).value(), seeded.size());
    ASSERT_EQ(vol.seek(h.value(), 512, fs::seek_origin::set).value(), 512U);
    ASSERT_EQ(vol.write(h.value(), sector1).value(), sector1.size());
    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    ASSERT_EQ(vol.write(h.value(), sector0).value(), sector0.size());

    dev.fail_all_writes(true);
    EXPECT_EQ(vol.sync_file(h.value()), core::error::io_error);
    dev.fail_all_writes(false);

    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    std::array<uint8_t, 100> got0{};
    ASSERT_EQ(vol.read(h.value(), got0).value(), got0.size());
    EXPECT_EQ(got0, sector0);
    ASSERT_EQ(vol.seek(h.value(), 512, fs::seek_origin::set).value(), 512U);
    std::array<uint8_t, 100> got1{};
    ASSERT_EQ(vol.read(h.value(), got1).value(), got1.size());
    EXPECT_EQ(got1, sector1);

    ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);
    EXPECT_TRUE(fat_mirrors_equal(mem));
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_coalesce_retry.img");
}

TEST(Fat32WriteBackDurability, FatMirrorWriteFailureThenRetry)
{
    auto mem = make_fat32_image();
    sim::span_ram_block_device raw(mem);
    faulting_block_device dev(raw);
    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);
    const fat_layout lay = read_fat_layout(mem);

    auto h = vol.open("/mirror.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    std::vector<uint8_t> payload(400U * 512U);
    fill_pattern(payload, 0x44U);
    ASSERT_EQ(vol.write(h.value(), payload).value(), payload.size());

    const uint64_t fat2 = static_cast<uint64_t>(lay.fat_start) + lay.fat_sectors;
    dev.fail_writes_overlapping(fat2, lay.fat_sectors, true);
    EXPECT_EQ(vol.sync_file(h.value()), core::error::io_error);
    EXPECT_FALSE(fat_mirrors_equal(mem));

    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    std::vector<uint8_t> live(payload.size());
    ASSERT_EQ(vol.read(h.value(), live).value(), live.size());
    EXPECT_EQ(live, payload);

    dev.fail_writes_overlapping(0U, 0U, false);
    ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
    EXPECT_TRUE(fat_mirrors_equal(mem));
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);

    sim::span_ram_block_device raw2(mem);
    fat_volume again(raw2);
    ASSERT_EQ(again.mount(true), core::error::ok);
    auto hr = again.open("/mirror.bin", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::vector<uint8_t> persisted(payload.size());
    ASSERT_EQ(again.read(hr.value(), persisted).value(), persisted.size());
    EXPECT_EQ(persisted, payload);
    ASSERT_EQ(again.close(hr.value()), core::error::ok);
    ASSERT_EQ(again.unmount(), core::error::ok);
    verify_fats_equal(mem);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_mirror_retry.img");
}

TEST(Fat32WriteBackDurability, TornFatMetadataWriteThenRetry)
{
    auto mem = make_fat32_image();
    sim::span_ram_block_device raw(mem);
    faulting_block_device dev(raw);
    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    auto h = vol.open("/torn_fat.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    std::vector<uint8_t> payload(400U * 512U);
    fill_pattern(payload, 0x55U);
    ASSERT_EQ(vol.write(h.value(), payload).value(), payload.size());

    dev.arm_torn_multisector(1U);
    EXPECT_EQ(vol.sync_file(h.value()), core::error::io_error);
    EXPECT_FALSE(fat_mirrors_equal(mem));

    // Crash image at the interrupted sync: directory size is still the create-time zero.
    // FAT32 does not make the FAT mirror and the directory entry one transaction.
    auto crashed = mem;
    {
        sim::span_ram_block_device snap(crashed);
        fat_volume recovery(snap);
        ASSERT_EQ(recovery.mount(true), core::error::ok);
        auto st = recovery.stat("/torn_fat.bin");
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st.value().size, 0U);
        ASSERT_EQ(recovery.unmount(), core::error::ok);
    }

    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    std::vector<uint8_t> live(payload.size());
    ASSERT_EQ(vol.read(h.value(), live).value(), live.size());
    EXPECT_EQ(live, payload);

    ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
    EXPECT_TRUE(fat_mirrors_equal(mem));
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);

    sim::span_ram_block_device raw2(mem);
    fat_volume again(raw2);
    ASSERT_EQ(again.mount(true), core::error::ok);
    auto hr = again.open("/torn_fat.bin", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::vector<uint8_t> persisted(payload.size());
    ASSERT_EQ(again.read(hr.value(), persisted).value(), persisted.size());
    EXPECT_EQ(persisted, payload);
    ASSERT_EQ(again.close(hr.value()), core::error::ok);
    ASSERT_EQ(again.unmount(), core::error::ok);
    verify_fats_equal(mem);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_torn_fat_retry.img");
}

TEST(Fat32WriteBackDurability, DirectoryWriteFailureThenRetry)
{
    auto mem = make_fat32_image();
    sim::span_ram_block_device raw(mem);
    faulting_block_device dev(raw);
    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);
    const fat_layout lay = read_fat_layout(mem);

    auto h = vol.open("/dirfail.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    std::array<uint8_t, 100> payload{};
    fill_pattern(payload, 0x66U);
    ASSERT_EQ(vol.write(h.value(), payload).value(), payload.size());

    // Root directory is cluster 2, the first data cluster, one sector when SPC is 1.
    dev.fail_writes_overlapping(lay.data_start, 1U, true);
    EXPECT_EQ(vol.sync_file(h.value()), core::error::io_error);
    EXPECT_TRUE(fat_mirrors_equal(mem));
    auto on_disk = vol.stat("/dirfail.bin");
    ASSERT_TRUE(on_disk.has_value());
    EXPECT_EQ(on_disk.value().size, 0U);

    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    std::array<uint8_t, 100> live{};
    ASSERT_EQ(vol.read(h.value(), live).value(), live.size());
    EXPECT_EQ(live, payload);

    dev.fail_writes_overlapping(0U, 0U, false);
    ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
    auto committed = vol.stat("/dirfail.bin");
    ASSERT_TRUE(committed.has_value());
    EXPECT_EQ(committed.value().size, payload.size());
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);
    EXPECT_TRUE(fat_mirrors_equal(mem));
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_dir_retry.img");
}

TEST(Fat32WriteBackDurability, DirtyDataCacheEvictionFailurePreservesVictim)
{
    auto mem = make_fat32_image();
    sim::span_ram_block_device raw(mem);
    faulting_block_device dev(raw);
    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    auto h = vol.open("/evict_data.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    std::array<uint8_t, 100> a{};
    std::array<uint8_t, 100> b{};
    std::array<uint8_t, 100> c{};
    fill_pattern(a, 0xA1U);
    fill_pattern(b, 0xB2U);
    fill_pattern(c, 0xC3U);
    std::array<uint8_t, 1536> seeded{};
    fill_pattern(seeded, 0x02U);
    ASSERT_EQ(vol.write(h.value(), seeded).value(), seeded.size());
    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    ASSERT_EQ(vol.write(h.value(), a).value(), a.size());
    ASSERT_EQ(vol.seek(h.value(), 512, fs::seek_origin::set).value(), 512U);
    ASSERT_EQ(vol.write(h.value(), b).value(), b.size());

    dev.fail_all_writes(true);
    ASSERT_EQ(vol.seek(h.value(), 1024, fs::seek_origin::set).value(), 1024U);
    const auto rejected = vol.write(h.value(), c);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.err(), core::error::io_error);
    dev.fail_all_writes(false);

    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    std::array<uint8_t, 100> got_a{};
    ASSERT_EQ(vol.read(h.value(), got_a).value(), got_a.size());
    EXPECT_EQ(got_a, a);
    ASSERT_EQ(vol.seek(h.value(), 512, fs::seek_origin::set).value(), 512U);
    std::array<uint8_t, 100> got_b{};
    ASSERT_EQ(vol.read(h.value(), got_b).value(), got_b.size());
    EXPECT_EQ(got_b, b);

    ASSERT_EQ(vol.seek(h.value(), 1024, fs::seek_origin::set).value(), 1024U);
    ASSERT_EQ(vol.write(h.value(), c).value(), c.size());
    ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);
    EXPECT_TRUE(fat_mirrors_equal(mem));

    sim::span_ram_block_device raw2(mem);
    fat_volume again(raw2);
    ASSERT_EQ(again.mount(true), core::error::ok);
    auto hr = again.open("/evict_data.bin", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::array<uint8_t, 100> pa{};
    std::array<uint8_t, 100> pb{};
    std::array<uint8_t, 100> pc{};
    ASSERT_EQ(again.read(hr.value(), pa).value(), pa.size());
    ASSERT_EQ(again.seek(hr.value(), 512, fs::seek_origin::set).value(), 512U);
    ASSERT_EQ(again.read(hr.value(), pb).value(), pb.size());
    ASSERT_EQ(again.seek(hr.value(), 1024, fs::seek_origin::set).value(), 1024U);
    ASSERT_EQ(again.read(hr.value(), pc).value(), pc.size());
    EXPECT_EQ(pa, a);
    EXPECT_EQ(pb, b);
    EXPECT_EQ(pc, c);
    ASSERT_EQ(again.close(hr.value()), core::error::ok);
    ASSERT_EQ(again.unmount(), core::error::ok);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_data_evict_fail.img");
}

TEST(Fat32WriteBackDurability, DirtyFatCacheEvictionFailurePreservesChain)
{
    auto mem = make_fat32_image();
    sim::span_ram_block_device raw(mem);
    faulting_block_device dev(raw);
    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);
    const fat_layout lay = read_fat_layout(mem);

    auto h = vol.open("/evict_fat.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    // More than 10 FAT sectors of clusters, so allocation must evict a dirty FAT line.
    constexpr std::size_t k_bytes = 1400U * 512U;
    std::vector<uint8_t> payload(k_bytes);
    fill_pattern(payload, 0x77U);

    dev.fail_writes_overlapping(lay.fat_start, lay.num_fats * lay.fat_sectors, true);
    const auto wr = vol.write(h.value(), payload);
    ASSERT_TRUE(wr.has_value());
    ASSERT_GT(wr.value(), 0U);
    ASSERT_LT(wr.value(), payload.size());
    dev.fail_writes_overlapping(0U, 0U, false);

    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    std::vector<uint8_t> prefix(wr.value());
    ASSERT_EQ(vol.read(h.value(), prefix).value(), prefix.size());
    EXPECT_EQ(std::memcmp(prefix.data(), payload.data(), prefix.size()), 0);

    const auto rest = vol.write(h.value(), std::span<const uint8_t>(payload.data() + wr.value(),
                                                                    payload.size() - wr.value()));
    ASSERT_TRUE(rest.has_value());
    EXPECT_EQ(rest.value(), payload.size() - wr.value());
    ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);
    EXPECT_TRUE(fat_mirrors_equal(mem));

    sim::span_ram_block_device raw2(mem);
    fat_volume again(raw2);
    ASSERT_EQ(again.mount(true), core::error::ok);
    auto hr = again.open("/evict_fat.bin", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::vector<uint8_t> persisted(payload.size());
    ASSERT_EQ(again.read(hr.value(), persisted).value(), persisted.size());
    EXPECT_EQ(persisted, payload);
    ASSERT_EQ(again.close(hr.value()), core::error::ok);
    ASSERT_EQ(again.unmount(), core::error::ok);
    verify_fats_equal(mem);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_fat_evict_fail.img");
}

TEST(Fat32WriteBackDurability, TornDataOverwriteDoesNotHideCommittedPrefix)
{
    auto mem = make_fat32_image();
    sim::span_ram_block_device raw(mem);
    faulting_block_device dev(raw);
    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    auto h = vol.open("/torn_data.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    std::array<uint8_t, 1024> original{};
    fill_pattern(original, 0x81U);
    ASSERT_EQ(vol.write(h.value(), original).value(), original.size());
    ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);

    // Pull both sectors into the clean partial-sector cache.
    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    std::array<uint8_t, 16> warm0{};
    ASSERT_EQ(vol.read(h.value(), warm0).value(), warm0.size());
    ASSERT_EQ(vol.seek(h.value(), 512, fs::seek_origin::set).value(), 512U);
    std::array<uint8_t, 16> warm1{};
    ASSERT_EQ(vol.read(h.value(), warm1).value(), warm1.size());

    std::array<uint8_t, 1024> replacement{};
    fill_pattern(replacement, 0x92U);
    dev.arm_torn_multisector(1U);
    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    const auto rejected = vol.write(h.value(), replacement);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.err(), core::error::io_error);

    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    std::array<uint8_t, 1024> mixed{};
    ASSERT_EQ(vol.read(h.value(), mixed).value(), mixed.size());
    EXPECT_EQ(std::memcmp(mixed.data(), replacement.data(), 512U), 0);
    EXPECT_EQ(std::memcmp(mixed.data() + 512U, original.data() + 512U, 512U), 0);

    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);
    EXPECT_TRUE(fat_mirrors_equal(mem));

    sim::span_ram_block_device raw2(mem);
    fat_volume again(raw2);
    ASSERT_EQ(again.mount(true), core::error::ok);
    auto hr = again.open("/torn_data.bin", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::array<uint8_t, 1024> persisted{};
    ASSERT_EQ(again.read(hr.value(), persisted).value(), persisted.size());
    EXPECT_EQ(persisted, mixed);
    ASSERT_EQ(again.close(hr.value()), core::error::ok);
    ASSERT_EQ(again.unmount(), core::error::ok);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_torn_data.img");
}

TEST(Fat32WriteBackDurability, UnsyncedSnapshotIsNotDurableSyncedRemountIs)
{
    auto mem = make_fat32_image();
    sim::span_ram_block_device raw(mem);
    fat_volume vol(raw);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    auto h = vol.open("/durable.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    std::array<uint8_t, 1640> frame{};
    fill_pattern(frame, 0xABU);
    ASSERT_EQ(vol.write(h.value(), frame).value(), frame.size());

    auto before_sync = mem;
    {
        sim::span_ram_block_device snap(before_sync);
        fat_volume recovery(snap);
        ASSERT_EQ(recovery.mount(true), core::error::ok);
        auto st = recovery.stat("/durable.bin");
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st.value().size, 0U);
        auto hr = recovery.open("/durable.bin", fs::open_flags::read);
        ASSERT_TRUE(hr.has_value());
        std::array<uint8_t, 16> none{};
        EXPECT_EQ(recovery.read(hr.value(), none).value(), 0U);
        ASSERT_EQ(recovery.close(hr.value()), core::error::ok);
        ASSERT_EQ(recovery.unmount(), core::error::ok);
    }

    ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);
    EXPECT_TRUE(fat_mirrors_equal(mem));

    sim::span_ram_block_device raw2(mem);
    fat_volume again(raw2);
    ASSERT_EQ(again.mount(true), core::error::ok);
    auto hr = again.open("/durable.bin", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::array<uint8_t, 1640> got{};
    ASSERT_EQ(again.read(hr.value(), got).value(), got.size());
    EXPECT_EQ(got, frame);
    ASSERT_EQ(again.close(hr.value()), core::error::ok);
    ASSERT_EQ(again.unmount(), core::error::ok);
    verify_fats_equal(mem);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_sync_remount.img");
}

} // namespace

} // namespace atlas::fat
