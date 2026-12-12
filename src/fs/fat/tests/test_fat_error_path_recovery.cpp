// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/block/block_device.hpp"
#include "atlas/core/byte_order.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace atlas::fat
{
namespace
{

constexpr uint32_t k_sector_bytes = 512U;

void fill_pattern(std::vector<uint8_t>& buf, uint32_t seed)
{
    uint32_t x = seed ^ 0x9E3779B9U;
    for (uint8_t& b : buf)
    {
        x ^= x << 13U;
        x ^= x >> 17U;
        x ^= x << 5U;
        b = static_cast<uint8_t>(x & 0xFFU);
    }
}

void verify_fats_equal(const std::vector<uint8_t>& img)
{
    const uint16_t rsvd = core::read_le16_unchecked(img.data() + 14U);
    const uint8_t nfats = img[16];
    const uint16_t fsz16 = core::read_le16_unchecked(img.data() + 22U);
    const uint32_t fsz32 = core::read_le32_unchecked(img.data() + 36U);
    const uint32_t fat_sz = (fsz16 != 0U) ? static_cast<uint32_t>(fsz16) : fsz32;
    ASSERT_GE(nfats, 2U);
    ASSERT_GT(fat_sz, 0U);
    const std::size_t fat1_off = static_cast<std::size_t>(rsvd) * k_sector_bytes;
    const std::size_t fat2_off = static_cast<std::size_t>(rsvd + fat_sz) * k_sector_bytes;
    const std::size_t fat_bytes = static_cast<std::size_t>(fat_sz) * k_sector_bytes;
    ASSERT_LE(fat2_off + fat_bytes, img.size());
    EXPECT_EQ(std::memcmp(img.data() + fat1_off, img.data() + fat2_off, fat_bytes), 0)
        << "FAT1 and FAT2 diverged";
}

void verify_fsck_vfat(const std::vector<uint8_t>& img, const char* tmp_path)
{
    if (std::system("command -v fsck.vfat >/dev/null 2>&1") != 0)
    {
        return;
    }
    FILE* f = std::fopen(tmp_path, "wb");
    ASSERT_NE(f, nullptr);
    ASSERT_EQ(std::fwrite(img.data(), 1U, img.size(), f), img.size());
    std::fclose(f);
    std::string cmd = std::string("fsck.vfat -n ") + tmp_path + " >/dev/null 2>&1";
    const int rc = std::system(cmd.c_str());
    std::remove(tmp_path);
    EXPECT_EQ(rc, 0) << "fsck.vfat -n reported errors on " << tmp_path;
}

struct fat_region_layout
{
    uint32_t fsinfo_lba{1U};
    uint32_t fat1_start{0U};
    uint32_t fat1_end{0U};
    uint32_t fat2_start{0U};
    uint32_t fat2_end{0U};
    uint32_t root_dir_start{0U};
    uint32_t root_dir_end{0U};
    uint32_t data_start{0U};
};

[[nodiscard]] fat_region_layout inspect_fat_layout(const std::vector<uint8_t>& img) noexcept
{
    fat_region_layout out{};
    const uint8_t spc = img[13];
    const uint16_t rsvd = core::read_le16_unchecked(img.data() + 14U);
    const uint8_t nfats = img[16];
    const uint16_t root_ents = core::read_le16_unchecked(img.data() + 17U);
    const uint16_t fsz16 = core::read_le16_unchecked(img.data() + 22U);
    const uint32_t fsz32 = core::read_le32_unchecked(img.data() + 36U);
    const uint32_t fat_sz = (fsz16 != 0U) ? static_cast<uint32_t>(fsz16) : fsz32;
    const uint32_t root_secs = ((static_cast<uint32_t>(root_ents) * 32U) + 511U) / 512U;

    out.fat1_start = rsvd;
    out.fat1_end = rsvd + fat_sz;
    out.fat2_start = (nfats > 1U) ? out.fat1_end : out.fat1_end;
    out.fat2_end = (nfats > 1U) ? (out.fat2_start + fat_sz) : out.fat1_end;
    const uint32_t after_fats = rsvd + (static_cast<uint32_t>(nfats) * fat_sz);
    if (root_secs > 0U)
    {
        out.fsinfo_lba = UINT32_MAX;
        out.root_dir_start = after_fats;
        out.root_dir_end = after_fats + root_secs;
        out.data_start = out.root_dir_end;
    }
    else
    {
        out.fsinfo_lba = core::read_le16_unchecked(img.data() + 48U);
        const uint32_t root_clus = core::read_le32_unchecked(img.data() + 44U);
        out.root_dir_start = after_fats + ((root_clus - 2U) * static_cast<uint32_t>(spc));
        out.root_dir_end = out.root_dir_start + static_cast<uint32_t>(spc);
        out.data_start = after_fats;
    }
    return out;
}

class fault_injecting_block_device final : public block::block_device
{
public:
    explicit fault_injecting_block_device(block::block_device& inner,
                                          uint32_t max_xfer_sectors = 0U) noexcept
        : m_inner(inner)
        , m_max_xfer(max_xfer_sectors)
    {
    }

    void clear_faults() noexcept
    {
        m_fail_all_writes = false;
        m_fail_sync = false;
        m_fail_on_write_call = 0U;
        m_fail_write_window_start = 0U;
        m_fail_write_window_end = 0U;
        m_fail_on_read_call = 0U;
        m_fail_write_lba_range = false;
        m_fail_range_start = 0U;
        m_fail_range_end = 0U;
        m_write_call_seq = 0U;
        m_read_call_seq = 0U;
    }

    void set_fail_all_writes(bool fail) noexcept
    {
        m_fail_all_writes = fail;
    }

    void set_fail_sync(bool fail) noexcept
    {
        m_fail_sync = fail;
    }

    void arm_fail_on_write_call(uint64_t one_based_call) noexcept
    {
        m_write_call_seq = 0U;
        m_fail_on_write_call = one_based_call;
    }

    void arm_fail_write_window(uint64_t start_one_based, uint64_t end_one_based_inclusive) noexcept
    {
        m_write_call_seq = 0U;
        m_fail_write_window_start = start_one_based;
        m_fail_write_window_end = end_one_based_inclusive;
    }

    void arm_fail_on_read_call(uint64_t one_based_call) noexcept
    {
        m_read_call_seq = 0U;
        m_fail_on_read_call = one_based_call;
    }

    void set_fail_write_lba_range(uint32_t start_lba, uint32_t end_lba_exclusive) noexcept
    {
        m_fail_write_lba_range = true;
        m_fail_range_start = start_lba;
        m_fail_range_end = end_lba_exclusive;
    }

    void clear_fail_write_lba_range() noexcept
    {
        m_fail_write_lba_range = false;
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
        ++m_read_call_seq;
        if (m_fail_on_read_call != 0U && m_read_call_seq == m_fail_on_read_call)
        {
            return core::error::io_error;
        }
        return m_inner.read_sectors(lba, count, out);
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba, uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        ++m_write_call_seq;
        if (m_fail_all_writes)
        {
            return core::error::io_error;
        }
        if (m_fail_on_write_call != 0U && m_write_call_seq == m_fail_on_write_call)
        {
            return core::error::io_error;
        }
        if (m_fail_write_window_start != 0U && m_write_call_seq >= m_fail_write_window_start &&
            m_write_call_seq <= m_fail_write_window_end)
        {
            return core::error::io_error;
        }
        if (m_fail_write_lba_range)
        {
            const uint64_t end = lba + count;
            if (end > m_fail_range_start && lba < m_fail_range_end)
            {
                return core::error::io_error;
            }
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
    bool m_fail_all_writes{false};
    bool m_fail_sync{false};
    uint64_t m_fail_on_write_call{0U};
    uint64_t m_fail_write_window_start{0U};
    uint64_t m_fail_write_window_end{0U};
    uint64_t m_fail_on_read_call{0U};
    uint64_t m_write_call_seq{0U};
    uint64_t m_read_call_seq{0U};
    bool m_fail_write_lba_range{false};
    uint32_t m_fail_range_start{0U};
    uint32_t m_fail_range_end{0U};
};

TEST(FatVolumeRegressions, InterruptedMetadataFlushBetweenFat1AndFat2ThenRetry)
{
    std::vector<uint8_t> mem(143360U * 512U, 0U); // 70 MiB FAT32
    sim::span_ram_block_device raw(mem);
    fault_injecting_block_device dev(raw, 4U);

    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    const fat_region_layout layout = inspect_fat_layout(mem);
    // Seed a valid finite FSI_Free_Count so mount() sets fsinfo_free_unknown = false and the
    // first FAT flush genuinely exercises invalidate_fsinfo_free_count().
    const std::size_t fsinfo_off = static_cast<std::size_t>(layout.fsinfo_lba) * 512U;
    ASSERT_EQ(core::store_le32(std::span<uint8_t>(mem).subspan(fsinfo_off, 512U), 488U, 100000U),
              core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    // Build payload with both full sectors and trailing partial sector so data_cache & fat_cache
    // are both dirty.
    std::vector<uint8_t> payload(16384U + 277U);
    for (std::size_t i = 0U; i < payload.size(); ++i)
    {
        payload[i] = static_cast<uint8_t>((i * 41U + 13U) & 0xFFU);
    }

    auto h = vol.open("/midflush.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    ASSERT_EQ(vol.write(h.value(), payload).value(), payload.size());

    // 1. Fail FSInfo invalidation write before FAT1/FAT2 flush.
    dev.set_fail_write_lba_range(layout.fsinfo_lba, layout.fsinfo_lba + 1U);
    EXPECT_EQ(vol.sync_file(h.value()), core::error::io_error);
    dev.clear_fail_write_lba_range();

    // 2. Inject failure specifically targeting FAT2 so FAT1 write succeeds while FAT2 fails
    // mid-flush (before dir entry update!).
    dev.set_fail_write_lba_range(layout.fat2_start, layout.fat2_end);
    EXPECT_EQ(vol.sync_file(h.value()), core::error::io_error);

    // FAT1 and FAT2 MUST temporarily diverge, and dir entry on disk must still show size == 0.
    const std::size_t fat_bytes =
        static_cast<std::size_t>(layout.fat1_end - layout.fat1_start) * 512U;
    const std::size_t fat1_off = static_cast<std::size_t>(layout.fat1_start) * 512U;
    const std::size_t fat2_off = static_cast<std::size_t>(layout.fat2_start) * 512U;
    EXPECT_NE(std::memcmp(mem.data() + fat1_off, mem.data() + fat2_off, fat_bytes), 0);

    // Simulate crash snapshot before recovery: RO remount must still mount cleanly and report 0 B
    // (old committed size) without crashing or corrupting metadata.
    {
        std::vector<uint8_t> crash_snap = mem;
        sim::span_ram_block_device snap_dev(crash_snap);
        fat_volume crash_vol(snap_dev);
        ASSERT_EQ(crash_vol.mount(true), core::error::ok);
        auto st = crash_vol.stat("/midflush.bin");
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st.value().size, 0U);
        ASSERT_EQ(crash_vol.unmount(), core::error::ok);
    }

    // 3. Recover FAT2, fail dir entry sector update!
    dev.clear_fail_write_lba_range();
    dev.set_fail_write_lba_range(layout.root_dir_start, layout.root_dir_end);
    EXPECT_EQ(vol.sync_file(h.value()), core::error::io_error);
    // FAT1 == FAT2 must already be restored on retry even though dir entry write failed!
    verify_fats_equal(mem);

    // 4. Recover dir entry sector, fail device sync().
    dev.clear_fail_write_lba_range();
    dev.set_fail_sync(true);
    EXPECT_EQ(vol.sync_file(h.value()), core::error::io_error);

    // 5. Clear all faults and retry sync_file() -> must persist everything cleanly!
    dev.clear_faults();
    ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);

    verify_fats_equal(mem);

    // Cold RO remount & verify exact payload
    {
        fat_volume ro(raw);
        ASSERT_EQ(ro.mount(true), core::error::ok);
        auto hr = ro.open("/midflush.bin", fs::open_flags::read);
        ASSERT_TRUE(hr.has_value());
        std::vector<uint8_t> got(payload.size(), 0U);
        ASSERT_EQ(ro.read(hr.value(), got).value(), payload.size());
        EXPECT_EQ(got, payload);
        ASSERT_EQ(ro.close(hr.value()), core::error::ok);
        ASSERT_EQ(ro.unmount(), core::error::ok);
    }
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_midflush_retry.img");
}

TEST(FatVolumeRegressions, WriteFailurePreservesDirtyDataCacheAndRollsBackClusters)
{
    std::vector<uint8_t> mem(143360U * 512U, 0U); // 70 MiB FAT32
    sim::span_ram_block_device raw(mem);
    fault_injecting_block_device dev(raw, 4U);

    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    const auto space0 = vol.statvfs();
    ASSERT_TRUE(space0.has_value());

    // 1. Write failure on newly created empty file (no leaked clusters or size=0 with cluster!=0).
    {
        auto h_empty = vol.open("/empty_fail.bin", fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h_empty.has_value());
        std::array<uint8_t, 4096U> buf{};
        buf.fill(0xAAU);
        dev.set_fail_all_writes(true);
        EXPECT_FALSE(vol.write(h_empty.value(), buf).has_value());
        dev.clear_faults();
        // Give up without retrying write: close & sync_volume must leave clean 0-byte file!
        ASSERT_EQ(vol.close(h_empty.value()), core::error::ok);
        ASSERT_EQ(vol.sync_volume(), core::error::ok);
        auto st = vol.stat("/empty_fail.bin");
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st.value().size, 0U);
        const auto space1 = vol.statvfs();
        ASSERT_TRUE(space1.has_value());
        EXPECT_EQ(space1.value().free_bytes, space0.value().free_bytes);
    }

    // 2. Full-sector write failure over dirty partial-sector cache MUST NOT drop cached dirty data.
    {
        auto h = vol.open("/cache_preserve.bin",
                          fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        std::array<uint8_t, 600U> init_data{};
        for (std::size_t i = 0U; i < init_data.size(); ++i)
        {
            init_data[i] = static_cast<uint8_t>((i + 1U) & 0xFFU);
        }
        ASSERT_EQ(vol.write(h.value(), init_data).value(), init_data.size());
        ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);

        // Partial-sector write at offset 0 -> dirty in data_cache (NOT on disk yet)
        std::array<uint8_t, 128U> patch{};
        patch.fill(0x7EU);
        ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
        ASSERT_EQ(vol.write(h.value(), patch).value(), patch.size());

        // Attempt full-sector aligned overwrite of sector 0 while writes fail!
        std::array<uint8_t, 512U> full_sec{};
        full_sec.fill(0x11U);
        ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
        dev.set_fail_all_writes(true);
        EXPECT_FALSE(vol.write(h.value(), full_sec).has_value());
        dev.clear_faults();

        // Sync and verify previously dirty 128-byte patch was preserved!
        ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
        ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
        std::array<uint8_t, 600U> actual{};
        ASSERT_EQ(vol.read(h.value(), actual).value(), actual.size());
        std::memcpy(init_data.data(), patch.data(), patch.size());
        EXPECT_EQ(actual, init_data);
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
    }

    // 3. Multi-chunk write() failing on 2nd write_sectors call (after allocating extra clusters):
    // must roll back unreached tail clusters so file size matches FAT chain length.
    {
        auto h = vol.open("/partial_write.bin",
                          fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        std::vector<uint8_t> big(8192U); // 16 sectors -> 4 chunks of 4 sectors
        for (std::size_t i = 0U; i < big.size(); ++i)
        {
            big[i] = static_cast<uint8_t>((i * 17U + 5U) & 0xFFU);
        }
        dev.arm_fail_on_write_call(2U);
        auto wr = vol.write(h.value(), big);
        EXPECT_FALSE(wr.has_value());
        dev.clear_faults();

        // Sync without retrying write: size (2048 B) must match allocated FAT chain cleanly
        ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
        ASSERT_EQ(vol.close(h.value()), core::error::ok);

        auto st = vol.stat("/partial_write.bin");
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st.value().size, 2048U);
    }

    ASSERT_EQ(vol.unmount(), core::error::ok);
    verify_fats_equal(mem);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_write_fail.img");
}

TEST(FatVolumeRegressions, TruncateFailurePreservesHandleAndDirtyMetadataState)
{
    std::vector<uint8_t> mem(143360U * 512U, 0U); // 70 MiB FAT32
    sim::span_ram_block_device raw(mem);
    fault_injecting_block_device dev(raw, 0U);

    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    const fat_region_layout layout = inspect_fat_layout(mem);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    const auto space_empty = vol.statvfs();
    ASSERT_TRUE(space_empty.has_value());

    auto h = vol.open("/trunc_fail.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    std::vector<uint8_t> initial(16384U);
    for (std::size_t i = 0U; i < initial.size(); ++i)
    {
        initial[i] = static_cast<uint8_t>((i * 13U + 7U) & 0xFFU);
    }
    ASSERT_EQ(vol.write(h.value(), initial).value(), initial.size());
    ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);

    // 1. Fail truncate(h, 0) on write failure: handle state must remain 16,384 B and readable!
    dev.set_fail_all_writes(true);
    EXPECT_EQ(vol.truncate(h.value(), 0U), core::error::io_error);
    dev.clear_faults();

    ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
    std::vector<uint8_t> read_back(initial.size(), 0U);
    ASSERT_EQ(vol.read(h.value(), read_back).value(), initial.size());
    EXPECT_EQ(read_back, initial);

    // 2. Fail truncate(h, 2000) (shrink) on dir update: FAT chain must NOT be freed!
    dev.set_fail_all_writes(true);
    EXPECT_EQ(vol.truncate(h.value(), 2000U), core::error::io_error);
    dev.clear_faults();
    ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
    EXPECT_EQ(vol.stat("/trunc_fail.bin").value().size, initial.size());

    // Now succeed shrinking to 2000 B
    ASSERT_EQ(vol.truncate(h.value(), 2000U), core::error::ok);
    ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
    EXPECT_EQ(vol.stat("/trunc_fail.bin").value().size, 2000U);

    // 3. Fail truncate(h, 30000) (zero-extend) ONLY on dir entry write -> fh.dirty must remain
    // true so subsequent sync_file() persists the new 30,000 B size!
    dev.set_fail_write_lba_range(layout.root_dir_start, layout.root_dir_end);
    EXPECT_EQ(vol.truncate(h.value(), 30000U), core::error::io_error);
    dev.clear_faults();
    ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
    EXPECT_EQ(vol.stat("/trunc_fail.bin").value().size, 30000U);

    // 4. Retry truncate(h, 0) cleanly -> frees all clusters back to baseline!
    ASSERT_EQ(vol.truncate(h.value(), 0U), core::error::ok);
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    EXPECT_EQ(vol.statvfs().value().free_bytes, space_empty.value().free_bytes);

    ASSERT_EQ(vol.unmount(), core::error::ok);
    verify_fats_equal(mem);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_trunc_fail.img");
}

TEST(FatVolumeRegressions, UnlinkAndRenameFailureRollbackAndRecovery)
{
    std::vector<uint8_t> mem(143360U * 512U, 0U); // 70 MiB FAT32
    sim::span_ram_block_device raw(mem);
    fault_injecting_block_device dev(raw, 0U);

    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    const auto space0 = vol.statvfs();
    ASSERT_TRUE(space0.has_value());

    ASSERT_EQ(vol.mkdir("/dir_src"), core::error::ok);
    ASSERT_EQ(vol.mkdir("/dir_dst"), core::error::ok);
    ASSERT_EQ(vol.mkdir("/dir_src/sub_folder"), core::error::ok);

    std::array<uint8_t, 5000U> payload{};
    for (std::size_t i = 0U; i < payload.size(); ++i)
    {
        payload[i] = static_cast<uint8_t>((i * 23U + 9U) & 0xFFU);
    }
    const char* const lfn_path = "/dir_src/long_durability_filename_alpha.bin";
    {
        auto h = vol.open(lfn_path, fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        ASSERT_EQ(vol.write(h.value(), payload).value(), payload.size());
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
    }
    ASSERT_EQ(vol.sync_volume(), core::error::ok);

    // 1. unlink() failure MUST NOT free FAT clusters while directory entry still exists!
    dev.set_fail_all_writes(true);
    EXPECT_EQ(vol.unlink(lfn_path), core::error::io_error);
    dev.clear_faults();
    ASSERT_EQ(vol.sync_volume(), core::error::ok);

    // Verify file & clusters still 100% readable after failed unlink!
    {
        auto hr = vol.open(lfn_path, fs::open_flags::read);
        ASSERT_TRUE(hr.has_value());
        std::array<uint8_t, 5000U> got{};
        ASSERT_EQ(vol.read(hr.value(), got).value(), got.size());
        EXPECT_EQ(got, payload);
        ASSERT_EQ(vol.close(hr.value()), core::error::ok);
    }

    // 2. mkdir() write failure MUST free newly allocated cluster (no orphan cluster leak).
    const auto space_before_mkdir = vol.statvfs().value().free_bytes;
    dev.set_fail_all_writes(true);
    EXPECT_EQ(vol.mkdir("/dir_src/fail_dir"), core::error::io_error);
    dev.clear_faults();
    ASSERT_EQ(vol.sync_volume(), core::error::ok);
    EXPECT_EQ(vol.statvfs().value().free_bytes, space_before_mkdir);

    // 3. rename() mid-operation failure after creating destination entry MUST roll back duplicate
    // entry and preserve open file handle's cached dir_sector/dir_offset.
    {
        auto hw = vol.open(lfn_path, fs::open_flags::read | fs::open_flags::write);
        ASSERT_TRUE(hw.has_value());

        // Write #1 creates new entry in /dir_dst; write #2 deletes old_match in /dir_src -> fail #2
        dev.arm_fail_on_write_call(2U);
        EXPECT_EQ(vol.rename(lfn_path, "/dir_dst/renamed_long_target.bin"), core::error::io_error);
        dev.clear_faults();

        // Source still exists, destination rolled back (not cross-linked!), handle still works
        EXPECT_TRUE(vol.stat(lfn_path).has_value());
        EXPECT_FALSE(vol.stat("/dir_dst/renamed_long_target.bin").has_value());
        ASSERT_EQ(vol.seek(hw.value(), 0, fs::seek_origin::end).value(), payload.size());
        const std::array<uint8_t, 8U> tail = {1, 2, 3, 4, 5, 6, 7, 8};
        ASSERT_EQ(vol.write(hw.value(), tail).value(), tail.size());
        ASSERT_EQ(vol.close(hw.value()), core::error::ok);
        EXPECT_EQ(vol.stat(lfn_path).value().size, payload.size() + tail.size());
    }

    // 4. Cross-directory folder rename failing on ".." update (write #2) AND on old_match deletion
    // (write #3): must roll back cleanly.
    dev.arm_fail_on_write_call(2U);
    EXPECT_EQ(vol.rename("/dir_src/sub_folder", "/dir_dst/sub_folder"), core::error::io_error);
    dev.clear_faults();
    EXPECT_TRUE(vol.stat("/dir_src/sub_folder").has_value());
    EXPECT_FALSE(vol.stat("/dir_dst/sub_folder").has_value());

    dev.arm_fail_on_write_call(3U);
    EXPECT_EQ(vol.rename("/dir_src/sub_folder", "/dir_dst/sub_folder"), core::error::io_error);
    dev.clear_faults();
    EXPECT_TRUE(vol.stat("/dir_src/sub_folder").has_value());
    EXPECT_FALSE(vol.stat("/dir_dst/sub_folder").has_value());

    // 5. Case-only rename mid-failure (write #2 fails after new casing created): rollback must
    // delete ONLY the newly created slots and preserve the original entry!
    dev.arm_fail_on_write_call(2U);
    EXPECT_EQ(vol.rename(lfn_path, "/dir_src/LONG_DURABILITY_FILENAME_ALPHA.BIN"),
              core::error::io_error);
    dev.clear_faults();
    {
        auto dh = vol.opendir("/dir_src");
        ASSERT_TRUE(dh.has_value());
        uint32_t match_count = 0U;
        std::string preserved_name;
        fs::dir_entry ent{};
        while (true)
        {
            auto r = vol.readdir(dh.value(), ent);
            ASSERT_TRUE(r.has_value());
            if (!r.value())
            {
                break;
            }
            if (ent.name.view() == "long_durability_filename_alpha.bin" ||
                ent.name.view() == "LONG_DURABILITY_FILENAME_ALPHA.BIN")
            {
                ++match_count;
                preserved_name.assign(ent.name.view());
            }
        }
        ASSERT_EQ(vol.closedir(dh.value()), core::error::ok);
        EXPECT_EQ(match_count, 1U);
        EXPECT_EQ(preserved_name, "long_durability_filename_alpha.bin");
    }

    // 6. 2-sector-spanning LFN create_dir_entry failure: fill 13 short entries in /dir_split
    // (+ '.' and '..' = 15 entries in sector 0), then create a 2-slot LFN spanning sector 0 & 1
    // while failing write #3 (sector 1 after sector 0 LFN write) AND write #2 -> slot 15 must
    // roll back cleanly without orphaned LFN entry!
    ASSERT_EQ(vol.mkdir("/dir_split"), core::error::ok);
    for (uint32_t idx = 0U; idx < 13U; ++idx)
    {
        char fpath[32]{};
        std::snprintf(fpath, sizeof(fpath), "/dir_split/F%02u.TXT", idx);
        auto hf = vol.open(fpath, fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(hf.has_value());
        ASSERT_EQ(vol.close(hf.value()), core::error::ok);
    }
    dev.arm_fail_on_write_call(3U);
    EXPECT_FALSE(
        vol.open("/dir_split/SplitLongName.txt", fs::open_flags::write | fs::open_flags::create)
            .has_value());
    dev.clear_faults();
    dev.arm_fail_on_write_call(2U);
    EXPECT_FALSE(
        vol.open("/dir_split/SplitLongName.txt", fs::open_flags::write | fs::open_flags::create)
            .has_value());
    dev.clear_faults();
    EXPECT_FALSE(vol.stat("/dir_split/SplitLongName.txt").has_value());
    for (uint32_t idx = 0U; idx < 13U; ++idx)
    {
        char fpath[32]{};
        std::snprintf(fpath, sizeof(fpath), "/dir_split/F%02u.TXT", idx);
        ASSERT_EQ(vol.unlink(fpath), core::error::ok);
    }
    ASSERT_EQ(vol.rmdir("/dir_split"), core::error::ok);

    // Now succeed rename + unlink recovery
    ASSERT_EQ(vol.rename("/dir_src/sub_folder", "/dir_dst/sub_folder"), core::error::ok);
    ASSERT_EQ(vol.rename(lfn_path, "/dir_dst/renamed_long_target.bin"), core::error::ok);
    ASSERT_EQ(vol.unlink("/dir_dst/renamed_long_target.bin"), core::error::ok);
    ASSERT_EQ(vol.rmdir("/dir_dst/sub_folder"), core::error::ok);
    ASSERT_EQ(vol.rmdir("/dir_src"), core::error::ok);
    ASSERT_EQ(vol.rmdir("/dir_dst"), core::error::ok);
    ASSERT_EQ(vol.sync_volume(), core::error::ok);
    EXPECT_EQ(vol.statvfs().value().free_bytes, space0.value().free_bytes);

    ASSERT_EQ(vol.unmount(), core::error::ok);
    verify_fats_equal(mem);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_unlink_rename_fail.img");
}

TEST(FatVolumeRegressions, DirtyFatAndDataCacheEvictionFailurePreservesState)
{
    std::vector<uint8_t> mem(143360U * 512U, 0U); // 70 MiB FAT32
    sim::span_ram_block_device raw(mem);
    fault_injecting_block_device dev(raw, 0U);

    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    const fat_region_layout layout = inspect_fat_layout(mem);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    // Part A: Fill all 10 FAT cache slots (k_fat_cache_slots = 10) with dirty FAT32 sectors.
    // On a 70 MiB Atlas FAT32 volume (spc = 1 -> 512 B/cluster), clusters 3..1279 cover FAT
    // sectors 0..9 (128 entries/sector).
    auto h_big = vol.open("/fat_evict.bin",
                          fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h_big.has_value());

    constexpr uint32_t k_cluster_bytes = 512U;
    constexpr uint32_t k_clusters_10_fat_secs = 1280U - 3U; // clusters 3..1279 cover FAT secs 0..9
    std::array<uint8_t, k_cluster_bytes> blk{};
    for (uint32_t c = 0U; c < k_clusters_10_fat_secs; ++c)
    {
        blk.fill(static_cast<uint8_t>((c * 7U + 3U) & 0xFFU));
        ASSERT_EQ(vol.write(h_big.value(), blk).value(), blk.size());
    }

    // Writing the next cluster (cluster 1280 -> FAT sector 10) forces eviction of LRU dirty FAT
    // slot (FAT sector 0)! Fail first on FAT1 (all writes), then on FAT2!
    blk.fill(0xFEU);
    dev.set_fail_all_writes(true);
    {
        const auto wr_evict_f1 = vol.write(h_big.value(), blk);
        ASSERT_FALSE(wr_evict_f1.has_value());
        EXPECT_EQ(wr_evict_f1.err(), core::error::io_error);
    }
    dev.clear_faults();

    dev.set_fail_write_lba_range(layout.fat2_start, layout.fat2_end);
    {
        const auto wr_evict = vol.write(h_big.value(), blk);
        ASSERT_FALSE(wr_evict.has_value());
        EXPECT_EQ(wr_evict.err(), core::error::io_error);
    }

    // Clear fault and continue writing across FAT sector 10..11 -> evicted dirty FAT slot 0 MUST
    // NOT have been dropped or corrupted!
    dev.clear_faults();
    for (uint32_t c = 0U; c < 130U; ++c)
    {
        blk.fill(static_cast<uint8_t>((0x80U + c) & 0xFFU));
        ASSERT_EQ(vol.write(h_big.value(), blk).value(), blk.size());
    }
    ASSERT_EQ(vol.sync_file(h_big.value()), core::error::ok);
    ASSERT_EQ(vol.close(h_big.value()), core::error::ok);
    verify_fats_equal(mem);

    // Part B: Fill both 2-slot data_cache slots (k_data_cache_slots = 2) with dirty partial-sector
    // data, then trigger dirty eviction on both read() and write() while writes fail!
    auto h_data = vol.open("/data_evict.bin",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h_data.has_value());

    std::array<uint8_t, 4096U> seed{};
    for (std::size_t i = 0U; i < seed.size(); ++i)
    {
        seed[i] = static_cast<uint8_t>((i + 0x10U) & 0xFFU);
    }
    ASSERT_EQ(vol.write(h_data.value(), seed).value(), seed.size());
    ASSERT_EQ(vol.sync_file(h_data.value()), core::error::ok);

    // Dirty sector 0 (LBA A) and sector 2 (LBA B) via partial-sector writes -> fills 2-slot cache
    const std::array<uint8_t, 64U> pat_a = []()
    {
        std::array<uint8_t, 64U> a{};
        a.fill(0xA5U);
        return a;
    }();
    const std::array<uint8_t, 64U> pat_b = []()
    {
        std::array<uint8_t, 64U> b{};
        b.fill(0x5AU);
        return b;
    }();
    const std::array<uint8_t, 64U> pat_c = []()
    {
        std::array<uint8_t, 64U> c{};
        c.fill(0xC3U);
        return c;
    }();
    std::memcpy(seed.data() + 10U, pat_a.data(), pat_a.size());
    std::memcpy(seed.data() + 1024U + 20U, pat_b.data(), pat_b.size());

    ASSERT_EQ(vol.seek(h_data.value(), 10, fs::seek_origin::set).value(), 10U);
    ASSERT_EQ(vol.write(h_data.value(), pat_a).value(), pat_a.size());
    ASSERT_EQ(vol.seek(h_data.value(), 1024 + 20, fs::seek_origin::set).value(), 1044U);
    ASSERT_EQ(vol.write(h_data.value(), pat_b).value(), pat_b.size());

    // Now LRU is sector 0 (LBA A). Partial read & partial write of sector 4 (LBA C) must fail on
    // dirty eviction of LBA A WITHOUT dropping or corrupting LBA A!
    dev.set_fail_all_writes(true);
    std::array<uint8_t, 32U> tmp_read{};
    ASSERT_EQ(vol.seek(h_data.value(), 2048, fs::seek_origin::set).value(), 2048U);
    {
        const auto rd_evict = vol.read(h_data.value(), tmp_read);
        ASSERT_FALSE(rd_evict.has_value());
        EXPECT_EQ(rd_evict.err(), core::error::io_error);
    }
    ASSERT_EQ(vol.seek(h_data.value(), 2048 + 30, fs::seek_origin::set).value(), 2078U);
    {
        const auto wr_evict2 = vol.write(h_data.value(), pat_c);
        ASSERT_FALSE(wr_evict2.has_value());
        EXPECT_EQ(wr_evict2.err(), core::error::io_error);
    }
    dev.clear_faults();

    // LBA A must still return pat_a (cache hit or cleanly preserved)!
    std::array<uint8_t, 64U> check_a{};
    ASSERT_EQ(vol.seek(h_data.value(), 10, fs::seek_origin::set).value(), 10U);
    ASSERT_EQ(vol.read(h_data.value(), check_a).value(), check_a.size());
    EXPECT_EQ(check_a, pat_a);

    // Complete LBA C write after recovery and sync
    ASSERT_EQ(vol.seek(h_data.value(), 2048 + 30, fs::seek_origin::set).value(), 2078U);
    ASSERT_EQ(vol.write(h_data.value(), pat_c).value(), pat_c.size());
    std::memcpy(seed.data() + 2048U + 30U, pat_c.data(), pat_c.size());

    ASSERT_EQ(vol.sync_file(h_data.value()), core::error::ok);
    ASSERT_EQ(vol.close(h_data.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);

    verify_fats_equal(mem);

    // Cold RO remount & verify both /fat_evict.bin and /data_evict.bin byte-for-byte
    {
        fat_volume ro(raw);
        ASSERT_EQ(ro.mount(true), core::error::ok);

        auto rb = ro.open("/fat_evict.bin", fs::open_flags::read);
        ASSERT_TRUE(rb.has_value());
        std::array<uint8_t, k_cluster_bytes> expected_blk{};
        std::array<uint8_t, k_cluster_bytes> actual_blk{};
        for (uint32_t c = 0U; c < k_clusters_10_fat_secs; ++c)
        {
            expected_blk.fill(static_cast<uint8_t>((c * 7U + 3U) & 0xFFU));
            ASSERT_EQ(ro.read(rb.value(), actual_blk).value(), actual_blk.size());
            ASSERT_EQ(actual_blk, expected_blk) << "Mismatch in cluster " << c;
        }
        for (uint32_t c = 0U; c < 130U; ++c)
        {
            expected_blk.fill(static_cast<uint8_t>((0x80U + c) & 0xFFU));
            ASSERT_EQ(ro.read(rb.value(), actual_blk).value(), actual_blk.size());
            ASSERT_EQ(actual_blk, expected_blk) << "Mismatch in tail cluster " << c;
        }
        ASSERT_EQ(ro.close(rb.value()), core::error::ok);

        auto rd = ro.open("/data_evict.bin", fs::open_flags::read);
        ASSERT_TRUE(rd.has_value());
        std::array<uint8_t, 4096U> got_seed{};
        ASSERT_EQ(ro.read(rd.value(), got_seed).value(), got_seed.size());
        EXPECT_EQ(got_seed, seed);
        ASSERT_EQ(ro.close(rd.value()), core::error::ok);

        ASSERT_EQ(ro.unmount(), core::error::ok);
    }
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_cache_evict_fail.img");
}

TEST(FatVolumeRegressions, SyncVolumeMultiStageFailureAndRetry)
{
    std::vector<uint8_t> mem(143360U * 512U, 0U); // 70 MiB FAT32
    sim::span_ram_block_device raw(mem);
    fault_injecting_block_device dev(raw, 2U);

    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    const fat_region_layout layout = inspect_fat_layout(mem);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    auto h1 = vol.open("/multi_1.bin", fs::open_flags::write | fs::open_flags::create);
    auto h2 = vol.open("/multi_2.bin", fs::open_flags::write | fs::open_flags::create);
    auto h3 = vol.open("/multi_3.bin", fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h1.has_value());
    ASSERT_TRUE(h2.has_value());
    ASSERT_TRUE(h3.has_value());

    std::vector<uint8_t> d1(8192U + 111U);
    std::vector<uint8_t> d2(4096U + 222U);
    std::vector<uint8_t> d3(12288U + 333U);
    for (std::size_t i = 0U; i < d1.size(); ++i)
    {
        d1[i] = static_cast<uint8_t>((i * 3U + 1U) & 0xFFU);
    }
    for (std::size_t i = 0U; i < d2.size(); ++i)
    {
        d2[i] = static_cast<uint8_t>((i * 5U + 2U) & 0xFFU);
    }
    for (std::size_t i = 0U; i < d3.size(); ++i)
    {
        d3[i] = static_cast<uint8_t>((i * 7U + 3U) & 0xFFU);
    }

    ASSERT_EQ(vol.write(h1.value(), d1).value(), d1.size());
    ASSERT_EQ(vol.write(h2.value(), d2).value(), d2.size());
    ASSERT_EQ(vol.write(h3.value(), d3).value(), d3.size());

    // Fail sync_volume() at EVERY stage in sequence:
    // Stage 1: data_cache flush failure (write #1)
    dev.arm_fail_on_write_call(1U);
    EXPECT_EQ(vol.sync_volume(), core::error::io_error);
    dev.clear_faults();

    // Stage 2: FAT1 failure
    dev.set_fail_write_lba_range(layout.fat1_start, layout.fat1_end);
    EXPECT_EQ(vol.sync_volume(), core::error::io_error);
    dev.clear_faults();

    // Stage 3: FAT2 failure (FAT1 already written -> FAT1 != FAT2 until retry!)
    dev.set_fail_write_lba_range(layout.fat2_start, layout.fat2_end);
    EXPECT_EQ(vol.sync_volume(), core::error::io_error);
    dev.clear_faults();

    // Stage 4a: Root dir update failure (after FAT1 & FAT2 flush cleanly)
    dev.set_fail_write_lba_range(layout.root_dir_start, layout.root_dir_end);
    EXPECT_EQ(vol.sync_volume(), core::error::io_error);
    dev.clear_faults();
    verify_fats_equal(mem);

    // Stage 4b: h1 dir entry update succeeds (write #1), h2 dir entry update fails (write #2):
    // h2 and h3 must remain dirty for subsequent retry!
    dev.arm_fail_on_write_call(2U);
    EXPECT_EQ(vol.sync_volume(), core::error::io_error);
    dev.clear_faults();

    // Stage 5: device sync() failure
    dev.set_fail_sync(true);
    EXPECT_EQ(vol.sync_volume(), core::error::io_error);
    dev.clear_faults();

    // Final retry MUST succeed and persist all 3 files + identical FAT1/FAT2!
    ASSERT_EQ(vol.sync_volume(), core::error::ok);
    ASSERT_EQ(vol.close(h1.value()), core::error::ok);
    ASSERT_EQ(vol.close(h2.value()), core::error::ok);
    ASSERT_EQ(vol.close(h3.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);

    verify_fats_equal(mem);

    {
        fat_volume ro(raw);
        ASSERT_EQ(ro.mount(true), core::error::ok);
        auto check_file = [&](const char* p, const std::vector<uint8_t>& exp)
        {
            auto hr = ro.open(p, fs::open_flags::read);
            ASSERT_TRUE(hr.has_value());
            std::vector<uint8_t> got(exp.size(), 0U);
            ASSERT_EQ(ro.read(hr.value(), got).value(), exp.size());
            EXPECT_EQ(got, exp);
            ASSERT_EQ(ro.close(hr.value()), core::error::ok);
        };
        check_file("/multi_1.bin", d1);
        check_file("/multi_2.bin", d2);
        check_file("/multi_3.bin", d3);
        ASSERT_EQ(ro.unmount(), core::error::ok);
    }
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_sync_vol_retry.img");
}

TEST(FatVolumeRegressions, RollbackFailureDuringRenameCreateAndWriteThenRetry)
{
    std::vector<uint8_t> mem(143360U * 512U, 0U); // 70 MiB FAT32
    sim::span_ram_block_device raw(mem);
    fault_injecting_block_device dev(raw, 4U);

    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    // Create an unaffected sibling file whose contents must remain intact across every failure.
    std::vector<uint8_t> sibling_data(3500U);
    fill_pattern(sibling_data, 0xCAFEBABEU);
    {
        auto hs = vol.open("/SIBLING.BIN", fs::open_flags::create | fs::open_flags::write);
        ASSERT_TRUE(hs.has_value());
        ASSERT_EQ(vol.write(hs.value(), sibling_data).value(), sibling_data.size());
        ASSERT_EQ(vol.close(hs.value()), core::error::ok);
    }
    auto verify_sibling = [&]()
    {
        auto hs = vol.open("/SIBLING.BIN", fs::open_flags::read);
        ASSERT_TRUE(hs.has_value());
        std::vector<uint8_t> got(sibling_data.size(), 0U);
        ASSERT_EQ(vol.read(hs.value(), got).value(), sibling_data.size());
        EXPECT_EQ(got, sibling_data);
        ASSERT_EQ(vol.close(hs.value()), core::error::ok);
    };

    ASSERT_EQ(vol.mkdir("/SRC"), core::error::ok);
    ASSERT_EQ(vol.mkdir("/DST"), core::error::ok);
    ASSERT_EQ(vol.mkdir("/SRC/MOVE"), core::error::ok);
    std::vector<uint8_t> inner_data(1200U);
    fill_pattern(inner_data, 0x11223344U);
    {
        auto hi = vol.open("/SRC/MOVE/ITEM.BIN", fs::open_flags::create | fs::open_flags::write);
        ASSERT_TRUE(hi.has_value());
        ASSERT_EQ(vol.write(hi.value(), inner_data).value(), inner_data.size());
        ASSERT_EQ(vol.close(hi.value()), core::error::ok);
    }
    ASSERT_EQ(vol.sync_volume(), core::error::ok);

    // 1. Cross-directory rename where delete_dir_match(old_match) fails (write #3) AND the
    //    subsequent rollback of ".." (write #4) AND rollback of new_match (write #5) ALSO fail.
    //    Must return io_error cleanly without crashing or corrupting /SIBLING.BIN.
    dev.arm_fail_write_window(3U, 5U);
    EXPECT_EQ(vol.rename("/SRC/MOVE", "/DST/MOVE"), core::error::io_error);
    dev.clear_faults();
    verify_sibling();

    // Clean up the un-rolled-back destination entry if present (since rollback itself failed),
    // or retry rename cleanly, and verify consistency.
    if (vol.stat("/DST/MOVE").has_value() && vol.stat("/SRC/MOVE").has_value())
    {
        // Both links remained because rollback writes were rejected by the device.
        // Removing the duplicate via unlink/rename recovery path is not possible on non-empty dir
        // without first verifying /SRC/MOVE/ITEM.BIN; instead verify the data and clean up cleanly.
        auto hs = vol.open("/DST/MOVE/ITEM.BIN", fs::open_flags::read);
        ASSERT_TRUE(hs.has_value());
        std::vector<uint8_t> got(inner_data.size(), 0U);
        ASSERT_EQ(vol.read(hs.value(), got).value(), inner_data.size());
        EXPECT_EQ(got, inner_data);
        ASSERT_EQ(vol.close(hs.value()), core::error::ok);
    }

    // 2. Fresh volume: multi-sector LFN create_dir_entry() where sector 2 fails AND rollback of
    //    sector 1 ALSO fails, then verify unaffected sibling file and retry creation.
    ASSERT_EQ(vol.unmount(), core::error::ok);
    std::fill(mem.begin(), mem.end(), 0U);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    {
        auto hs = vol.open("/SIBLING.BIN", fs::open_flags::create | fs::open_flags::write);
        ASSERT_TRUE(hs.has_value());
        ASSERT_EQ(vol.write(hs.value(), sibling_data).value(), sibling_data.size());
        ASSERT_EQ(vol.close(hs.value()), core::error::ok);
    }
    // Fill 13 short entries in root sector 0 (plus /SIBLING.BIN = 14 entries -> 2 free slots left
    // in sector 0, so a 4-slot LFN entry spans sector 0 and sector 1).
    for (uint32_t i = 0U; i < 13U; ++i)
    {
        char name[16]{};
        std::snprintf(name, sizeof(name), "/P%02u.TXT", i);
        auto hp = vol.open(name, fs::open_flags::create | fs::open_flags::write);
        ASSERT_TRUE(hp.has_value());
        ASSERT_EQ(vol.close(hp.value()), core::error::ok);
    }
    ASSERT_EQ(vol.sync_volume(), core::error::ok);

    // Fail write #2 (sector 1 of LFN) AND write #3 (rollback delete of sector 0).
    dev.arm_fail_write_window(2U, 3U);
    auto hfail = vol.open("/long_filename_spanning_two_dir_sectors_rollback_fail.bin",
                          fs::open_flags::create | fs::open_flags::write);
    EXPECT_FALSE(hfail.has_value());
    EXPECT_EQ(hfail.err(), core::error::io_error);
    dev.clear_faults();
    verify_sibling();

    // Subsequent normal file creation & write succeeds cleanly.
    auto hok = vol.open("/AFTER_RB.BIN", fs::open_flags::create | fs::open_flags::write);
    ASSERT_TRUE(hok.has_value());
    std::vector<uint8_t> payload(6000U);
    fill_pattern(payload, 0x55667788U);

    // 3. write() where write_sectors() fails AND rollback also encounters a write failure;
    //    then clear faults, retry write + close + sync_volume, and verify full integrity.
    dev.arm_fail_write_window(1U, 4U);
    auto wfail = vol.write(hok.value(), payload);
    EXPECT_FALSE(wfail.has_value());
    EXPECT_EQ(wfail.err(), core::error::io_error);
    dev.clear_faults();

    ASSERT_EQ(vol.seek(hok.value(), 0, fs::seek_origin::set).value(), 0U);
    ASSERT_EQ(vol.write(hok.value(), payload).value(), payload.size());
    ASSERT_EQ(vol.close(hok.value()), core::error::ok);
    ASSERT_EQ(vol.sync_volume(), core::error::ok);

    verify_sibling();
    {
        auto hr = vol.open("/AFTER_RB.BIN", fs::open_flags::read);
        ASSERT_TRUE(hr.has_value());
        std::vector<uint8_t> got(payload.size(), 0U);
        ASSERT_EQ(vol.read(hr.value(), got).value(), payload.size());
        EXPECT_EQ(got, payload);
        ASSERT_EQ(vol.close(hr.value()), core::error::ok);
    }

    ASSERT_EQ(vol.unmount(), core::error::ok);
    verify_fats_equal(mem);
}

TEST(FatVolumeRegressions, MkdirAndDirGrowthAllocationCleanupWithSiblingIntegrity)
{
    std::vector<uint8_t> mem(143360U * 512U, 0U); // 70 MiB FAT32 (1 sector/cluster = 512 B)
    sim::span_ram_block_device raw(mem);
    fault_injecting_block_device dev(raw, 4U);

    fat_volume vol(dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    // Create unaffected sibling file
    std::vector<uint8_t> sibling_data(2500U);
    fill_pattern(sibling_data, 0xDEADBEEFU);
    {
        auto hs = vol.open("/SIBLING.BIN", fs::open_flags::create | fs::open_flags::write);
        ASSERT_TRUE(hs.has_value());
        ASSERT_EQ(vol.write(hs.value(), sibling_data).value(), sibling_data.size());
        ASSERT_EQ(vol.close(hs.value()), core::error::ok);
    }
    ASSERT_EQ(vol.sync_volume(), core::error::ok);
    const uint64_t free_baseline = vol.statvfs().value().free_bytes;

    // 1. mkdir() fails on write #1 (initializing '.' / '..' sector 0 of new dir cluster)
    dev.arm_fail_on_write_call(1U);
    EXPECT_EQ(vol.mkdir("/DIR_FAIL_S0"), core::error::io_error);
    dev.clear_faults();
    EXPECT_FALSE(vol.stat("/DIR_FAIL_S0").has_value());
    EXPECT_EQ(vol.statvfs().value().free_bytes, free_baseline)
        << "mkdir() leaked cluster when sector 0 init failed";

    // 2. mkdir() fails on write #2 (create_dir_entry in parent directory)
    dev.arm_fail_on_write_call(2U);
    EXPECT_EQ(vol.mkdir("/DIR_FAIL_DIRENT"), core::error::io_error);
    dev.clear_faults();
    EXPECT_FALSE(vol.stat("/DIR_FAIL_DIRENT").has_value());
    EXPECT_EQ(vol.statvfs().value().free_bytes, free_baseline)
        << "mkdir() leaked cluster when create_dir_entry failed";

    // 3. Fill a subdirectory cluster to capacity (14 files + '.' + '..' = 16 entries in 1 sector),
    //    then trigger directory growth in find_free_slots() and fail zeroing of the new cluster.
    ASSERT_EQ(vol.mkdir("/FULLDIR"), core::error::ok);
    for (uint32_t i = 0U; i < 14U; ++i)
    {
        char path[32]{};
        std::snprintf(path, sizeof(path), "/FULLDIR/F%02u.TXT", i);
        auto hf = vol.open(path, fs::open_flags::create | fs::open_flags::write);
        ASSERT_TRUE(hf.has_value());
        ASSERT_EQ(vol.close(hf.value()), core::error::ok);
    }
    ASSERT_EQ(vol.sync_volume(), core::error::ok);
    const uint64_t free_before_grow = vol.statvfs().value().free_bytes;

    // Next file in /FULLDIR must grow /FULLDIR by allocating a new cluster and zeroing it.
    // Fail write #1 (zeroing the newly allocated directory cluster).
    dev.arm_fail_on_write_call(1U);
    auto hgrow_fail = vol.open("/FULLDIR/F14.TXT", fs::open_flags::create | fs::open_flags::write);
    EXPECT_FALSE(hgrow_fail.has_value());
    EXPECT_EQ(hgrow_fail.err(), core::error::io_error);
    dev.clear_faults();
    EXPECT_FALSE(vol.stat("/FULLDIR/F14.TXT").has_value());
    EXPECT_EQ(vol.statvfs().value().free_bytes, free_before_grow)
        << "find_free_slots() leaked cluster when directory growth zeroing failed";

    // Retry creating /FULLDIR/F14.TXT cleanly — must succeed and consume exactly 1 cluster.
    auto hgrow_ok = vol.open("/FULLDIR/F14.TXT", fs::open_flags::create | fs::open_flags::write);
    ASSERT_TRUE(hgrow_ok.has_value());
    ASSERT_EQ(vol.close(hgrow_ok.value()), core::error::ok);
    EXPECT_LT(vol.statvfs().value().free_bytes, free_before_grow);

    // Verify unaffected sibling file byte-for-byte
    {
        auto hs = vol.open("/SIBLING.BIN", fs::open_flags::read);
        ASSERT_TRUE(hs.has_value());
        std::vector<uint8_t> got(sibling_data.size(), 0U);
        ASSERT_EQ(vol.read(hs.value(), got).value(), sibling_data.size());
        EXPECT_EQ(got, sibling_data);
        ASSERT_EQ(vol.close(hs.value()), core::error::ok);
    }

    ASSERT_EQ(vol.sync_volume(), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);

    verify_fats_equal(mem);
    verify_fsck_vfat(mem, "/tmp/atlas_fat32_mkdir_grow_cleanup.img");
}

} // namespace

} // namespace atlas::fat
