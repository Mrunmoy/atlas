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

} // namespace

} // namespace atlas::fat
