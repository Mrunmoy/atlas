// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file exfat_types.hpp
/// @brief Authoritative Microsoft exFAT on-disk structures, constants, and checksum helpers.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace atlas::exfat
{

// ── Boot region layout (Microsoft exFAT Spec Section 3) ───────────────────────

inline constexpr uint32_t k_boot_region_sectors = 12U;
inline constexpr uint32_t k_main_boot_sector = 0U;
inline constexpr uint32_t k_main_ext_boot_start = 1U;
inline constexpr uint32_t k_main_ext_boot_count = 8U;
inline constexpr uint32_t k_main_oem_params_sector = 9U;
inline constexpr uint32_t k_main_reserved_sector = 10U;
inline constexpr uint32_t k_main_checksum_sector = 11U;
inline constexpr uint32_t k_backup_boot_sector = 12U;
inline constexpr uint32_t k_backup_checksum_sector = 23U;

inline constexpr std::array<uint8_t, 3U> k_jump_boot = {0xEBU, 0x76U, 0x90U};
inline constexpr std::array<uint8_t, 8U> k_fs_name = {'E', 'X', 'F', 'A', 'T', ' ', ' ', ' '};

inline constexpr uint16_t k_boot_signature = 0xAA55U;
inline constexpr uint32_t k_ext_boot_signature = 0xAA550000U;
inline constexpr uint16_t k_fs_revision_1_00 = 0x0100U;

inline constexpr uint8_t k_min_sector_shift = 9U;       // 512 bytes
inline constexpr uint8_t k_max_sector_shift = 12U;      // 4096 bytes
inline constexpr uint8_t k_max_cluster_shift_sum = 25U; // 32 MiB max cluster size

// Main/Backup Boot Sector field offsets (Section 3.1)
inline constexpr std::size_t k_bpb_jump_boot = 0U;
inline constexpr std::size_t k_bpb_fs_name = 3U;
inline constexpr std::size_t k_bpb_must_be_zero = 11U;
inline constexpr std::size_t k_bpb_must_be_zero_len = 53U;
inline constexpr std::size_t k_bpb_partition_offset = 64U;
inline constexpr std::size_t k_bpb_volume_length = 72U;
inline constexpr std::size_t k_bpb_fat_offset = 80U;
inline constexpr std::size_t k_bpb_fat_length = 84U;
inline constexpr std::size_t k_bpb_cluster_heap_offset = 88U;
inline constexpr std::size_t k_bpb_cluster_count = 92U;
inline constexpr std::size_t k_bpb_root_dir_cluster = 96U;
inline constexpr std::size_t k_bpb_volume_serial = 100U;
inline constexpr std::size_t k_bpb_fs_revision = 104U;
inline constexpr std::size_t k_bpb_volume_flags = 106U;
inline constexpr std::size_t k_bpb_bytes_per_sector_shift = 108U;
inline constexpr std::size_t k_bpb_sectors_per_cluster_shift = 109U;
inline constexpr std::size_t k_bpb_number_of_fats = 110U;
inline constexpr std::size_t k_bpb_drive_select = 111U;
inline constexpr std::size_t k_bpb_percent_in_use = 112U;
inline constexpr std::size_t k_bpb_reserved = 113U;
inline constexpr std::size_t k_bpb_boot_code = 120U;
inline constexpr std::size_t k_bpb_boot_signature = 510U;

// VolumeFlags bitmasks (Section 3.1.14)
inline constexpr uint16_t k_vflag_active_fat = 0x0001U;
inline constexpr uint16_t k_vflag_volume_dirty = 0x0002U;
inline constexpr uint16_t k_vflag_media_failure = 0x0004U;
inline constexpr uint16_t k_vflag_clear_to_zero = 0x0008U;

// ── FAT constants (Section 4) ─────────────────────────────────────────────────

inline constexpr uint32_t k_fat_entry_free = 0x00000000U;
inline constexpr uint32_t k_fat_entry_bad = 0xFFFFFFF7U;
inline constexpr uint32_t k_fat_entry_media = 0xFFFFFFF8U;
inline constexpr uint32_t k_fat_entry_eoc = 0xFFFFFFFFU;
inline constexpr uint32_t k_first_data_cluster = 2U;
inline constexpr uint32_t k_max_cluster_number = 0xFFFFFFF6U;
inline constexpr uint32_t k_max_cluster_count = 0xFFFFFFF5U;

// ── Directory entry constants (Sections 6 & 7) ────────────────────────────────

inline constexpr uint32_t k_dir_entry_size = 32U;
inline constexpr uint8_t k_entry_end = 0x00U;
inline constexpr uint8_t k_entry_in_use_mask = 0x80U;
inline constexpr uint8_t k_entry_category_mask = 0x40U;
inline constexpr uint8_t k_entry_importance_mask = 0x20U;

// Primary critical directory entry types
inline constexpr uint8_t k_entry_alloc_bitmap = 0x81U;
inline constexpr uint8_t k_entry_upcase_table = 0x82U;
inline constexpr uint8_t k_entry_volume_label = 0x83U;
inline constexpr uint8_t k_entry_file = 0x85U;

// Secondary critical directory entry types
inline constexpr uint8_t k_entry_stream_ext = 0xC0U;
inline constexpr uint8_t k_entry_file_name = 0xC1U;

// Secondary benign directory entry types
inline constexpr uint8_t k_entry_vendor_ext = 0xE0U;
inline constexpr uint8_t k_entry_vendor_alloc = 0xE1U;

// Filename & entry-set limits
inline constexpr std::size_t k_max_name_chars = 255U;
inline constexpr std::size_t k_chars_per_name_entry = 15U;
inline constexpr std::size_t k_max_name_entries = 17U;    // ceil(255 / 15)
inline constexpr std::size_t k_max_secondary_count = 18U; // 1 StreamExt + 17 FileName
inline constexpr std::size_t k_max_entry_set_count = 19U; // 1 File + 18 Secondary

// FileAttributes bitmasks (Section 7.4.2)
inline constexpr uint16_t k_attr_read_only = 0x0001U;
inline constexpr uint16_t k_attr_hidden = 0x0002U;
inline constexpr uint16_t k_attr_system = 0x0004U;
inline constexpr uint16_t k_attr_directory = 0x0010U;
inline constexpr uint16_t k_attr_archive = 0x0020U;

// GeneralSecondaryFlags bitmasks (Section 7.6.1)
inline constexpr uint8_t k_sflag_allocation_possible = 0x01U;
inline constexpr uint8_t k_sflag_no_fat_chain = 0x02U;

// Allocation Bitmap Flags (Section 7.1.1)
inline constexpr uint8_t k_bitmap_flag_second = 0x01U;

// ── Parsed in-memory descriptors ──────────────────────────────────────────────

/// Parsed Main/Backup Boot Sector fields (Section 3.1).
struct boot_sector
{
    uint64_t partition_offset{0U};
    uint64_t volume_length{0U};
    uint32_t fat_offset{0U};
    uint32_t fat_length{0U};
    uint32_t cluster_heap_offset{0U};
    uint32_t cluster_count{0U};
    uint32_t root_dir_cluster{0U};
    uint32_t volume_serial{0U};
    uint16_t fs_revision{0U};
    uint16_t volume_flags{0U};
    uint8_t bytes_per_sector_shift{0U};
    uint8_t sectors_per_cluster_shift{0U};
    uint8_t number_of_fats{0U};
    uint8_t drive_select{0U};
    uint8_t percent_in_use{0xFFU};

    [[nodiscard]] constexpr uint32_t bytes_per_sector() const noexcept
    {
        return (bytes_per_sector_shift >= k_min_sector_shift &&
                bytes_per_sector_shift <= k_max_sector_shift)
                   ? (1U << bytes_per_sector_shift)
                   : 0U;
    }

    [[nodiscard]] constexpr uint32_t sectors_per_cluster() const noexcept
    {
        return (sectors_per_cluster_shift <= k_max_cluster_shift_sum)
                   ? (1U << sectors_per_cluster_shift)
                   : 0U;
    }

    [[nodiscard]] constexpr uint32_t bytes_per_cluster() const noexcept
    {
        return (bytes_per_sector_shift >= k_min_sector_shift &&
                bytes_per_sector_shift <= k_max_sector_shift &&
                static_cast<uint32_t>(bytes_per_sector_shift) +
                        static_cast<uint32_t>(sectors_per_cluster_shift) <=
                    k_max_cluster_shift_sum)
                   ? (1U << (bytes_per_sector_shift + sectors_per_cluster_shift))
                   : 0U;
    }
};

/// Parsed 0x81 Allocation Bitmap directory entry (Section 7.1).
struct alloc_bitmap_entry
{
    uint8_t flags{0U};
    uint32_t first_cluster{0U};
    uint64_t data_length{0U};
};

/// Parsed 0x82 Up-Case Table directory entry (Section 7.2).
struct upcase_table_entry
{
    uint32_t checksum{0U};
    uint32_t first_cluster{0U};
    uint64_t data_length{0U};
};

/// Parsed 0x85 File + 0xC0 Stream Extension metadata (Sections 7.4 & 7.6).
struct file_entry_info
{
    uint8_t secondary_count{0U};
    uint16_t set_checksum{0U};
    uint16_t attributes{0U};
    uint32_t create_timestamp{0U};
    uint32_t modify_timestamp{0U};
    uint32_t access_timestamp{0U};
    uint8_t create_10ms{0U};
    uint8_t modify_10ms{0U};
    uint8_t create_utc_offset{0U};
    uint8_t modify_utc_offset{0U};
    uint8_t access_utc_offset{0U};

    uint8_t general_secondary_flags{0U};
    uint8_t name_length{0U};
    uint16_t name_hash{0U};
    uint64_t valid_data_length{0U};
    uint32_t first_cluster{0U};
    uint64_t data_length{0U};

    [[nodiscard]] constexpr bool is_directory() const noexcept
    {
        return (attributes & k_attr_directory) != 0U;
    }

    [[nodiscard]] constexpr bool no_fat_chain() const noexcept
    {
        return (general_secondary_flags & k_sflag_no_fat_chain) != 0U;
    }
};

// ── Authoritative exFAT checksum & hash algorithms ────────────────────────────

/// Incremental step for Microsoft exFAT Boot Checksum (Section 3.4).
/// For sector_index == 0, skips byte offsets 106, 107 (VolumeFlags) and 112 (PercentInUse).
[[nodiscard]] constexpr uint32_t boot_checksum_step(uint32_t checksum,
                                                    std::span<const uint8_t> sector_data,
                                                    uint32_t sector_index) noexcept
{
    for (std::size_t i = 0U; i < sector_data.size(); ++i)
    {
        if (sector_index == 0U &&
            (i == k_bpb_volume_flags || i == k_bpb_volume_flags + 1U || i == k_bpb_percent_in_use))
        {
            continue;
        }
        checksum = ((checksum & 1U) != 0U ? 0x80000000U : 0U) + (checksum >> 1U) +
                   static_cast<uint32_t>(sector_data[i]);
    }
    return checksum;
}

/// Compute Microsoft exFAT Boot Checksum over contiguous sectors 0..10 (11 * bytes_per_sector
/// bytes).
[[nodiscard]] constexpr uint32_t boot_checksum(std::span<const uint8_t> eleven_sectors,
                                               uint32_t bytes_per_sector) noexcept
{
    uint32_t checksum = 0U;
    for (uint32_t s = 0U; s < 11U; ++s)
    {
        const std::size_t off =
            static_cast<std::size_t>(s) * static_cast<std::size_t>(bytes_per_sector);
        if (off + bytes_per_sector > eleven_sectors.size())
        {
            break;
        }
        checksum = boot_checksum_step(checksum, eleven_sectors.subspan(off, bytes_per_sector), s);
    }
    return checksum;
}

/// Incremental step for Up-Case Table 32-bit checksum (Section 7.2.2).
[[nodiscard]] constexpr uint32_t upcase_checksum_step(uint32_t checksum,
                                                      std::span<const uint8_t> bytes) noexcept
{
    for (const uint8_t b : bytes)
    {
        checksum = ((checksum & 1U) != 0U ? 0x80000000U : 0U) + (checksum >> 1U) +
                   static_cast<uint32_t>(b);
    }
    return checksum;
}

/// Exact 16-bit Directory Entry Set checksum (Section 7.4.1 / 6.3.3).
/// Skips bytes 2 and 3 (the SetChecksum field in the 0x85 primary entry).
[[nodiscard]] constexpr uint16_t
entry_set_checksum(std::span<const uint8_t> entry_set_bytes) noexcept
{
    uint16_t checksum = 0U;
    for (std::size_t i = 0U; i < entry_set_bytes.size(); ++i)
    {
        if (i == 2U || i == 3U)
        {
            continue;
        }
        checksum =
            static_cast<uint16_t>((((checksum & 1U) != 0U) ? 0x8000U : 0U) + (checksum >> 1U) +
                                  static_cast<uint16_t>(entry_set_bytes[i]));
    }
    return checksum;
}

/// Exact 16-bit NameHash over up-cased UTF-16LE filename code units (Section 7.6.4).
[[nodiscard]] constexpr uint16_t compute_name_hash(std::span<const uint16_t> upcased_utf16) noexcept
{
    uint16_t hash = 0U;
    for (const uint16_t u : upcased_utf16)
    {
        const uint8_t lo = static_cast<uint8_t>(u & 0xFFU);
        const uint8_t hi = static_cast<uint8_t>((u >> 8U) & 0xFFU);
        hash = static_cast<uint16_t>((((hash & 1U) != 0U) ? 0x8000U : 0U) + (hash >> 1U) + lo);
        hash = static_cast<uint16_t>((((hash & 1U) != 0U) ? 0x8000U : 0U) + (hash >> 1U) + hi);
    }
    return hash;
}

/// Convert exFAT DOS timestamp (Section 7.4.8) to approximate Unix epoch seconds (UTC).
[[nodiscard]] constexpr uint64_t dos_timestamp_to_unix(uint32_t dos_ts) noexcept
{
    const uint32_t sec = (dos_ts & 0x1FU) * 2U;
    const uint32_t min = (dos_ts >> 5U) & 0x3FU;
    const uint32_t hour = (dos_ts >> 11U) & 0x1FU;
    const uint32_t day = (dos_ts >> 16U) & 0x1FU;
    const uint32_t month = (dos_ts >> 21U) & 0x0FU;
    const uint32_t year = ((dos_ts >> 25U) & 0x7FU) + 1980U;

    if (month < 1U || month > 12U || day < 1U || day > 31U || hour > 23U || min > 59U || sec > 59U)
    {
        return 0U;
    }

    constexpr uint32_t k_days_before_month[12] = {0U,   31U,  59U,  90U,  120U, 151U,
                                                  181U, 212U, 243U, 273U, 304U, 334U};

    auto is_leap = [](uint32_t y) noexcept -> bool
    { return ((y % 4U) == 0U && (y % 100U) != 0U) || ((y % 400U) == 0U); };

    uint64_t days = 0U;
    for (uint32_t y = 1970U; y < year; ++y)
    {
        days += is_leap(y) ? 366U : 365U;
    }
    days += k_days_before_month[month - 1U];
    if (month > 2U && is_leap(year))
    {
        days += 1U;
    }
    days += (day - 1U);

    return days * 86400ULL + static_cast<uint64_t>(hour) * 3600ULL +
           static_cast<uint64_t>(min) * 60ULL + static_cast<uint64_t>(sec);
}

/// Default exFAT DOS timestamp (2026-01-01 00:00:00).
inline constexpr uint32_t k_default_dos_timestamp =
    ((2026U - 1980U) << 25U) | (1U << 21U) | (1U << 16U);

} // namespace atlas::exfat
