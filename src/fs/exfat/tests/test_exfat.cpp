// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/core/byte_order.hpp"
#include "atlas/exfat/exfat_types.hpp"
#include "atlas/exfat/exfat_volume.hpp"
#include "atlas/sim/fault_block_device.hpp"
#include "atlas/sim/file_block_device.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace atlas::exfat
{

namespace
{

/// Sparse 64-bit LBA block device for testing >4 GiB volumes and files in minimal host RAM.
class sparse_block_device final : public block::block_device
{
public:
    sparse_block_device(uint64_t sector_count, uint32_t sector_size = 512U) noexcept
        : m_sector_count(sector_count)
        , m_sector_size(sector_size)
    {
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        return block::block_device_info{
            .sector_count = m_sector_count,
            .sector_size = m_sector_size,
            .physical_sector_size = m_sector_size,
            .read_only = false,
            .supports_trim = true,
        };
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba,
                                           uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        if (lba > m_sector_count || static_cast<uint64_t>(count) > m_sector_count - lba)
        {
            return core::error::out_of_range;
        }
        const std::size_t total_bytes =
            static_cast<std::size_t>(count) * static_cast<std::size_t>(m_sector_size);
        if (out.size() < total_bytes)
        {
            return core::error::invalid_argument;
        }
        for (uint32_t i = 0U; i < count; ++i)
        {
            uint8_t* dst = out.data() + static_cast<std::size_t>(i) * m_sector_size;
            const auto it = m_sectors.find(lba + i);
            if (it != m_sectors.end())
            {
                std::memcpy(dst, it->second.data(), m_sector_size);
            }
            else
            {
                std::memset(dst, 0, m_sector_size);
            }
        }
        return core::error::ok;
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba,
                                            uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        if (lba > m_sector_count || static_cast<uint64_t>(count) > m_sector_count - lba)
        {
            return core::error::out_of_range;
        }
        const std::size_t total_bytes =
            static_cast<std::size_t>(count) * static_cast<std::size_t>(m_sector_size);
        if (data.size() < total_bytes)
        {
            return core::error::invalid_argument;
        }
        for (uint32_t i = 0U; i < count; ++i)
        {
            const uint8_t* src = data.data() + static_cast<std::size_t>(i) * m_sector_size;
            bool all_zero = true;
            for (uint32_t b = 0U; b < m_sector_size; ++b)
            {
                if (src[b] != 0U)
                {
                    all_zero = false;
                    break;
                }
            }
            if (all_zero)
            {
                m_sectors.erase(lba + i);
            }
            else
            {
                auto& vec = m_sectors[lba + i];
                vec.assign(src, src + m_sector_size);
            }
            if (lba + i > m_max_written_lba)
            {
                m_max_written_lba = lba + i;
            }
        }
        return core::error::ok;
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        return core::error::ok;
    }

    [[nodiscard]] uint64_t max_written_lba() const noexcept { return m_max_written_lba; }
    [[nodiscard]] std::size_t stored_sectors() const noexcept { return m_sectors.size(); }

private:
    uint64_t m_sector_count;
    uint32_t m_sector_size;
    std::unordered_map<uint64_t, std::vector<uint8_t>> m_sectors;
    uint64_t m_max_written_lba{0U};
};

std::span<const uint8_t> as_bytes(std::string_view sv) noexcept
{
    return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(sv.data()), sv.size());
}

// ── 1. Spec Checksum & Hash Tests ─────────────────────────────────────────────

TEST(ExfatTypes, BootChecksumSkipsVolumeFlagsAndPercentInUse)
{
    std::vector<uint8_t> region(11U * 512U, 0x3CU);
    const uint32_t base = boot_checksum(region, 512U);

    // Mutating VolumeFlags (106, 107) and PercentInUse (112) must NOT alter checksum
    region[106] ^= 0xFFU;
    region[107] ^= 0xAAU;
    region[112] ^= 0x55U;
    EXPECT_EQ(boot_checksum(region, 512U), base);

    // Mutating any other byte MUST alter checksum
    region[105] ^= 0x01U;
    EXPECT_NE(boot_checksum(region, 512U), base);
}

TEST(ExfatTypes, EntrySetChecksumSkipsBytes2And3)
{
    std::array<uint8_t, 96U> set{};
    for (std::size_t i = 0U; i < set.size(); ++i)
    {
        set[i] = static_cast<uint8_t>((i * 37U + 11U) & 0xFFU);
    }
    const uint16_t base = entry_set_checksum(set);

    set[2] ^= 0xFFU;
    set[3] ^= 0xFFU;
    EXPECT_EQ(entry_set_checksum(set), base);

    set[4] ^= 0x01U;
    EXPECT_NE(entry_set_checksum(set), base);
}

TEST(ExfatTypes, NameHashDeterministicAndCaseSensitiveToInput)
{
    const std::array<uint16_t, 4U> upper = {'T', 'E', 'S', 'T'};
    const std::array<uint16_t, 4U> lower = {'t', 'e', 's', 't'};
    EXPECT_NE(compute_name_hash(upper), 0U);
    EXPECT_NE(compute_name_hash(upper), compute_name_hash(lower));
}

// ── 2. Capabilities & Authorization ───────────────────────────────────────────

TEST(ExfatVolume, CapabilitiesAndDestructiveAuthorization)
{
    std::vector<uint8_t> raw(4096U * 512U, 0U);
    sim::span_ram_block_device dev(raw);
    exfat_arena arena{};
    exfat_volume vol(dev, arena);

    const auto caps = vol.capabilities();
    EXPECT_EQ(caps.fs_name, "exfat");
    EXPECT_EQ(caps.durability, fs::durability_model::non_journaled);
    EXPECT_EQ(caps.concurrency, fs::concurrency_mode::volume_serialized);
    EXPECT_FALSE(caps.supports_case_sensitive);
    EXPECT_TRUE(caps.supports_preallocate);
    EXPECT_FALSE(caps.supports_stable_file_id);
    EXPECT_FALSE(caps.supports_symlinks);
    EXPECT_FALSE(caps.supports_hard_links);
    EXPECT_EQ(caps.max_name_len, 255U);

    EXPECT_EQ(vol.format(partition::destructive_authorization{}),
              core::error::authorization_required);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(), core::error::ok);

    EXPECT_EQ(vol.file_id(fs::backend_handle{.id = 0U}).err(), core::error::unsupported);
    EXPECT_EQ(vol.symlink("/a", "/b"), core::error::unsupported);
    EXPECT_EQ(vol.link("/a", "/b"), core::error::unsupported);
    ASSERT_EQ(vol.unmount(), core::error::ok);
}

// ── 3. Boot Region Backup, Dirty Bit & Read-Only Mount ────────────────────────

TEST(ExfatVolume, BackupBootRegionFallbackWhenMainCorrupted)
{
    std::vector<uint8_t> raw(4096U * 512U, 0U);
    sim::span_ram_block_device dev(raw);
    exfat_arena arena{};
    exfat_volume vol(dev, arena);

    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(), core::error::ok);
    auto h = vol.open("/test.txt", fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    ASSERT_TRUE(vol.write(h.value(), as_bytes("backup boot works!")).has_value());
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);

    // Corrupt Main Boot Sector signature (sector 0)
    raw[510] = 0x00U;
    raw[511] = 0x00U;

    // Mount must transparently fall back to Backup Boot Region (sectors 12..23)
    ASSERT_EQ(vol.mount(true), core::error::ok);
    EXPECT_TRUE(vol.used_backup_boot());

    auto hr = vol.open("/test.txt", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::array<uint8_t, 32U> out{};
    auto rn = vol.read(hr.value(), out);
    ASSERT_TRUE(rn.has_value());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(out.data()), rn.value()),
              "backup boot works!");
    ASSERT_EQ(vol.close(hr.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);
}

TEST(ExfatVolume, DirtyBitAndReadOnlySemantics)
{
    std::vector<uint8_t> raw(4096U * 512U, 0U);
    sim::span_ram_block_device dev(raw);
    exfat_arena arena{};
    exfat_volume vol(dev, arena);

    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    // Clean after format
    EXPECT_EQ(core::read_le16_unchecked(raw.data() + k_bpb_volume_flags) & k_vflag_volume_dirty,
              0U);

    // Mount RW sets dirty bit on disk without invalidating boot checksum
    ASSERT_EQ(vol.mount(false), core::error::ok);
    EXPECT_FALSE(vol.was_dirty_on_mount());
    EXPECT_NE(core::read_le16_unchecked(raw.data() + k_bpb_volume_flags) & k_vflag_volume_dirty,
              0U);

    // Simulate power loss: mount a second volume instance directly over the dirty image
    {
        exfat_arena arena2{};
        exfat_volume vol2(dev, arena2);
        ASSERT_EQ(vol2.mount(true), core::error::ok);
        EXPECT_TRUE(vol2.was_dirty_on_mount());
        EXPECT_TRUE(vol2.is_read_only());
        EXPECT_EQ(vol2.mkdir("/ro_fail"), core::error::read_only);
        EXPECT_EQ(vol2.open("/ro.txt", fs::open_flags::write | fs::open_flags::create).err(),
                  core::error::read_only);
        ASSERT_EQ(vol2.unmount(), core::error::ok);
    }

    // Clean unmount clears dirty bit
    ASSERT_EQ(vol.unmount(), core::error::ok);
    EXPECT_EQ(core::read_le16_unchecked(raw.data() + k_bpb_volume_flags) & k_vflag_volume_dirty,
              0U);
}

// ── 4. Full CRUD, Seek/Tell, Truncate, Rename, Readdir, Multi-Volume ──────────

TEST(ExfatVolume, MultipleIndependentVolumesCrudRenameTruncateReaddir)
{
    std::vector<uint8_t> buf_a(4096U * 512U, 0U);
    std::vector<uint8_t> buf_b(4096U * 512U, 0U);
    sim::span_ram_block_device dev_a(buf_a);
    sim::span_ram_block_device dev_b(buf_b);
    exfat_arena arena_a{};
    exfat_arena arena_b{};
    exfat_volume vol_a(dev_a, arena_a);
    exfat_volume vol_b(dev_b, arena_b);

    ASSERT_EQ(vol_a.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol_b.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol_a.mount(), core::error::ok);
    ASSERT_EQ(vol_b.mount(), core::error::ok);

    ASSERT_EQ(vol_a.mkdir("/docs"), core::error::ok);
    ASSERT_EQ(vol_a.mkdir("/docs/nested"), core::error::ok);

    auto h = vol_a.open("/docs/hello.txt",
                        fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    const std::string_view payload = "Atlas Native exFAT zero-alloc payload!";
    auto wn = vol_a.write(h.value(), as_bytes(payload));
    ASSERT_TRUE(wn.has_value());
    EXPECT_EQ(wn.value(), payload.size());

    auto pos = vol_a.tell(h.value());
    ASSERT_TRUE(pos.has_value());
    EXPECT_EQ(pos.value(), payload.size());

    // Seek back to offset 6 and overwrite "Native" -> "NATIVE"
    auto spos = vol_a.seek(h.value(), 6, fs::seek_origin::set);
    ASSERT_TRUE(spos.has_value());
    EXPECT_EQ(spos.value(), 6U);
    ASSERT_TRUE(vol_a.write(h.value(), as_bytes("NATIVE")).has_value());

    // Truncate to 18 bytes ("Atlas NATIVE exFAT")
    ASSERT_EQ(vol_a.truncate(h.value(), 18U), core::error::ok);
    ASSERT_EQ(vol_a.sync_file(h.value()), core::error::ok);
    ASSERT_EQ(vol_a.close(h.value()), core::error::ok);

    // Case-only rename in same directory
    ASSERT_EQ(vol_a.rename("/docs/hello.txt", "/docs/Hello.TXT"), core::error::ok);
    // Cross-directory rename
    ASSERT_EQ(vol_a.rename("/docs/Hello.TXT", "/renamed.txt"), core::error::ok);

    // Non-empty rmdir fails; remove nested then rmdir succeeds
    EXPECT_EQ(vol_a.rmdir("/docs"), core::error::directory_not_empty);
    ASSERT_EQ(vol_a.rmdir("/docs/nested"), core::error::ok);
    ASSERT_EQ(vol_a.rmdir("/docs"), core::error::ok);

    // vol_b is completely independent
    EXPECT_EQ(vol_b.stat("/renamed.txt").err(), core::error::not_found);

    // Enumerate root of vol_a
    auto dh = vol_a.opendir("/");
    ASSERT_TRUE(dh.has_value());
    std::vector<std::string> names;
    fs::dir_entry ent{};
    while (true)
    {
        auto more = vol_a.readdir(dh.value(), ent);
        ASSERT_TRUE(more.has_value());
        if (!more.value())
        {
            break;
        }
        names.emplace_back(ent.name.view());
    }
    ASSERT_EQ(vol_a.closedir(dh.value()), core::error::ok);
    ASSERT_EQ(names.size(), 1U);
    EXPECT_EQ(names[0], "renamed.txt");

    // Verify file content after unmount + remount
    ASSERT_EQ(vol_a.unmount(), core::error::ok);
    ASSERT_EQ(vol_a.mount(), core::error::ok);

    auto st = vol_a.stat("/RENAMED.TXT"); // case-insensitive stat
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st.value().type, fs::file_type::regular);
    EXPECT_EQ(st.value().size, 18U);

    auto hr = vol_a.open("/renamed.txt", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::array<uint8_t, 32U> out{};
    auto rn = vol_a.read(hr.value(), out);
    ASSERT_TRUE(rn.has_value());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(out.data()), rn.value()),
              "Atlas NATIVE exFAT");
    ASSERT_EQ(vol_a.close(hr.value()), core::error::ok);
    ASSERT_EQ(vol_a.unlink("/renamed.txt"), core::error::ok);
    EXPECT_EQ(vol_a.stat("/renamed.txt").err(), core::error::not_found);
}

// ── 5. Long Filenames, Unicode Case-Insensitivity & Directory Growth ──────────

TEST(ExfatVolume, LongFilenamesUnicodeUpCaseAndDirectoryGrowth)
{
    std::vector<uint8_t> raw(4096U * 512U, 0U);
    sim::span_ram_block_device dev(raw);
    exfat_arena arena{};
    exfat_volume vol(dev, arena);

    format_options opts{};
    opts.sectors_per_cluster = 2U; // 1024-byte clusters so directory growth triggers easily
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize(), opts), core::error::ok);
    ASSERT_EQ(vol.mount(), core::error::ok);

    // 200-char filename (14 FileName entries -> 16 total entries = 512 bytes, spans sector boundary)
    const std::string long_name(200U, 'a');
    const std::string long_path = "/" + long_name;
    auto hl = vol.open(long_path, fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(hl.has_value());
    ASSERT_TRUE(vol.write(hl.value(), as_bytes("long-ok")).has_value());
    ASSERT_EQ(vol.close(hl.value()), core::error::ok);

    // Case-insensitive lookup of 200-char filename
    const std::string long_path_upper = "/" + std::string(200U, 'A');
    auto stl = vol.stat(long_path_upper);
    ASSERT_TRUE(stl.has_value());
    EXPECT_EQ(stl.value().size, 7U);

    // Unicode case-insensitive filenames: Latin-1, Greek, Cyrillic, and UTF-16 surrogate pair
    const std::pair<std::string_view, std::string_view> unicode_cases[] = {
        {"/caf\xC3\xA9.txt", "/CAF\xC3\x89.TXT"},                         // café <-> CAFÉ
        {"/\xCE\xB1\xCE\xB2\xCE\xB3.dat", "/\xCE\x91\xCE\x92\xCE\x93.DAT"}, // αβγ <-> ΑΒΓ
        {"/\xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82.bin",
         "/\xD0\x9F\xD0\xA0\xD0\x98\xD0\x92\xD0\x95\xD0\xA2.BIN"},         // привет <-> ПРИВЕТ
        {"/rocket_\xF0\x9F\x9A\x80.txt", "/ROCKET_\xF0\x9F\x9A\x80.TXT"},   // 🚀 surrogate pair
    };

    for (const auto& [create_path, lookup_path] : unicode_cases)
    {
        auto h = vol.open(create_path, fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value()) << "Failed to create " << create_path;
        ASSERT_TRUE(vol.write(h.value(), as_bytes(create_path)).has_value());
        ASSERT_EQ(vol.close(h.value()), core::error::ok);

        auto st = vol.stat(lookup_path);
        ASSERT_TRUE(st.has_value()) << "Case-insensitive lookup failed for " << lookup_path;
        EXPECT_EQ(st.value().size, create_path.size());
    }

    // Grow a subdirectory across multiple 1024-byte clusters (each file takes >= 96 bytes -> >10 files/cluster)
    ASSERT_EQ(vol.mkdir("/many"), core::error::ok);
    constexpr int k_file_count = 35;
    for (int i = 0; i < k_file_count; ++i)
    {
        const std::string p = "/many/file_" + std::to_string(i) + "_entry.txt";
        auto h = vol.open(p, fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value()) << "Failed at i=" << i;
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
    }

    auto dh = vol.opendir("/many");
    ASSERT_TRUE(dh.has_value());
    int enumerated = 0;
    fs::dir_entry ent{};
    while (true)
    {
        auto more = vol.readdir(dh.value(), ent);
        ASSERT_TRUE(more.has_value());
        if (!more.value())
        {
            break;
        }
        ++enumerated;
    }
    ASSERT_EQ(vol.closedir(dh.value()), core::error::ok);
    EXPECT_EQ(enumerated, k_file_count);
}

// ── 6. NoFatChain Optimization, Fragmentation & Preallocate ───────────────────

TEST(ExfatVolume, NoFatChainContiguousAndFragmentedTransition)
{
    std::vector<uint8_t> raw(4096U * 512U, 0U);
    sim::span_ram_block_device dev(raw);
    exfat_arena arena{};
    exfat_volume vol(dev, arena);

    format_options opts{};
    opts.sectors_per_cluster = 2U; // 1024-byte clusters
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize(), opts), core::error::ok);
    ASSERT_EQ(vol.mount(), core::error::ok);

    // Create File A (3 clusters = 3072 bytes, contiguous NoFatChain)
    auto ha = vol.open("/file_a.bin",
                       fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(ha.has_value());
    std::vector<uint8_t> data_a1(3072U);
    for (std::size_t i = 0U; i < data_a1.size(); ++i)
    {
        data_a1[i] = static_cast<uint8_t>((i * 7U + 3U) & 0xFFU);
    }
    ASSERT_TRUE(vol.write(ha.value(), data_a1).has_value());

    // Create File B right after File A to block contiguous extension of File A
    auto hb = vol.open("/file_b.bin",
                       fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(hb.has_value());
    std::vector<uint8_t> data_b(2048U, 0xB5U);
    ASSERT_TRUE(vol.write(hb.value(), data_b).has_value());
    ASSERT_EQ(vol.close(hb.value()), core::error::ok);

    // Extend File A by 4 more clusters -> forces NoFatChain -> FAT chain transition!
    std::vector<uint8_t> data_a2(4096U);
    for (std::size_t i = 0U; i < data_a2.size(); ++i)
    {
        data_a2[i] = static_cast<uint8_t>((i * 13U + 99U) & 0xFFU);
    }
    ASSERT_TRUE(vol.write(ha.value(), data_a2).has_value());
    ASSERT_EQ(vol.close(ha.value()), core::error::ok);

    // Unmount and remount to verify on-disk FAT chain & data integrity
    ASSERT_EQ(vol.unmount(), core::error::ok);
    ASSERT_EQ(vol.mount(), core::error::ok);

    auto hra = vol.open("/file_a.bin", fs::open_flags::read);
    ASSERT_TRUE(hra.has_value());
    std::vector<uint8_t> read_a(data_a1.size() + data_a2.size(), 0U);
    auto rna = vol.read(hra.value(), read_a);
    ASSERT_TRUE(rna.has_value());
    EXPECT_EQ(rna.value(), read_a.size());
    EXPECT_EQ(std::memcmp(read_a.data(), data_a1.data(), data_a1.size()), 0);
    EXPECT_EQ(std::memcmp(read_a.data() + data_a1.size(), data_a2.data(), data_a2.size()), 0);
    ASSERT_EQ(vol.close(hra.value()), core::error::ok);

    auto hrb = vol.open("/file_b.bin", fs::open_flags::read);
    ASSERT_TRUE(hrb.has_value());
    std::vector<uint8_t> read_b(data_b.size(), 0U);
    auto rnb = vol.read(hrb.value(), read_b);
    ASSERT_TRUE(rnb.has_value());
    EXPECT_EQ(read_b, data_b);
    ASSERT_EQ(vol.close(hrb.value()), core::error::ok);
}

TEST(ExfatVolume, PreallocateReservesClustersWithoutChangingLogicalSize)
{
    std::vector<uint8_t> raw(4096U * 512U, 0U);
    sim::span_ram_block_device dev(raw);
    exfat_arena arena{};
    exfat_volume vol(dev, arena);

    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(), core::error::ok);

    const auto space_before = vol.statvfs();
    ASSERT_TRUE(space_before.has_value());

    auto h = vol.open("/prealloc.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    constexpr uint64_t k_prealloc_bytes = 65536U;
    ASSERT_EQ(vol.preallocate(h.value(), k_prealloc_bytes), core::error::ok);

    // Logical size remains 0 while free_bytes decreased by preallocated space
    auto st = vol.stat("/prealloc.bin");
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st.value().size, 0U);

    const auto space_after_prealloc = vol.statvfs();
    ASSERT_TRUE(space_after_prealloc.has_value());
    EXPECT_LE(space_after_prealloc.value().free_bytes,
              space_before.value().free_bytes - k_prealloc_bytes);

    // Writing 40 KiB reuses the preallocated clusters without consuming more space
    std::vector<uint8_t> payload(40960U, 0x5AU);
    ASSERT_TRUE(vol.write(h.value(), payload).has_value());
    ASSERT_EQ(vol.close(h.value()), core::error::ok);

    const auto space_after_write = vol.statvfs();
    ASSERT_TRUE(space_after_write.has_value());
    EXPECT_EQ(space_after_write.value().free_bytes, space_after_prealloc.value().free_bytes);

    // Unlink reclaims ALL preallocated clusters
    ASSERT_EQ(vol.unlink("/prealloc.bin"), core::error::ok);
    const auto space_after_unlink = vol.statvfs();
    ASSERT_TRUE(space_after_unlink.has_value());
    EXPECT_EQ(space_after_unlink.value().free_bytes, space_before.value().free_bytes);
}

// ── 7. 64-Bit Addressing & >4 GiB Volume / File Support ───────────────────────

TEST(ExfatVolume, SixtyFourBitLargeVolumeAndOver4GiBFile)
{
    // 16 GiB sparse block device (33,554,432 sectors of 512 bytes)
    constexpr uint64_t k_16gib_sectors = (16ULL * 1024ULL * 1024ULL * 1024ULL) / 512ULL;
    sparse_block_device dev(k_16gib_sectors, 512U);
    exfat_arena arena{};
    exfat_volume vol(dev, arena);

    // 128 KiB clusters (256 sectors/cluster) -> 131,072 clusters
    format_options opts{};
    opts.sectors_per_cluster = 256U;
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize(), opts), core::error::ok);
    ASSERT_EQ(vol.mount(), core::error::ok);

    const auto sp = vol.statvfs();
    ASSERT_TRUE(sp.has_value());
    EXPECT_GT(sp.value().capacity_bytes, 4ULL * 1024ULL * 1024ULL * 1024ULL);

    // Create a >4 GiB file (5 GiB + 12345 bytes) via truncate (NoFatChain + ValidDataLength = 0)
    constexpr uint64_t k_5gib_size = (5ULL * 1024ULL * 1024ULL * 1024ULL) + 12345ULL;
    auto h_huge = vol.open("/huge_5gib.bin",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h_huge.has_value());
    ASSERT_EQ(vol.truncate(h_huge.value(), k_5gib_size), core::error::ok);

    // Seek past 4 GiB boundary and verify read returns zeroes per exFAT spec 7.6.5
    constexpr int64_t k_seek_pos = static_cast<int64_t>(4ULL * 1024ULL * 1024ULL * 1024ULL + 4096ULL);
    auto spos = vol.seek(h_huge.value(), k_seek_pos, fs::seek_origin::set);
    ASSERT_TRUE(spos.has_value());
    EXPECT_EQ(spos.value(), static_cast<uint64_t>(k_seek_pos));

    std::array<uint8_t, 64U> zbuf{};
    zbuf.fill(0xFFU);
    auto zr = vol.read(h_huge.value(), zbuf);
    ASSERT_TRUE(zr.has_value());
    EXPECT_EQ(zr.value(), zbuf.size());
    for (const uint8_t b : zbuf)
    {
        EXPECT_EQ(b, 0U);
    }
    ASSERT_EQ(vol.close(h_huge.value()), core::error::ok);

    // Create a second file whose data cluster is physically located >5 GiB into the volume (LBA > 2^23)
    auto h_hi = vol.open("/above_4gib_lba.txt",
                         fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h_hi.has_value());
    const std::string_view hi_msg = "Written at physical disk offset > 5 GiB!";
    ASSERT_TRUE(vol.write(h_hi.value(), as_bytes(hi_msg)).has_value());
    ASSERT_EQ(vol.close(h_hi.value()), core::error::ok);

    // Confirm block device actually received writes beyond the 4 GiB sector boundary (8,388,608)
    EXPECT_GT(dev.max_written_lba(), (4ULL * 1024ULL * 1024ULL * 1024ULL) / 512ULL);

    // Unmount and remount to verify 64-bit metadata & >4 GiB physical LBA readback
    ASSERT_EQ(vol.unmount(), core::error::ok);
    ASSERT_EQ(vol.mount(), core::error::ok);

    auto st_huge = vol.stat("/huge_5gib.bin");
    ASSERT_TRUE(st_huge.has_value());
    EXPECT_EQ(st_huge.value().size, k_5gib_size);

    auto h_hi_r = vol.open("/above_4gib_lba.txt", fs::open_flags::read);
    ASSERT_TRUE(h_hi_r.has_value());
    std::array<uint8_t, 64U> hi_out{};
    auto rn = vol.read(h_hi_r.value(), hi_out);
    ASSERT_TRUE(rn.has_value());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(hi_out.data()), rn.value()), hi_msg);
    ASSERT_EQ(vol.close(h_hi_r.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);
}

// ── 8. Native 4096-Byte Sector Size Support ───────────────────────────────────

TEST(ExfatVolume, Native4KiBSectorVolume)
{
    std::vector<uint8_t> raw(1024U * 4096U, 0U); // 4 MiB with 4096-byte sectors
    sim::span_ram_block_device dev(raw, 4096U);
    exfat_arena arena{};
    exfat_volume vol(dev, arena);

    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(), core::error::ok);
    EXPECT_EQ(vol.boot().bytes_per_sector(), 4096U);

    auto h = vol.open("/sector4k.txt", fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    ASSERT_TRUE(vol.write(h.value(), as_bytes("4KiB native sector exFAT")).has_value());
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);

    ASSERT_EQ(vol.mount(), core::error::ok);
    auto hr = vol.open("/sector4k.txt", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::array<uint8_t, 64U> out{};
    auto rn = vol.read(hr.value(), out);
    ASSERT_TRUE(rn.has_value());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(out.data()), rn.value()),
              "4KiB native sector exFAT");
    ASSERT_EQ(vol.close(hr.value()), core::error::ok);
}

// ── 9. Malformed Media Negative Tests, Exhaustion & Fault Injection ───────────

TEST(ExfatVolume, RejectsMalformedBootAndMetadata)
{
    std::vector<uint8_t> clean(2048U * 512U, 0U);
    {
        sim::span_ram_block_device dev(clean);
        exfat_arena arena{};
        exfat_volume vol(dev, arena);
        ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
        ASSERT_EQ(vol.mount(), core::error::ok);
        auto h = vol.open("/victim.txt", fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }

    // (a) Bad boot signature in both main and backup
    {
        std::vector<uint8_t> img = clean;
        img[510] = 0x00U;
        img[12U * 512U + 510U] = 0x00U;
        sim::span_ram_block_device dev(img);
        exfat_arena arena{};
        exfat_volume vol(dev, arena);
        EXPECT_EQ(vol.mount(), core::error::corrupt_metadata);
    }

    // (b) Bad boot checksum in both main and backup
    {
        std::vector<uint8_t> img = clean;
        img[11U * 512U] ^= 0x01U;
        img[23U * 512U] ^= 0x01U;
        sim::span_ram_block_device dev(img);
        exfat_arena arena{};
        exfat_volume vol(dev, arena);
        EXPECT_EQ(vol.mount(), core::error::corrupt_metadata);
    }

    // (c) Invalid cluster size (BytesPerSectorShift + SectorsPerClusterShift > 25)
    {
        std::vector<uint8_t> img = clean;
        img[k_bpb_sectors_per_cluster_shift] = 20U; // 9 + 20 = 29 > 25
        img[12U * 512U + k_bpb_sectors_per_cluster_shift] = 20U;
        sim::span_ram_block_device dev(img);
        exfat_arena arena{};
        exfat_volume vol(dev, arena);
        EXPECT_EQ(vol.mount(), core::error::corrupt_metadata);
    }

    // (d) Corrupt Up-Case Table checksum in root directory 0x82 entry
    {
        std::vector<uint8_t> img = clean;
        const uint32_t heap_off = core::read_le32_unchecked(img.data() + k_bpb_cluster_heap_offset);
        const uint32_t root_clus = core::read_le32_unchecked(img.data() + k_bpb_root_dir_cluster);
        const uint8_t spc_shift = img[k_bpb_sectors_per_cluster_shift];
        const uint64_t root_lba =
            heap_off + (static_cast<uint64_t>(root_clus - 2U) << spc_shift);
        uint8_t* root_sec = img.data() + root_lba * 512U;
        // Find 0x82 entry and flip a bit in TableChecksum (offset +4)
        for (std::size_t off = 0U; off < 512U; off += 32U)
        {
            if (root_sec[off] == k_entry_upcase_table)
            {
                root_sec[off + 4U] ^= 0x01U;
                break;
            }
        }
        sim::span_ram_block_device dev(img);
        exfat_arena arena{};
        exfat_volume vol(dev, arena);
        EXPECT_EQ(vol.mount(), core::error::corrupt_metadata);
    }

    // (e) Corrupt entry-set checksum on /victim.txt -> stat() & readdir() return corrupt_metadata
    {
        std::vector<uint8_t> img = clean;
        const uint32_t heap_off = core::read_le32_unchecked(img.data() + k_bpb_cluster_heap_offset);
        const uint32_t root_clus = core::read_le32_unchecked(img.data() + k_bpb_root_dir_cluster);
        const uint8_t spc_shift = img[k_bpb_sectors_per_cluster_shift];
        const uint64_t root_lba =
            heap_off + (static_cast<uint64_t>(root_clus - 2U) << spc_shift);
        uint8_t* root_sec = img.data() + root_lba * 512U;
        for (std::size_t off = 0U; off < 512U; off += 32U)
        {
            if (root_sec[off] == k_entry_file)
            {
                root_sec[off + 2U] ^= 0xFFU; // corrupt SetChecksum
                break;
            }
        }
        sim::span_ram_block_device dev(img);
        exfat_arena arena{};
        exfat_volume vol(dev, arena);
        ASSERT_EQ(vol.mount(), core::error::ok);
        EXPECT_EQ(vol.stat("/victim.txt").err(), core::error::corrupt_metadata);
    }
}

TEST(ExfatVolume, AllocationExhaustionAndFaultInjection)
{
    // Small volume (128 KiB = 256 sectors of 512 bytes)
    std::vector<uint8_t> raw(256U * 512U, 0U);
    sim::span_ram_block_device ram_dev(raw);
    sim::fault_block_device<> fault_dev(ram_dev);
    exfat_arena arena{};
    exfat_volume vol(fault_dev, arena);

    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(), core::error::ok);

    // Fill until no_space
    auto h = vol.open("/fill.bin", fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    std::array<uint8_t, 4096U> chunk{};
    chunk.fill(0xA5U);
    core::error last_err = core::error::ok;
    for (int i = 0; i < 64; ++i)
    {
        auto r = vol.write(h.value(), chunk);
        if (!r.has_value())
        {
            last_err = r.err();
            break;
        }
    }
    EXPECT_EQ(last_err, core::error::no_space);
    ASSERT_EQ(vol.close(h.value()), core::error::ok);

    // Reclaim space by unlinking
    ASSERT_EQ(vol.unlink("/fill.bin"), core::error::ok);
    const auto sp = vol.statvfs();
    ASSERT_TRUE(sp.has_value());
    EXPECT_GT(sp.value().free_bytes, 64U * 1024U);

    // Inject write failure
    fault_dev.config().fail_next_writes = 1U;
    auto h2 = vol.open("/fault.bin", fs::open_flags::write | fs::open_flags::create);
    EXPECT_EQ(h2.err(), core::error::io_error);

    // Inject device removal
    fault_dev.set_removed(true);
    EXPECT_EQ(vol.stat("/anything").err(), core::error::device_removed);
    fault_dev.set_removed(false);
    ASSERT_EQ(vol.unmount(), core::error::ok);
}

TEST(ExfatVolume, RenameRejectsMovingDirectoryIntoSubtree)
{
    std::vector<uint8_t> raw(2048U * 512U, 0U);
    sim::span_ram_block_device dev(raw);
    exfat_arena arena{};
    exfat_volume vol(dev, arena);

    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(), core::error::ok);
    ASSERT_EQ(vol.mkdir("/a"), core::error::ok);
    ASSERT_EQ(vol.mkdir("/a/b"), core::error::ok);

    EXPECT_EQ(vol.rename("/a", "/a/moved"), core::error::invalid_argument);
    EXPECT_EQ(vol.rename("/a", "/a/b/moved"), core::error::invalid_argument);
    ASSERT_EQ(vol.rename("/a/b", "/b_top"), core::error::ok);
    EXPECT_TRUE(vol.stat("/b_top").has_value());
    ASSERT_EQ(vol.unmount(), core::error::ok);
}

TEST(ExfatVolume, OpenFlagsAppendExclusiveTruncateAndSeekHoleZeroFill)
{
    std::vector<uint8_t> raw(2048U * 512U, 0U);
    sim::span_ram_block_device dev(raw);
    exfat_arena arena{};
    exfat_volume vol(dev, arena);

    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(), core::error::ok);

    // Exclusive create succeeds once, fails on second attempt
    auto h1 = vol.open("/log.bin", fs::open_flags::read | fs::open_flags::write |
                                       fs::open_flags::create | fs::open_flags::exclusive);
    ASSERT_TRUE(h1.has_value());
    EXPECT_EQ(vol.open("/log.bin", fs::open_flags::create | fs::open_flags::exclusive).err(),
              core::error::already_exists);

    // Write 4 bytes, seek to offset 100 (past EOF), write 4 bytes -> bytes [4..99] zero-filled
    ASSERT_TRUE(vol.write(h1.value(), as_bytes("HEAD")).has_value());
    ASSERT_TRUE(vol.seek(h1.value(), 100, fs::seek_origin::set).has_value());
    ASSERT_TRUE(vol.write(h1.value(), as_bytes("TAIL")).has_value());
    ASSERT_EQ(vol.close(h1.value()), core::error::ok);

    // Open with append and write "END"
    auto ha = vol.open("/log.bin", fs::open_flags::read | fs::open_flags::append);
    ASSERT_TRUE(ha.has_value());
    ASSERT_TRUE(vol.write(ha.value(), as_bytes("END")).has_value());
    ASSERT_TRUE(vol.seek(ha.value(), 0, fs::seek_origin::set).has_value());

    std::array<uint8_t, 107U> buf{};
    auto rn = vol.read(ha.value(), buf);
    ASSERT_TRUE(rn.has_value());
    EXPECT_EQ(rn.value(), 107U);
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(buf.data()), 4U), "HEAD");
    for (std::size_t i = 4U; i < 100U; ++i)
    {
        EXPECT_EQ(buf[i], 0U) << "Non-zero hole byte at " << i;
    }
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(buf.data() + 100U), 7U), "TAILEND");
    ASSERT_EQ(vol.close(ha.value()), core::error::ok);

    // Open with truncate clears content to 0
    auto ht = vol.open("/log.bin", fs::open_flags::write | fs::open_flags::truncate);
    ASSERT_TRUE(ht.has_value());
    ASSERT_EQ(vol.close(ht.value()), core::error::ok);
    auto st = vol.stat("/log.bin");
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st.value().size, 0U);
    ASSERT_EQ(vol.unmount(), core::error::ok);
}

TEST(ExfatVolume, HandleExhaustionForFilesAndDirs)
{
    std::vector<uint8_t> raw(2048U * 512U, 0U);
    sim::span_ram_block_device dev(raw);
    exfat_arena arena{};
    exfat_volume vol(dev, arena);

    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(), core::error::ok);

    std::array<fs::backend_handle, exfat_arena::k_max_open_files> fhs{};
    for (std::size_t i = 0U; i < exfat_arena::k_max_open_files; ++i)
    {
        const std::string p = "/f" + std::to_string(i) + ".txt";
        auto r = vol.open(p, fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(r.has_value());
        fhs[i] = r.value();
    }
    EXPECT_EQ(vol.open("/overflow.txt", fs::open_flags::write | fs::open_flags::create).err(),
              core::error::handle_exhausted);
    for (const auto h : fhs)
    {
        ASSERT_EQ(vol.close(h), core::error::ok);
    }

    std::array<fs::backend_handle, exfat_arena::k_max_open_dirs> dhs{};
    for (std::size_t i = 0U; i < exfat_arena::k_max_open_dirs; ++i)
    {
        auto r = vol.opendir("/");
        ASSERT_TRUE(r.has_value());
        dhs[i] = r.value();
    }
    EXPECT_EQ(vol.opendir("/").err(), core::error::handle_exhausted);
    for (const auto d : dhs)
    {
        ASSERT_EQ(vol.closedir(d), core::error::ok);
    }
    ASSERT_EQ(vol.unmount(), core::error::ok);
}

// ── 10. Bidirectional Interop with mkfs.exfat / fsck.exfat ────────────────────

TEST(ExfatVolume, BidirectionalInteropWithExfatprogs)
{
    if (std::system("PATH=\"$PATH:/sbin:/usr/sbin\" command -v mkfs.exfat >/dev/null 2>&1 && "
                    "PATH=\"$PATH:/sbin:/usr/sbin\" command -v fsck.exfat >/dev/null 2>&1") != 0)
    {
        GTEST_SKIP() << "exfatprogs (mkfs.exfat / fsck.exfat) not installed on host";
    }

    // Direction 1: Atlas formats exFAT + writes files -> fsck.exfat validates zero errors
    const char* atlas_img = "/tmp/atlas_exfat_interop_out.img";
    std::remove(atlas_img);
    {
        sim::file_block_device dev;
        ASSERT_EQ(dev.open_or_create(atlas_img, 16384U, 512U, false), core::error::ok);
        exfat_arena arena{};
        exfat_volume vol(dev, arena);
        ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
        ASSERT_EQ(vol.mount(), core::error::ok);
        ASSERT_EQ(vol.mkdir("/logs"), core::error::ok);
        auto h = vol.open("/logs/boot_report.txt", fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        ASSERT_TRUE(vol.write(h.value(), as_bytes("Atlas Native exFAT interop OK\n")).has_value());
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }
    const int fsck_rc = std::system(
        "PATH=\"$PATH:/sbin:/usr/sbin\" fsck.exfat -n /tmp/atlas_exfat_interop_out.img");
    EXPECT_EQ(fsck_rc, 0);
    std::remove(atlas_img);

    // Direction 2: mkfs.exfat formats image -> Atlas mounts, creates file -> fsck.exfat validates
    const char* host_img = "/tmp/atlas_exfat_interop_in.img";
    std::remove(host_img);
    ASSERT_EQ(std::system("truncate -s 8M /tmp/atlas_exfat_interop_in.img && "
                          "PATH=\"$PATH:/sbin:/usr/sbin\" mkfs.exfat /tmp/atlas_exfat_interop_in.img >/dev/null"),
              0);
    {
        sim::file_block_device dev;
        ASSERT_EQ(dev.open_or_create(host_img, 16384U, 512U, false), core::error::ok);
        exfat_arena arena{};
        exfat_volume vol(dev, arena);
        ASSERT_EQ(vol.mount(), core::error::ok);
        auto h = vol.open("/from_atlas.txt", fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        ASSERT_TRUE(vol.write(h.value(), as_bytes("Written by Atlas on mkfs.exfat image")).has_value());
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }
    const int fsck_in_rc = std::system(
        "PATH=\"$PATH:/sbin:/usr/sbin\" fsck.exfat -n /tmp/atlas_exfat_interop_in.img");
    EXPECT_EQ(fsck_in_rc, 0);
    std::remove(host_img);
}

} // namespace

} // namespace atlas::exfat
