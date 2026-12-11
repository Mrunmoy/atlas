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

struct fat_layout_ranges
{
    bool valid{false};
    uint32_t resvd_end{0U};
    uint32_t fat1_start{0U};
    uint32_t fat1_end{0U};
    uint32_t fat2_start{0U};
    uint32_t fat2_end{0U};
    uint32_t dir_start{0U};
    uint32_t dir_end{0U};
    uint32_t data_start{0U};
};

struct io_profile_stats
{
    uint64_t read_calls{0U};
    uint64_t single_read_calls{0U};
    uint64_t multi_read_calls{0U};
    uint64_t read_sectors{0U};
    uint32_t max_read_sectors{0U};

    uint64_t write_calls{0U};
    uint64_t single_write_calls{0U};
    uint64_t multi_write_calls{0U};
    uint64_t write_sectors{0U};
    uint32_t max_write_sectors{0U};

    uint64_t sync_calls{0U};

    uint64_t rsvd_read_sectors{0U};
    uint64_t rsvd_write_sectors{0U};
    uint64_t fat1_read_sectors{0U};
    uint64_t fat1_write_sectors{0U};
    uint64_t fat2_read_sectors{0U};
    uint64_t fat2_write_sectors{0U};
    uint64_t dir_read_sectors{0U};
    uint64_t dir_write_sectors{0U};
    uint64_t data_read_sectors{0U};
    uint64_t data_write_sectors{0U};

    [[nodiscard]] double avg_read_sectors() const noexcept
    {
        return read_calls == 0U
                   ? 0.0
                   : static_cast<double>(read_sectors) / static_cast<double>(read_calls);
    }

    [[nodiscard]] double avg_write_sectors() const noexcept
    {
        return write_calls == 0U
                   ? 0.0
                   : static_cast<double>(write_sectors) / static_cast<double>(write_calls);
    }

    [[nodiscard]] double read_amp(uint64_t logical_bytes) const noexcept
    {
        return logical_bytes == 0U ? 0.0
                                   : (static_cast<double>(read_sectors) * 512.0) /
                                         static_cast<double>(logical_bytes);
    }

    [[nodiscard]] double write_amp(uint64_t logical_bytes) const noexcept
    {
        return logical_bytes == 0U ? 0.0
                                   : (static_cast<double>(write_sectors) * 512.0) /
                                         static_cast<double>(logical_bytes);
    }
};

class profiling_block_device final : public block::block_device
{
public:
    explicit profiling_block_device(block::block_device& inner) noexcept
        : m_inner(inner)
    {
    }

    void reset_stats() noexcept
    {
        m_stats = io_profile_stats{};
    }

    bool parse_fat_layout_from_bpb() noexcept
    {
        std::array<uint8_t, 512U> bpb{};
        if (m_inner.read_sectors(0U, 1U, bpb) != core::error::ok)
        {
            return false;
        }
        if (bpb[510] != 0x55U || bpb[511] != 0xAAU)
        {
            return false;
        }
        const uint8_t spc = bpb[13];
        const uint16_t rsvd = core::read_le16_unchecked(bpb.data() + 14U);
        const uint8_t nfats = bpb[16];
        const uint16_t root_ents = core::read_le16_unchecked(bpb.data() + 17U);
        const uint16_t fsz16 = core::read_le16_unchecked(bpb.data() + 22U);
        const uint32_t fsz32 = core::read_le32_unchecked(bpb.data() + 36U);
        const uint32_t fat_sz = (fsz16 != 0U) ? static_cast<uint32_t>(fsz16) : fsz32;
        const uint32_t root_secs = ((static_cast<uint32_t>(root_ents) * 32U) + 511U) / 512U;

        m_layout.resvd_end = rsvd;
        m_layout.fat1_start = rsvd;
        m_layout.fat1_end = rsvd + fat_sz;
        m_layout.fat2_start = (nfats > 1U) ? m_layout.fat1_end : m_layout.fat1_end;
        m_layout.fat2_end = (nfats > 1U) ? (m_layout.fat2_start + fat_sz) : m_layout.fat1_end;

        const uint32_t after_fats = rsvd + (static_cast<uint32_t>(nfats) * fat_sz);
        if (root_secs > 0U)
        {
            m_layout.dir_start = after_fats;
            m_layout.dir_end = after_fats + root_secs;
            m_layout.data_start = m_layout.dir_end;
        }
        else
        {
            const uint32_t root_clus = core::read_le32_unchecked(bpb.data() + 44U);
            const uint32_t root_sec = after_fats + ((root_clus - 2U) * static_cast<uint32_t>(spc));
            m_layout.dir_start = root_sec;
            m_layout.dir_end = root_sec + static_cast<uint32_t>(spc);
            m_layout.data_start = after_fats;
        }
        m_layout.valid = true;
        return true;
    }

    [[nodiscard]] const io_profile_stats& stats() const noexcept
    {
        return m_stats;
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        return m_inner.info();
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_inner.is_present();
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba, uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        const core::error err = m_inner.read_sectors(lba, count, out);
        if (err == core::error::ok && count > 0U)
        {
            ++m_stats.read_calls;
            if (count == 1U)
            {
                ++m_stats.single_read_calls;
            }
            else
            {
                ++m_stats.multi_read_calls;
            }
            m_stats.read_sectors += count;
            if (count > m_stats.max_read_sectors)
            {
                m_stats.max_read_sectors = count;
            }
            classify_range(lba, count, true);
        }
        return err;
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba, uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        const core::error err = m_inner.write_sectors(lba, count, data);
        if (err == core::error::ok && count > 0U)
        {
            ++m_stats.write_calls;
            if (count == 1U)
            {
                ++m_stats.single_write_calls;
            }
            else
            {
                ++m_stats.multi_write_calls;
            }
            m_stats.write_sectors += count;
            if (count > m_stats.max_write_sectors)
            {
                m_stats.max_write_sectors = count;
            }
            classify_range(lba, count, false);
        }
        return err;
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        ++m_stats.sync_calls;
        return m_inner.sync();
    }

private:
    void classify_range(uint64_t lba, uint32_t count, bool is_read) noexcept
    {
        if (!m_layout.valid)
        {
            return;
        }
        for (uint32_t i = 0U; i < count; ++i)
        {
            const uint64_t s = lba + i;
            if (s < m_layout.resvd_end)
            {
                is_read ? ++m_stats.rsvd_read_sectors : ++m_stats.rsvd_write_sectors;
            }
            else if (s >= m_layout.fat1_start && s < m_layout.fat1_end)
            {
                is_read ? ++m_stats.fat1_read_sectors : ++m_stats.fat1_write_sectors;
            }
            else if (s >= m_layout.fat2_start && s < m_layout.fat2_end)
            {
                is_read ? ++m_stats.fat2_read_sectors : ++m_stats.fat2_write_sectors;
            }
            else if (s >= m_layout.dir_start && s < m_layout.dir_end)
            {
                is_read ? ++m_stats.dir_read_sectors : ++m_stats.dir_write_sectors;
            }
            else
            {
                is_read ? ++m_stats.data_read_sectors : ++m_stats.data_write_sectors;
            }
        }
    }

    block::block_device& m_inner;
    fat_layout_ranges m_layout{};
    io_profile_stats m_stats{};
};

void print_profile_report(const char* label, const io_profile_stats& st,
                          uint64_t logical_bytes) noexcept
{
    std::printf(
        "\n[FAT32 PROFILE] %s (logical=%llu B = %.2f MiB)\n"
        "  sizeof(fat_volume) = %zu B\n"
        "  READ : calls=%llu (single=%llu multi=%llu max=%u avg_xfer=%.2f sec) sectors=%llu "
        "(%.2f MiB) read_amp=%.3fx\n"
        "  WRITE: calls=%llu (single=%llu multi=%llu max=%u avg_xfer=%.2f sec) sectors=%llu "
        "(%.2f MiB) write_amp=%.3fx\n"
        "  SYNC : calls=%llu\n"
        "  BREAKDOWN (R/W sectors): RSVD=%llu/%llu FAT1=%llu/%llu FAT2=%llu/%llu DIR=%llu/%llu "
        "DATA=%llu/%llu\n",
        label, static_cast<unsigned long long>(logical_bytes),
        static_cast<double>(logical_bytes) / (1024.0 * 1024.0), sizeof(fat_volume),
        static_cast<unsigned long long>(st.read_calls),
        static_cast<unsigned long long>(st.single_read_calls),
        static_cast<unsigned long long>(st.multi_read_calls), st.max_read_sectors,
        st.avg_read_sectors(), static_cast<unsigned long long>(st.read_sectors),
        (static_cast<double>(st.read_sectors) * 512.0) / (1024.0 * 1024.0),
        st.read_amp(logical_bytes), static_cast<unsigned long long>(st.write_calls),
        static_cast<unsigned long long>(st.single_write_calls),
        static_cast<unsigned long long>(st.multi_write_calls), st.max_write_sectors,
        st.avg_write_sectors(), static_cast<unsigned long long>(st.write_sectors),
        (static_cast<double>(st.write_sectors) * 512.0) / (1024.0 * 1024.0),
        st.write_amp(logical_bytes), static_cast<unsigned long long>(st.sync_calls),
        static_cast<unsigned long long>(st.rsvd_read_sectors),
        static_cast<unsigned long long>(st.rsvd_write_sectors),
        static_cast<unsigned long long>(st.fat1_read_sectors),
        static_cast<unsigned long long>(st.fat1_write_sectors),
        static_cast<unsigned long long>(st.fat2_read_sectors),
        static_cast<unsigned long long>(st.fat2_write_sectors),
        static_cast<unsigned long long>(st.dir_read_sectors),
        static_cast<unsigned long long>(st.dir_write_sectors),
        static_cast<unsigned long long>(st.data_read_sectors),
        static_cast<unsigned long long>(st.data_write_sectors));
}

void fill_daq_frame(std::span<uint8_t> frame, uint32_t seq) noexcept
{
    for (std::size_t i = 0U; i < frame.size(); ++i)
    {
        frame[i] = static_cast<uint8_t>((seq * 37U + i * 13U) & 0xFFU);
    }
    std::memcpy(frame.data(), &seq, sizeof(seq));
}

TEST(FatVolumePerf, Replay260MiBFat32DaqRotationAmplification)
{
    // 260 MiB FAT32 volume = 532,480 sectors of 512 B (matches STM32H743 Phase 3 campaign)
    constexpr uint64_t k_sectors_260mib = 532480ULL;
    constexpr uint32_t k_frame_bytes = 1640U;
    constexpr uint32_t k_rotate_limit = 4U * 1024U * 1024U; // 4 MiB
    constexpr uint32_t k_rotations = 6U;                    // 6 x ~4 MiB = ~24 MiB logical

    std::vector<uint8_t> backing(k_sectors_260mib * 512ULL, 0U);
    sim::span_ram_block_device raw_dev(backing);
    profiling_block_device prof_dev(raw_dev);

    fat_volume vol(prof_dev);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_TRUE(prof_dev.parse_fat_layout_from_bpb());
    ASSERT_EQ(vol.mount(false), core::error::ok);
    ASSERT_EQ(vol.capabilities().fs_name, "fat32");

    std::array<uint8_t, k_frame_bytes> frame{};
    const char* const paths[2] = {"/daq_a.bin", "/daq_b.bin"};

    // Workload A: O_TRUNC 4 MiB A/B rotation with 1,640 B frame writes (steady-state unbatched)
    {
        prof_dev.reset_stats();
        uint64_t logical_written = 0U;
        uint32_t seq = 0U;
        uint32_t slot = 0U;

        for (uint32_t rot = 0U; rot < k_rotations; ++rot)
        {
            auto h = vol.open(paths[slot], fs::open_flags::write | fs::open_flags::create |
                                               fs::open_flags::truncate);
            ASSERT_TRUE(h.has_value());

            uint32_t file_bytes = 0U;
            while (file_bytes + k_frame_bytes <= k_rotate_limit)
            {
                fill_daq_frame(frame, seq++);
                auto wr = vol.write(h.value(), frame);
                ASSERT_TRUE(wr.has_value());
                ASSERT_EQ(wr.value(), k_frame_bytes);
                file_bytes += k_frame_bytes;
                logical_written += k_frame_bytes;
            }
            ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
            ASSERT_EQ(vol.close(h.value()), core::error::ok);
            slot ^= 1U;
        }
        ASSERT_EQ(vol.sync_volume(), core::error::ok);
        print_profile_report("O_TRUNC 4 MiB A/B Rotation (1,640 B frames)", prof_dev.stats(),
                             logical_written);
    }

    // Workload B: O_TRUNC 4 MiB A/B rotation with 8x1,640 B = 13,120 B batched writes
    {
        std::array<uint8_t, k_frame_bytes * 8U> batch{};
        prof_dev.reset_stats();
        uint64_t logical_written = 0U;
        uint32_t seq = 100000U;
        uint32_t slot = 0U;

        for (uint32_t rot = 0U; rot < k_rotations; ++rot)
        {
            auto h = vol.open(paths[slot], fs::open_flags::write | fs::open_flags::create |
                                               fs::open_flags::truncate);
            ASSERT_TRUE(h.has_value());

            uint32_t file_bytes = 0U;
            while (file_bytes + k_frame_bytes <= k_rotate_limit)
            {
                const uint32_t rem_frames = (k_rotate_limit - file_bytes) / k_frame_bytes;
                const uint32_t nframes = (rem_frames < 8U) ? rem_frames : 8U;
                for (uint32_t f = 0U; f < nframes; ++f)
                {
                    fill_daq_frame(
                        std::span<uint8_t>(batch.data() + (f * k_frame_bytes), k_frame_bytes),
                        seq++);
                }
                const uint32_t wbytes = nframes * k_frame_bytes;
                auto wr = vol.write(h.value(), std::span<const uint8_t>(batch.data(), wbytes));
                ASSERT_TRUE(wr.has_value());
                ASSERT_EQ(wr.value(), wbytes);
                file_bytes += wbytes;
                logical_written += wbytes;
            }
            ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
            ASSERT_EQ(vol.close(h.value()), core::error::ok);
            slot ^= 1U;
        }
        ASSERT_EQ(vol.sync_volume(), core::error::ok);
        print_profile_report("O_TRUNC 4 MiB A/B Rotation (13,120 B batched frames)",
                             prof_dev.stats(), logical_written);
    }

    // Workload C: Contiguous seek(0) overwrite of already-allocated 4 MiB A/B files (1,640 B
    // frames)
    {
        prof_dev.reset_stats();
        uint64_t logical_written = 0U;
        uint32_t seq = 200000U;
        uint32_t slot = 0U;

        for (uint32_t rot = 0U; rot < k_rotations; ++rot)
        {
            auto h = vol.open(paths[slot], fs::open_flags::read | fs::open_flags::write);
            ASSERT_TRUE(h.has_value());
            ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);

            uint32_t file_bytes = 0U;
            while (file_bytes + k_frame_bytes <= k_rotate_limit)
            {
                fill_daq_frame(frame, seq++);
                auto wr = vol.write(h.value(), frame);
                ASSERT_TRUE(wr.has_value());
                ASSERT_EQ(wr.value(), k_frame_bytes);
                file_bytes += k_frame_bytes;
                logical_written += k_frame_bytes;
            }
            ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
            ASSERT_EQ(vol.close(h.value()), core::error::ok);
            slot ^= 1U;
        }
        ASSERT_EQ(vol.sync_volume(), core::error::ok);
        print_profile_report("seek(0) Overwrite Pre-Allocated 4 MiB A/B (1,640 B frames)",
                             prof_dev.stats(), logical_written);
        EXPECT_EQ(prof_dev.stats().fat1_write_sectors, 0U);
        EXPECT_EQ(prof_dev.stats().fat2_write_sectors, 0U);
        EXPECT_EQ(prof_dev.stats().dir_write_sectors, 0U);
        EXPECT_LE(prof_dev.stats().write_amp(logical_written), 1.01);
    }

    // Workload D: Contiguous seek(0) overwrite with 4 KiB-aligned writes (zero RMW, zero FAT
    // writes)
    uint32_t final_seq_a = 0U;
    uint32_t final_seq_b = 0U;
    {
        // First truncate/rewrite aligned 4 MiB - (4 MiB % 4096) or keep existing 4,193,480 B file
        // and write 2557 * 1640? No, write 1,023 * 4096 = 4,190,208 B + 3,272 B or exact 4 MiB.
        // Re-size both files via O_TRUNC to exact 4 MiB (1024 * 4096) first, then measure seek(0)
        // 4 KiB-aligned overwrites.
        std::array<uint8_t, 4096U> blk{};
        for (uint32_t s = 0U; s < 2U; ++s)
        {
            auto hw = vol.open(paths[s], fs::open_flags::write | fs::open_flags::create |
                                             fs::open_flags::truncate);
            ASSERT_TRUE(hw.has_value());
            for (uint32_t k = 0U; k < 1024U; ++k)
            {
                blk.fill(static_cast<uint8_t>((s + k) & 0xFFU));
                ASSERT_EQ(vol.write(hw.value(), blk).value(), 4096U);
            }
            ASSERT_EQ(vol.sync_file(hw.value()), core::error::ok);
            ASSERT_EQ(vol.close(hw.value()), core::error::ok);
        }

        prof_dev.reset_stats();
        uint64_t logical_written = 0U;
        uint32_t slot = 0U;
        for (uint32_t rot = 0U; rot < k_rotations; ++rot)
        {
            auto h = vol.open(paths[slot], fs::open_flags::read | fs::open_flags::write);
            ASSERT_TRUE(h.has_value());
            ASSERT_EQ(vol.seek(h.value(), 0, fs::seek_origin::set).value(), 0U);
            const uint32_t base_seed = (rot + 1U) * 1000U;
            if (slot == 0U)
            {
                final_seq_a = base_seed;
            }
            else
            {
                final_seq_b = base_seed;
            }
            for (uint32_t k = 0U; k < 1024U; ++k)
            {
                fill_daq_frame(blk, base_seed + k);
                auto wr = vol.write(h.value(), blk);
                ASSERT_TRUE(wr.has_value());
                ASSERT_EQ(wr.value(), 4096U);
                logical_written += 4096U;
            }
            ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
            ASSERT_EQ(vol.close(h.value()), core::error::ok);
            slot ^= 1U;
        }
        ASSERT_EQ(vol.sync_volume(), core::error::ok);
        print_profile_report("seek(0) Overwrite Pre-Allocated 4 MiB A/B (4 KiB aligned)",
                             prof_dev.stats(), logical_written);
        EXPECT_EQ(prof_dev.stats().data_read_sectors, 0U);
        EXPECT_EQ(prof_dev.stats().fat1_write_sectors, 0U);
        EXPECT_EQ(prof_dev.stats().fat2_write_sectors, 0U);
        EXPECT_EQ(prof_dev.stats().dir_write_sectors, 0U);
        EXPECT_DOUBLE_EQ(prof_dev.stats().write_amp(logical_written), 1.0);
    }

    ASSERT_EQ(vol.unmount(), core::error::ok);

    // Verify FAT1 == FAT2 mirror equivalence across every FAT sector
    {
        const uint16_t rsvd = core::read_le16_unchecked(backing.data() + 14U);
        const uint32_t fsz = core::read_le32_unchecked(backing.data() + 36U);
        const std::size_t fat_bytes = static_cast<std::size_t>(fsz) * 512U;
        const std::size_t fat1_off = static_cast<std::size_t>(rsvd) * 512U;
        const std::size_t fat2_off = fat1_off + fat_bytes;
        EXPECT_EQ(std::memcmp(backing.data() + fat1_off, backing.data() + fat2_off, fat_bytes), 0)
            << "FAT1 and FAT2 diverged on 260 MiB FAT32 volume";
    }

    // Cold RO remount & verify every 4 KiB block of both /daq_a.bin and /daq_b.bin
    {
        fat_volume ro_vol(raw_dev);
        ASSERT_EQ(ro_vol.mount(true), core::error::ok);
        std::array<uint8_t, 4096U> expected{};
        std::array<uint8_t, 4096U> actual{};
        const uint32_t seeds[2] = {final_seq_a, final_seq_b};
        for (uint32_t s = 0U; s < 2U; ++s)
        {
            auto hr = ro_vol.open(paths[s], fs::open_flags::read);
            ASSERT_TRUE(hr.has_value());
            for (uint32_t k = 0U; k < 1024U; ++k)
            {
                fill_daq_frame(expected, seeds[s] + k);
                auto rd = ro_vol.read(hr.value(), actual);
                ASSERT_TRUE(rd.has_value());
                ASSERT_EQ(rd.value(), 4096U);
                ASSERT_EQ(actual, expected) << "Readback mismatch on " << paths[s] << " blk " << k;
            }
            ASSERT_EQ(ro_vol.close(hr.value()), core::error::ok);
        }
        ASSERT_EQ(ro_vol.unmount(), core::error::ok);
    }

    // Verify 260 MiB FAT32 image with Linux fsck.vfat -n if installed
    if (std::system("command -v fsck.vfat >/dev/null 2>&1") == 0)
    {
        const char* img = "/tmp/atlas_fat32_daq_perf.img";
        std::FILE* fp = std::fopen(img, "wb");
        ASSERT_NE(fp, nullptr);
        ASSERT_EQ(std::fwrite(backing.data(), 1U, backing.size(), fp), backing.size());
        std::fclose(fp);
        const int rc = std::system("fsck.vfat -n /tmp/atlas_fat32_daq_perf.img");
        std::remove(img);
        EXPECT_EQ(rc, 0) << "fsck.vfat -n reported errors on 260 MiB FAT32 DAQ volume";
    }
}

} // namespace

} // namespace atlas::fat
