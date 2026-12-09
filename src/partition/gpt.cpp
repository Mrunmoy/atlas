// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/partition/gpt.hpp"

#include "atlas/core/byte_order.hpp"
#include "atlas/core/crc.hpp"

#include <array>
#include <cstring>

namespace atlas::partition
{

namespace
{

constexpr uint32_t k_sector_size = 512U;
constexpr uint32_t k_gpt_header_size = 92U;
constexpr uint32_t k_gpt_revision = 0x00010000U;
constexpr uint32_t k_gpt_entry_size = 128U;
constexpr uint32_t k_gpt_entry_count = 128U;
constexpr uint32_t k_gpt_array_sectors = (k_gpt_entry_count * k_gpt_entry_size) / k_sector_size;
constexpr std::array<uint8_t, 8U> k_gpt_sig = {'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'};

struct parsed_header
{
    uint64_t my_lba{0U};
    uint64_t alternate_lba{0U};
    uint64_t first_usable_lba{0U};
    uint64_t last_usable_lba{0U};
    uint64_t entries_lba{0U};
    uint32_t num_entries{0U};
    uint32_t entry_size{0U};
    uint32_t entries_crc32{0U};
};

[[nodiscard]] bool validate_gpt_header(std::span<const uint8_t> sec, uint64_t expected_lba,
                                       uint64_t disk_sectors, parsed_header& out) noexcept
{
    if (sec.size() < k_sector_size)
    {
        return false;
    }
    if (std::memcmp(sec.data(), k_gpt_sig.data(), k_gpt_sig.size()) != 0)
    {
        return false;
    }
    const uint32_t rev = core::read_le32_unchecked(sec.data() + 8U);
    const uint32_t hdr_size = core::read_le32_unchecked(sec.data() + 12U);
    const uint32_t stored_crc = core::read_le32_unchecked(sec.data() + 16U);
    if (rev != k_gpt_revision || hdr_size < k_gpt_header_size || hdr_size > k_sector_size)
    {
        return false;
    }

    // Verify header CRC32 with bytes [16..20) zeroed (UEFI-GPT §5.3.2)
    std::array<uint8_t, k_sector_size> hdr_copy{};
    std::memcpy(hdr_copy.data(), sec.data(), hdr_size);
    hdr_copy[16] = 0U;
    hdr_copy[17] = 0U;
    hdr_copy[18] = 0U;
    hdr_copy[19] = 0U;
    const uint32_t calc_crc = core::crc32_ieee(std::span<const uint8_t>(hdr_copy.data(), hdr_size));
    if (calc_crc != stored_crc)
    {
        return false;
    }

    out.my_lba = core::read_le64_unchecked(sec.data() + 24U);
    out.alternate_lba = core::read_le64_unchecked(sec.data() + 32U);
    out.first_usable_lba = core::read_le64_unchecked(sec.data() + 40U);
    out.last_usable_lba = core::read_le64_unchecked(sec.data() + 48U);
    out.entries_lba = core::read_le64_unchecked(sec.data() + 72U);
    out.num_entries = core::read_le32_unchecked(sec.data() + 80U);
    out.entry_size = core::read_le32_unchecked(sec.data() + 84U);
    out.entries_crc32 = core::read_le32_unchecked(sec.data() + 88U);

    if (out.my_lba != expected_lba || out.entry_size < k_gpt_entry_size ||
        (out.entry_size % 8U) != 0U || out.num_entries == 0U || out.num_entries > 1024U)
    {
        return false;
    }
    if (out.first_usable_lba > out.last_usable_lba || out.last_usable_lba >= disk_sectors)
    {
        return false;
    }
    const uint64_t array_bytes =
        static_cast<uint64_t>(out.num_entries) * static_cast<uint64_t>(out.entry_size);
    const uint64_t array_sectors = (array_bytes + k_sector_size - 1U) / k_sector_size;
    if (out.entries_lba >= disk_sectors || array_sectors > (disk_sectors - out.entries_lba))
    {
        return false;
    }
    return true;
}

[[nodiscard]] core::result<std::size_t>
read_from_header(block::block_device& dev, const parsed_header& hdr,
                 std::span<gpt_partition_entry> out_entries) noexcept
{
    const uint64_t array_bytes =
        static_cast<uint64_t>(hdr.num_entries) * static_cast<uint64_t>(hdr.entry_size);
    const uint64_t array_sectors = (array_bytes + k_sector_size - 1U) / k_sector_size;

    uint32_t running_crc = 0U;
    std::size_t found = 0U;
    std::array<uint8_t, k_sector_size> sec{};
    uint64_t remaining_bytes = array_bytes;

    for (uint64_t s = 0; s < array_sectors; ++s)
    {
        const core::error err = dev.read_sectors(hdr.entries_lba + s, 1U, sec);
        if (err != core::error::ok)
        {
            return err;
        }
        const std::size_t chunk = (remaining_bytes < k_sector_size)
                                      ? static_cast<std::size_t>(remaining_bytes)
                                      : k_sector_size;
        running_crc =
            core::crc32_ieee_update(running_crc, std::span<const uint8_t>(sec.data(), chunk));
        remaining_bytes -= chunk;

        // Parse entries aligned within 512B sectors (standard 128B or 256B/512B entry sizes)
        if ((k_sector_size % hdr.entry_size) == 0U)
        {
            for (std::size_t off = 0; off + hdr.entry_size <= chunk; off += hdr.entry_size)
            {
                const uint8_t* ep = sec.data() + off;
                bool all_zero = true;
                for (std::size_t k = 0; k < 16U; ++k)
                {
                    if (ep[k] != 0U)
                    {
                        all_zero = false;
                        break;
                    }
                }
                if (all_zero)
                {
                    continue;
                }
                if (found < out_entries.size())
                {
                    gpt_partition_entry& dst = out_entries[found];
                    std::memcpy(dst.type_guid.data(), ep, 16U);
                    std::memcpy(dst.unique_guid.data(), ep + 16U, 16U);
                    dst.first_lba = core::read_le64_unchecked(ep + 32U);
                    dst.last_lba = core::read_le64_unchecked(ep + 40U);
                    dst.attributes = core::read_le64_unchecked(ep + 48U);
                    dst.name.clear();
                    for (std::size_t n = 0; n < 36U; ++n)
                    {
                        const uint16_t ch = core::read_le16_unchecked(ep + 56U + (n * 2U));
                        if (ch == 0U)
                        {
                            break;
                        }
                        const char ascii = (ch < 128U) ? static_cast<char>(ch) : '?';
                        const core::error perr = dst.name.push_back(ascii);
                        if (perr != core::error::ok)
                        {
                            break;
                        }
                    }
                    ++found;
                }
            }
        }
    }

    if (running_crc != hdr.entries_crc32)
    {
        return core::error::corrupt_metadata;
    }
    return found;
}

void synthesize_v4_guid(uint64_t seed, uint64_t salt, guid_t& out) noexcept
{
    // Deterministic RFC 4122 v4 GUID derived from caller seed (zero global state).
    uint64_t x = seed ^ 0x9E3779B97F4A7C15ULL;
    uint64_t y = salt ^ 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27U)) * 0x94D049BB133111EBULL;
    x = x ^ (x >> 31U);
    y = (y ^ (y >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    y = (y ^ (y >> 27U)) * 0x94D049BB133111EBULL;
    y = y ^ (y >> 31U);
    for (std::size_t i = 0; i < 8U; ++i)
    {
        out[i] = static_cast<uint8_t>((x >> (i * 8U)) & 0xFFU);
        out[8U + i] = static_cast<uint8_t>((y >> (i * 8U)) & 0xFFU);
    }
    out[7] = static_cast<uint8_t>((out[7] & 0x0FU) | 0x40U);
    out[8] = static_cast<uint8_t>((out[8] & 0x3FU) | 0x80U);
}

void build_gpt_header_sector(std::span<uint8_t, k_sector_size> sec, uint64_t my_lba,
                             uint64_t alt_lba, uint64_t first_usable, uint64_t last_usable,
                             const guid_t& disk_guid, uint64_t entries_lba,
                             uint32_t entries_crc) noexcept
{
    std::memset(sec.data(), 0, sec.size());
    std::memcpy(sec.data(), k_gpt_sig.data(), k_gpt_sig.size());
    const bool ok = core::store_le32(sec, 8U, k_gpt_revision) == core::error::ok &&
                    core::store_le32(sec, 12U, k_gpt_header_size) == core::error::ok &&
                    core::store_le64(sec, 24U, my_lba) == core::error::ok &&
                    core::store_le64(sec, 32U, alt_lba) == core::error::ok &&
                    core::store_le64(sec, 40U, first_usable) == core::error::ok &&
                    core::store_le64(sec, 48U, last_usable) == core::error::ok &&
                    core::store_le64(sec, 72U, entries_lba) == core::error::ok &&
                    core::store_le32(sec, 80U, k_gpt_entry_count) == core::error::ok &&
                    core::store_le32(sec, 84U, k_gpt_entry_size) == core::error::ok &&
                    core::store_le32(sec, 88U, entries_crc) == core::error::ok;
    if (!ok)
    {
        return;
    }
    std::memcpy(sec.data() + 56U, disk_guid.data(), 16U);

    const uint32_t hdr_crc =
        core::crc32_ieee(std::span<const uint8_t>(sec.data(), k_gpt_header_size));
    if (core::store_le32(sec, 16U, hdr_crc) != core::error::ok)
    {
        return;
    }
}

} // namespace

core::result<std::size_t> read_gpt_partitions(block::block_device& dev,
                                              std::span<gpt_partition_entry> out_entries,
                                              bool* used_backup) noexcept
{
    const block::block_device_info bi = dev.info();
    if (bi.sector_size != k_sector_size ||
        bi.sector_count < k_gpt_first_usable_lba + k_gpt_backup_reserved_sectors + 1U)
    {
        return core::error::invalid_argument;
    }

    if (used_backup != nullptr)
    {
        *used_backup = false;
    }

    // Try Primary GPT at LBA 1
    std::array<uint8_t, k_sector_size> sec{};
    parsed_header hdr{};
    if (dev.read_sectors(1U, 1U, sec) == core::error::ok &&
        validate_gpt_header(sec, 1U, bi.sector_count, hdr))
    {
        auto res = read_from_header(dev, hdr, out_entries);
        if (res.has_value())
        {
            return res;
        }
    }

    // Fallback to Backup GPT at last LBA (UEFI-GPT §5.3.2)
    const uint64_t backup_lba = bi.sector_count - 1U;
    const core::error berr = dev.read_sectors(backup_lba, 1U, sec);
    if (berr != core::error::ok)
    {
        return berr;
    }
    if (!validate_gpt_header(sec, backup_lba, bi.sector_count, hdr))
    {
        return core::error::corrupt_metadata;
    }
    auto backup_res = read_from_header(dev, hdr, out_entries);
    if (backup_res.has_value() && used_backup != nullptr)
    {
        *used_backup = true;
    }
    return backup_res;
}

core::result<partition_extent> find_gpt_partition_by_type(block::block_device& dev,
                                                          const guid_t& type_guid) noexcept
{
    std::array<gpt_partition_entry, 16U> entries{};
    auto count_res = read_gpt_partitions(dev, entries);
    if (!count_res.has_value())
    {
        return count_res.err();
    }
    const block::block_device_info bi = dev.info();
    for (std::size_t i = 0; i < count_res.value(); ++i)
    {
        if (entries[i].type_guid == type_guid)
        {
            if (entries[i].last_lba < entries[i].first_lba ||
                entries[i].last_lba >= bi.sector_count)
            {
                return core::error::corrupt_metadata;
            }
            return partition_extent{
                .first_lba = entries[i].first_lba,
                .sector_count = entries[i].sector_count(),
            };
        }
    }
    return core::error::not_found;
}

core::error write_single_partition_gpt(block::block_device& dev,
                                       const gpt_single_partition_spec& spec,
                                       destructive_authorization auth) noexcept
{
    if (!auth.confirmed)
    {
        return core::error::authorization_required;
    }
    const block::block_device_info bi = dev.info();
    if (bi.sector_size != k_sector_size ||
        bi.sector_count < k_gpt_first_usable_lba + k_gpt_backup_reserved_sectors + 1U)
    {
        return core::error::invalid_argument;
    }

    const uint64_t last_usable = bi.sector_count - 1U - k_gpt_backup_reserved_sectors;
    const uint64_t part_first = spec.first_lba;
    const uint64_t part_count =
        (spec.sector_count == 0U) ? (last_usable - part_first + 1U) : spec.sector_count;
    if (part_first < k_gpt_first_usable_lba || part_count == 0U ||
        part_first + part_count - 1U > last_usable)
    {
        return core::error::invalid_argument;
    }

    // 1. Write Protective MBR at LBA 0
    const core::error mbr_err = write_protective_mbr(dev, auth);
    if (mbr_err != core::error::ok)
    {
        return mbr_err;
    }

    guid_t disk_guid{};
    guid_t part_guid{};
    synthesize_v4_guid(spec.guid_seed, 1U, disk_guid);
    synthesize_v4_guid(spec.guid_seed, 2U, part_guid);

    // 2. Build first sector of entry array (entry 0 populated, entries 1..127 zeroed)
    std::array<uint8_t, k_sector_size> first_entry_sec{};
    std::memcpy(first_entry_sec.data(), spec.type_guid.data(), 16U);
    std::memcpy(first_entry_sec.data() + 16U, part_guid.data(), 16U);
    (void)core::store_le64(first_entry_sec, 32U, part_first);
    (void)core::store_le64(first_entry_sec, 40U, part_first + part_count - 1U);
    (void)core::store_le64(first_entry_sec, 48U, 0U);
    const std::size_t name_len = (spec.name.size() < 36U) ? spec.name.size() : 36U;
    for (std::size_t i = 0; i < name_len; ++i)
    {
        (void)core::store_le16(first_entry_sec, 56U + (i * 2U),
                               static_cast<uint16_t>(static_cast<uint8_t>(spec.name[i])));
    }

    // Compute CRC32 across all 32 sectors of the 128-entry array
    std::array<uint8_t, k_sector_size> zero_sec{};
    uint32_t entries_crc = core::crc32_ieee(first_entry_sec);
    for (uint32_t s = 1U; s < k_gpt_array_sectors; ++s)
    {
        entries_crc = core::crc32_ieee_update(entries_crc, zero_sec);
    }

    const uint64_t backup_hdr_lba = bi.sector_count - 1U;
    const uint64_t backup_entries_lba = backup_hdr_lba - k_gpt_array_sectors;

    // 3. Write Primary & Backup Entry Arrays
    for (uint32_t s = 0U; s < k_gpt_array_sectors; ++s)
    {
        const std::span<const uint8_t> payload = (s == 0U)
                                                     ? std::span<const uint8_t>(first_entry_sec)
                                                     : std::span<const uint8_t>(zero_sec);
        const core::error e_pri = dev.write_sectors(2U + s, 1U, payload);
        if (e_pri != core::error::ok)
        {
            return e_pri;
        }
        const core::error e_bak = dev.write_sectors(backup_entries_lba + s, 1U, payload);
        if (e_bak != core::error::ok)
        {
            return e_bak;
        }
    }

    // 4. Write Primary Header (LBA 1) and Backup Header (last LBA)
    std::array<uint8_t, k_sector_size> hdr_sec{};
    build_gpt_header_sector(hdr_sec, 1U, backup_hdr_lba, k_gpt_first_usable_lba, last_usable,
                            disk_guid, 2U, entries_crc);
    const core::error h_pri = dev.write_sectors(1U, 1U, hdr_sec);
    if (h_pri != core::error::ok)
    {
        return h_pri;
    }

    build_gpt_header_sector(hdr_sec, backup_hdr_lba, 1U, k_gpt_first_usable_lba, last_usable,
                            disk_guid, backup_entries_lba, entries_crc);
    const core::error h_bak = dev.write_sectors(backup_hdr_lba, 1U, hdr_sec);
    if (h_bak != core::error::ok)
    {
        return h_bak;
    }

    return dev.sync();
}

} // namespace atlas::partition
