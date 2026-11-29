// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/gpt.hpp"

#include "fs/hfsplus/mac_time.hpp"
#include "fs/hfsplus/on_disk.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace elysium
{
namespace fs
{
// ── file-local ───────────────────────────────────────────────
namespace
{
constexpr std::uint32_t k_gpt_header_size = 92;
constexpr std::uint32_t k_gpt_entry_size = 128;
constexpr std::uint32_t k_gpt_entry_count = 128;
constexpr std::uint32_t k_gpt_entries_bytes = k_gpt_entry_size * k_gpt_entry_count;
constexpr std::uint32_t k_gpt_entry_sectors = k_gpt_entries_bytes / k_sector_size; // 32
constexpr std::uint32_t k_primary_header_lba = 1;
constexpr std::uint32_t k_primary_entries_lba = 2;
constexpr std::uint32_t k_first_usable_lba = k_primary_entries_lba + k_gpt_entry_sectors; // 34

// Seeded per format so two cards do not share disk/partition identities.
// g_gptFormatSeq alone resets to 0 on every reboot; combined with a
// stack address (identical across boots with no ASLR on bare-metal) and
// otherwise-identical disk/partition parameters, two boards formatted
// with the same fixed configuration on their respective first boots
// would otherwise derive the exact same seed. RTC seconds (real wall
// clock, differs across boots whenever the RTC is running) closes that
// gap; see gpt_format_seed().
std::uint32_t g_gpt_format_seq = 0;

std::uint64_t gpt_format_seed(std::uint32_t disk_sectors, std::uint32_t partition_first_lba,
                              std::uint32_t partition_sector_count, std::uint32_t format_seq,
                              std::uint32_t rtc_seconds, std::uintptr_t stack_addr)
{
    return (static_cast<std::uint64_t>(disk_sectors) << 32) ^
           (static_cast<std::uint64_t>(partition_first_lba) << 16) ^ partition_sector_count ^
           (static_cast<std::uint64_t>(format_seq) * 0xD1B54A32Dull) ^
           (static_cast<std::uint64_t>(rtc_seconds) << 24) ^ static_cast<std::uint64_t>(stack_addr);
}

void store_le16(std::uint8_t* p, std::uint16_t v)
{
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
}

void store_le32(std::uint8_t* p, std::uint32_t v)
{
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
    p[2] = static_cast<std::uint8_t>(v >> 16);
    p[3] = static_cast<std::uint8_t>(v >> 24);
}

void store_le64(std::uint8_t* p, std::uint64_t v)
{
    for (int i = 0; i < 8; ++i)
    {
        p[i] = static_cast<std::uint8_t>(v >> (8 * i));
    }
}

std::uint32_t load_le32(const std::uint8_t* p)
{
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t split_mix64(std::uint64_t& state)
{
    state += 0x9E3779B97F4A7C15ull;
    std::uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

// RFC 4122 variant-1 version-4 shaped GUID from a 64-bit seed.
void fill_guid(std::uint8_t out[16], std::uint64_t seed)
{
    const std::uint64_t a = split_mix64(seed);
    const std::uint64_t b = split_mix64(seed);
    for (int i = 0; i < 8; ++i)
    {
        out[i] = static_cast<std::uint8_t>(a >> (8 * i));
        out[8 + i] = static_cast<std::uint8_t>(b >> (8 * i));
    }
    out[6] = static_cast<std::uint8_t>((out[6] & 0x0Fu) | 0x40u);
    out[8] = static_cast<std::uint8_t>((out[8] & 0x3Fu) | 0x80u);
}

std::uint32_t crc32_update(std::uint32_t crc, const std::uint8_t* data, std::size_t len)
{
    for (std::size_t i = 0; i < len; ++i)
    {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b)
        {
            const std::uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return crc;
}

std::uint32_t crc32(const std::uint8_t* data, std::size_t len)
{
    return ~crc32_update(0xFFFFFFFFu, data, len);
}

std::int32_t write_sectors(block_device* dev, std::uint32_t lba, const std::uint8_t* buf,
                           std::uint32_t count)
{
    if (dev == nullptr || dev->write == nullptr)
    {
        return k_fs_err_invalid;
    }
    return dev->write(lba, buf, count) == 0 ? k_fs_ok : k_fs_err_io;
}

void fill_protective_mbr(std::uint8_t* sec, std::uint32_t disk_sectors)
{
    std::memset(sec, 0, k_sector_size);
    std::uint8_t* e = sec + 446;
    e[4] = 0xEE;
    // Start at LBA 1; size covers the rest of the disk (capped at 32-bit).
    store_le32(e + 8, 1);
    const std::uint32_t size = disk_sectors > 1 ? (disk_sectors - 1) : 0;
    store_le32(e + 12, size);
    sec[510] = 0x55;
    sec[511] = 0xAA;
}

void fill_partition_entry(std::uint8_t* entry, std::uint32_t first_lba, std::uint32_t last_lba,
                          const std::uint8_t part_guid[16])
{
    std::memset(entry, 0, k_gpt_entry_size);
    std::memcpy(entry + 0, k_gpt_type_guid_apple_hfs_plus, 16);
    std::memcpy(entry + 16, part_guid, 16);
    store_le64(entry + 32, first_lba);
    store_le64(entry + 40, last_lba);
    // UTF-16LE name "Elysium"
    static constexpr char16_t k_name[] = u"Elysium";
    for (std::size_t i = 0; i < sizeof(k_name) / sizeof(k_name[0]) - 1; ++i)
    {
        store_le16(entry + 56 + static_cast<std::uint32_t>(i) * 2,
                   static_cast<std::uint16_t>(k_name[i]));
    }
}

void fill_header(std::uint8_t* sec, std::uint64_t my_lba, std::uint64_t alt_lba,
                 std::uint64_t first_usable, std::uint64_t last_usable, std::uint64_t entry_lba,
                 std::uint32_t entries_crc, const std::uint8_t disk_guid[16])
{
    std::memset(sec, 0, k_sector_size);
    std::memcpy(sec, "EFI PART", 8);
    store_le32(sec + 8, 0x00010000u);
    store_le32(sec + 12, k_gpt_header_size);
    // header CRC left 0 for now
    store_le64(sec + 24, my_lba);
    store_le64(sec + 32, alt_lba);
    store_le64(sec + 40, first_usable);
    store_le64(sec + 48, last_usable);
    std::memcpy(sec + 56, disk_guid, 16);
    store_le64(sec + 72, entry_lba);
    store_le32(sec + 80, k_gpt_entry_count);
    store_le32(sec + 84, k_gpt_entry_size);
    store_le32(sec + 88, entries_crc);
    const std::uint32_t hdr_crc = crc32(sec, k_gpt_header_size);
    store_le32(sec + 16, hdr_crc);
}
} // namespace

const std::uint8_t k_gpt_type_guid_apple_hfs_plus[16] = {
    0x00, 0x53, 0x46, 0x48, 0x00, 0x00, 0xAA, 0x11, 0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC};

// ── layout ───────────────────────────────────────────────────
std::uint32_t hfs_plus_formatted_sector_count(std::uint32_t device_sector_count)
{
    const std::uint64_t vol_bytes = static_cast<std::uint64_t>(device_sector_count) * k_sector_size;
    if (vol_bytes < 768u * 1024u)
    {
        return 0;
    }
    // Align down to whole 4 KiB allocation blocks.
    const std::uint64_t blocks = vol_bytes / hfsplus::k_default_block_size;
    if (blocks == 0 || blocks > 0xFFFFFFFFull / (hfsplus::k_default_block_size / k_sector_size))
    {
        return 0;
    }
    return static_cast<std::uint32_t>(blocks) * (hfsplus::k_default_block_size / k_sector_size);
}

// ── write ────────────────────────────────────────────────────
std::int32_t write_protective_gpt_for_hfs_plus(block_device* dev, std::uint32_t partition_first_lba,
                                               std::uint32_t partition_sector_count)
{
    if (dev == nullptr || dev->sector_count == nullptr || partition_sector_count == 0)
    {
        return k_fs_err_invalid;
    }

    const std::uint32_t disk_sectors = dev->sector_count();
    if (disk_sectors < k_first_usable_lba + k_gpt_entry_sectors + 2)
    {
        return k_fs_err_invalid;
    }

    const std::uint32_t backup_header_lba = disk_sectors - 1;
    const std::uint32_t backup_entries_lba = disk_sectors - 1 - k_gpt_entry_sectors;
    const std::uint32_t last_usable = backup_entries_lba - 1;

    // partition_first_lba > last_usable must be checked BEFORE the subtraction
    // below: for partition_first_lba > last_usable, `last_usable - partition_first_lba`
    // underflows in uint32_t arithmetic and can wrap into a value the size
    // check no longer rejects.
    if (partition_first_lba < k_first_usable_lba || partition_first_lba > last_usable ||
        partition_sector_count > last_usable - partition_first_lba + 1)
    {
        return k_fs_err_invalid;
    }

    const std::uint32_t partition_last_lba = partition_first_lba + partition_sector_count - 1;
    if (partition_last_lba > last_usable)
    {
        return k_fs_err_invalid;
    }

    std::uint8_t disk_guid[16]{};
    std::uint8_t part_guid[16]{};
    const std::uint64_t seed = gpt_format_seed(
        disk_sectors, partition_first_lba, partition_sector_count, ++g_gpt_format_seq,
        hfsplus::mac_time::now(), reinterpret_cast<std::uintptr_t>(&disk_guid));
    fill_guid(disk_guid, seed);
    fill_guid(part_guid, seed ^ 0xA5A5A5A5A5A5A5A5ull);

    // Keep stack tiny: CLI thread is 16 KiB. CRC the 16 KiB entry array by
    // hashing one sector at a time (only the first entry is non-zero).
    std::array<std::uint8_t, k_sector_size> sector{};
    std::array<std::uint8_t, k_sector_size> zero{};
    fill_partition_entry(sector.data(), partition_first_lba, partition_last_lba, part_guid);
    std::uint32_t entries_crc = crc32_update(0xFFFFFFFFu, sector.data(), k_sector_size);
    for (std::uint32_t s = 1; s < k_gpt_entry_sectors; ++s)
    {
        entries_crc = crc32_update(entries_crc, zero.data(), k_sector_size);
    }
    entries_crc = ~entries_crc;

    fill_protective_mbr(sector.data(), disk_sectors);
    std::int32_t rc = write_sectors(dev, 0, sector.data(), 1);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    // Primary entry array at LBA 2 (sector 0 = first entry, rest zero).
    std::memset(sector.data(), 0, sector.size());
    fill_partition_entry(sector.data(), partition_first_lba, partition_last_lba, part_guid);
    rc = write_sectors(dev, k_primary_entries_lba, sector.data(), 1);
    if (rc != k_fs_ok)
    {
        return rc;
    }
    for (std::uint32_t s = 1; s < k_gpt_entry_sectors; ++s)
    {
        rc = write_sectors(dev, k_primary_entries_lba + s, zero.data(), 1);
        if (rc != k_fs_ok)
        {
            return rc;
        }
    }

    fill_header(sector.data(), k_primary_header_lba, backup_header_lba, k_first_usable_lba,
                last_usable, k_primary_entries_lba, entries_crc, disk_guid);
    rc = write_sectors(dev, k_primary_header_lba, sector.data(), 1);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    // Backup entry array then backup header.
    std::memset(sector.data(), 0, sector.size());
    fill_partition_entry(sector.data(), partition_first_lba, partition_last_lba, part_guid);
    rc = write_sectors(dev, backup_entries_lba, sector.data(), 1);
    if (rc != k_fs_ok)
    {
        return rc;
    }
    for (std::uint32_t s = 1; s < k_gpt_entry_sectors; ++s)
    {
        rc = write_sectors(dev, backup_entries_lba + s, zero.data(), 1);
        if (rc != k_fs_ok)
        {
            return rc;
        }
    }

    fill_header(sector.data(), backup_header_lba, k_primary_header_lba, k_first_usable_lba,
                last_usable, backup_entries_lba, entries_crc, disk_guid);
    return write_sectors(dev, backup_header_lba, sector.data(), 1);
}

// ── file-local ───────────────────────────────────────────────
namespace
{
// Reads the GPT header at header_lba, validates it, and scans its entry
// array for the largest valid Apple_HFS partition. Factored out of
// find_apple_hfs_partition so it can be retried against the backup
// header/entry array at the tail of the disk if the primary copy is
// unreadable or fails validation.
std::int32_t scan_gpt_at_header(block_device* dev, std::uint32_t header_lba,
                                std::uint32_t* first_lba_out, std::uint32_t* sector_count_out)
{
    std::array<std::uint8_t, k_sector_size> sector{};
    if (dev->read(header_lba, sector.data(), 1) != 0)
    {
        return k_fs_err_io;
    }
    if (std::memcmp(sector.data(), "EFI PART", 8) != 0)
    {
        return k_fs_err_not_found;
    }

    const std::uint32_t entry_count = static_cast<std::uint32_t>(sector[80]) |
                                      (static_cast<std::uint32_t>(sector[81]) << 8) |
                                      (static_cast<std::uint32_t>(sector[82]) << 16) |
                                      (static_cast<std::uint32_t>(sector[83]) << 24);
    const std::uint32_t entry_size = static_cast<std::uint32_t>(sector[84]) |
                                     (static_cast<std::uint32_t>(sector[85]) << 8) |
                                     (static_cast<std::uint32_t>(sector[86]) << 16) |
                                     (static_cast<std::uint32_t>(sector[87]) << 24);
    std::uint64_t entry_lba = 0;
    for (std::size_t i = 0; i < 8u; ++i)
    {
        entry_lba |= static_cast<std::uint64_t>(sector[72u + i]) << (8u * i);
    }

    if (entry_count == 0 || entry_size < 128 || entry_size > k_sector_size ||
        entry_lba > 0xFFFFFFFFull)
    {
        return k_fs_err_corrupt;
    }

    // Verify the header's own CRC32 (UEFI spec: computed over the first
    // header_size bytes with that field itself zeroed) before trusting
    // entry_count/entry_size/entry_lba or any partition entry sourced from
    // this otherwise-unauthenticated structure.
    const std::uint32_t header_size = load_le32(sector.data() + 12);
    if (header_size < k_gpt_header_size || header_size > k_sector_size)
    {
        return k_fs_err_corrupt;
    }
    {
        const std::uint32_t stored_header_crc = load_le32(sector.data() + 16);
        std::array<std::uint8_t, k_sector_size> hdr_copy = sector;
        std::memset(hdr_copy.data() + 16, 0, 4);
        if (crc32(hdr_copy.data(), header_size) != stored_header_crc)
        {
            return k_fs_err_corrupt;
        }
    }

    // Verify the partition-entry-array CRC32 the header itself declares
    // (offset 88) before trusting any individual entry's fields. Capped
    // at 128 entries like the scan loop below -- entry_size is now bounded
    // to <= k_sector_size, so this is at most 128 sector reads, not an
    // unbounded scan driven by a corrupted entry_count.
    {
        const std::uint32_t stored_entries_crc = load_le32(sector.data() + 88);
        const std::uint32_t entry_count_for_crc = std::min<std::uint32_t>(entry_count, 128);
        const std::uint32_t entries_bytes = entry_count_for_crc * entry_size;
        const std::uint32_t entry_sectors = (entries_bytes + k_sector_size - 1) / k_sector_size;
        std::array<std::uint8_t, k_sector_size> entry_sector{};
        std::uint32_t crc = 0xFFFFFFFFu;
        for (std::uint32_t s = 0; s < entry_sectors; ++s)
        {
            if (dev->read(static_cast<std::uint32_t>(entry_lba) + s, entry_sector.data(), 1) != 0)
            {
                return k_fs_err_io;
            }
            crc = crc32_update(crc, entry_sector.data(), k_sector_size);
        }
        if (entry_sectors == 0 || (~crc) != stored_entries_crc)
        {
            return k_fs_err_corrupt;
        }
    }

    const std::uint32_t entries_per_sector = k_sector_size / entry_size;
    if (entries_per_sector == 0)
    {
        return k_fs_err_corrupt;
    }

    bool found = false;
    std::uint32_t best_first = 0;
    std::uint32_t best_count = 0;

    for (std::uint32_t i = 0; i < entry_count && i < 128; ++i)
    {
        const std::uint32_t sector_index = i / entries_per_sector;
        const std::uint32_t slot = i % entries_per_sector;
        if (dev->read(static_cast<std::uint32_t>(entry_lba) + sector_index, sector.data(), 1) != 0)
        {
            return k_fs_err_io;
        }

        const std::uint8_t* entry = sector.data() + slot * entry_size;
        bool empty = true;
        for (std::uint32_t b = 0; b < 16; ++b)
        {
            if (entry[b] != 0)
            {
                empty = false;
                break;
            }
        }
        if (empty)
        {
            continue;
        }

        if (std::memcmp(entry, k_gpt_type_guid_apple_hfs_plus, 16) != 0)
        {
            continue;
        }

        std::uint64_t start = 0;
        std::uint64_t end = 0;
        for (int b = 0; b < 8; ++b)
        {
            start |= static_cast<std::uint64_t>(entry[32 + b]) << (8 * b);
            end |= static_cast<std::uint64_t>(entry[40 + b]) << (8 * b);
        }
        if (end < start || start > 0xFFFFFFFFull || (end - start + 1) > 0xFFFFFFFFull)
        {
            continue;
        }

        const std::uint32_t first = static_cast<std::uint32_t>(start);
        const std::uint32_t count = static_cast<std::uint32_t>(end - start + 1);

        // Volume header lives 1024 bytes into the partition.
        if (count < 3)
        {
            continue;
        }
        if (dev->read(first + 2, sector.data(), 1) != 0)
        {
            return k_fs_err_io;
        }
        if (!(sector[0] == 'H' && (sector[1] == '+' || sector[1] == 'X')))
        {
            continue;
        }

        if (!found || count > best_count)
        {
            found = true;
            best_first = first;
            best_count = count;
        }
    }

    if (!found)
    {
        return k_fs_err_not_found;
    }

    *first_lba_out = best_first;
    *sector_count_out = best_count;
    return k_fs_ok;
}
} // namespace

// ── lookup ───────────────────────────────────────────────────
std::int32_t find_apple_hfs_partition(block_device* dev, std::uint32_t* first_lba,
                                      std::uint32_t* sector_count)
{
    if (dev == nullptr || dev->read == nullptr || first_lba == nullptr || sector_count == nullptr)
    {
        return k_fs_err_invalid;
    }

    const std::int32_t primary =
        scan_gpt_at_header(dev, k_primary_header_lba, first_lba, sector_count);
    if (primary == k_fs_ok)
    {
        return k_fs_ok;
    }

    // Primary header/entry array unreadable or invalid -- fall back to the
    // mirrored backup copy at the tail of the disk that
    // write_protective_gpt_for_hfs_plus always writes, rather than treating the
    // volume as unmountable while a perfectly good backup GPT exists.
    if (dev->sector_count == nullptr)
    {
        return primary;
    }
    const std::uint32_t disk_sectors = dev->sector_count();
    if (disk_sectors == 0 || disk_sectors - 1 == k_primary_header_lba)
    {
        return primary;
    }

    return scan_gpt_at_header(dev, disk_sectors - 1, first_lba, sector_count);
}

// ── test ─────────────────────────────────────────────────────
void reset_gpt_format_seq_for_test()
{
    g_gpt_format_seq = 0;
}

} // namespace fs
} // namespace elysium
