// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/exfat/exfat_volume.hpp"

#include "atlas/core/byte_order.hpp"

#include <algorithm>
#include <cstring>

namespace atlas::exfat
{

namespace
{

[[nodiscard]] constexpr bool is_power_of_two(uint32_t v) noexcept
{
    return v != 0U && (v & (v - 1U)) == 0U;
}

[[nodiscard]] constexpr uint8_t log2_exact(uint32_t v) noexcept
{
    uint8_t s = 0U;
    while (v > 1U)
    {
        v >>= 1U;
        ++s;
    }
    return s;
}

[[nodiscard]] constexpr bool is_illegal_exfat_char(uint16_t ch) noexcept
{
    if (ch < 0x0020U)
    {
        return true;
    }
    switch (ch)
    {
        case 0x0022U: // '"'
        case 0x002AU: // '*'
        case 0x002FU: // '/'
        case 0x003AU: // ':'
        case 0x003CU: // '<'
        case 0x003EU: // '>'
        case 0x003FU: // '?'
        case 0x005CU: // '\'
        case 0x007CU: // '|'
            return true;
        default:
            return false;
    }
}

[[nodiscard]] core::error utf8_to_utf16(std::string_view utf8,
                                        std::array<uint16_t, k_max_name_chars>& out,
                                        std::size_t& out_len) noexcept
{
    out_len = 0U;
    std::size_t i = 0U;
    while (i < utf8.size())
    {
        const auto b0 = static_cast<uint8_t>(utf8[i]);
        uint32_t cp = 0U;
        std::size_t extra = 0U;

        if ((b0 & 0x80U) == 0U)
        {
            cp = b0;
            extra = 0U;
        }
        else if ((b0 & 0xE0U) == 0xC0U)
        {
            cp = static_cast<uint32_t>(b0 & 0x1FU);
            extra = 1U;
        }
        else if ((b0 & 0xF0U) == 0xE0U)
        {
            cp = static_cast<uint32_t>(b0 & 0x0FU);
            extra = 2U;
        }
        else if ((b0 & 0xF8U) == 0xF0U)
        {
            cp = static_cast<uint32_t>(b0 & 0x07U);
            extra = 3U;
        }
        else
        {
            return core::error::invalid_argument;
        }

        if (i + extra >= utf8.size())
        {
            return core::error::invalid_argument;
        }

        for (std::size_t k = 1U; k <= extra; ++k)
        {
            const auto bk = static_cast<uint8_t>(utf8[i + k]);
            if ((bk & 0xC0U) != 0x80U)
            {
                return core::error::invalid_argument;
            }
            cp = (cp << 6U) | static_cast<uint32_t>(bk & 0x3FU);
        }

        // Reject overlong encodings and invalid code points
        if ((extra == 1U && cp < 0x80U) || (extra == 2U && cp < 0x800U) ||
            (extra == 3U && cp < 0x10000U) || cp > 0x10FFFFU ||
            (cp >= 0xD800U && cp <= 0xDFFFU))
        {
            return core::error::invalid_argument;
        }

        if (cp <= 0xFFFFU)
        {
            if (out_len >= k_max_name_chars)
            {
                return core::error::name_too_long;
            }
            out[out_len++] = static_cast<uint16_t>(cp);
        }
        else
        {
            if (out_len + 2U > k_max_name_chars)
            {
                return core::error::name_too_long;
            }
            const uint32_t v = cp - 0x10000U;
            out[out_len++] = static_cast<uint16_t>(0xD800U + (v >> 10U));
            out[out_len++] = static_cast<uint16_t>(0xDC00U + (v & 0x3FFU));
        }

        i += extra + 1U;
    }
    return core::error::ok;
}

[[nodiscard]] core::error validate_exfat_name(std::span<const uint16_t> utf16) noexcept
{
    if (utf16.empty() || utf16.size() > k_max_name_chars)
    {
        return utf16.empty() ? core::error::invalid_argument : core::error::name_too_long;
    }
    if (utf16.size() == 1U && utf16[0] == static_cast<uint16_t>('.'))
    {
        return core::error::invalid_argument;
    }
    if (utf16.size() == 2U && utf16[0] == static_cast<uint16_t>('.') &&
        utf16[1] == static_cast<uint16_t>('.'))
    {
        return core::error::invalid_argument;
    }
    for (const uint16_t ch : utf16)
    {
        if (is_illegal_exfat_char(ch))
        {
            return core::error::invalid_argument;
        }
    }
    return core::error::ok;
}

[[nodiscard]] core::error utf16_to_utf8(std::span<const uint16_t> utf16,
                                        core::fixed_string<fs::k_max_name_len>& out) noexcept
{
    out.clear();
    std::size_t i = 0U;
    while (i < utf16.size())
    {
        uint32_t cp = utf16[i];
        if (cp >= 0xD800U && cp <= 0xDBFFU && i + 1U < utf16.size())
        {
            const uint32_t lo = utf16[i + 1U];
            if (lo >= 0xDC00U && lo <= 0xDFFFU)
            {
                cp = 0x10000U + (((cp - 0xD800U) << 10U) | (lo - 0xDC00U));
                ++i;
            }
        }
        ++i;

        if (cp <= 0x7FU)
        {
            const core::error err = out.push_back(static_cast<char>(cp));
            if (err != core::error::ok)
            {
                return err;
            }
        }
        else if (cp <= 0x7FFU)
        {
            const char bytes[2] = {
                static_cast<char>(0xC0U | (cp >> 6U)),
                static_cast<char>(0x80U | (cp & 0x3FU)),
            };
            const core::error err = out.append(std::string_view(bytes, 2U));
            if (err != core::error::ok)
            {
                return err;
            }
        }
        else if (cp <= 0xFFFFU)
        {
            const char bytes[3] = {
                static_cast<char>(0xE0U | (cp >> 12U)),
                static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)),
                static_cast<char>(0x80U | (cp & 0x3FU)),
            };
            const core::error err = out.append(std::string_view(bytes, 3U));
            if (err != core::error::ok)
            {
                return err;
            }
        }
        else
        {
            const char bytes[4] = {
                static_cast<char>(0xF0U | (cp >> 18U)),
                static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)),
                static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)),
                static_cast<char>(0x80U | (cp & 0x3FU)),
            };
            const core::error err = out.append(std::string_view(bytes, 4U));
            if (err != core::error::ok)
            {
                return err;
            }
        }
    }
    return core::error::ok;
}

/// Build a Microsoft exFAT spec-compliant compressed Up-Case Table into `out`.
/// Covers ASCII (a-z), Latin-1 Supplement (0x00E0..0x00F6, 0x00F8..0x00FE, 0x00FF->0x0178),
/// Greek (0x03B1..0x03CB), and Cyrillic (0x0430..0x044F).
[[nodiscard]] std::size_t build_standard_upcase_table(std::span<uint8_t> out) noexcept
{
    std::size_t pos = 0U;
    auto emit_u16 = [&](uint16_t v) noexcept {
        if (pos + 2U <= out.size())
        {
            out[pos] = static_cast<uint8_t>(v & 0xFFU);
            out[pos + 1U] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
            pos += 2U;
        }
    };
    auto emit_skip = [&](uint16_t count) noexcept {
        emit_u16(0xFFFFU);
        emit_u16(count);
    };

    // 0x0000..0x0060: 97 identity entries
    emit_skip(0x0061U);
    // 0x0061..0x007A: 'a'..'z' -> 'A'..'Z'
    for (uint16_t c = 0x0041U; c <= 0x005AU; ++c)
    {
        emit_u16(c);
    }
    // 0x007B..0x00DF: 101 identity entries
    emit_skip(0x0065U);
    // 0x00E0..0x00F6: Latin-1 lowercase -> 0x00C0..0x00D6
    for (uint16_t c = 0x00C0U; c <= 0x00D6U; ++c)
    {
        emit_u16(c);
    }
    // 0x00F7: division sign (identity)
    emit_u16(0x00F7U);
    // 0x00F8..0x00FE: Latin-1 lowercase -> 0x00D8..0x00DE
    for (uint16_t c = 0x00D8U; c <= 0x00DEU; ++c)
    {
        emit_u16(c);
    }
    // 0x00FF: 'ÿ' -> 'Ÿ' (0x0178)
    emit_u16(0x0178U);
    // 0x0100..0x03B0: 689 identity entries
    emit_skip(0x02B1U);
    // 0x03B1..0x03CB: Greek lowercase -> 0x0391..0x03AB
    for (uint16_t c = 0x0391U; c <= 0x03ABU; ++c)
    {
        emit_u16(c);
    }
    // 0x03CC..0x042F: 100 identity entries
    emit_skip(0x0064U);
    // 0x0430..0x044F: Cyrillic lowercase -> 0x0410..0x042F
    for (uint16_t c = 0x0410U; c <= 0x042FU; ++c)
    {
        emit_u16(c);
    }
    return pos;
}

[[nodiscard]] uint32_t choose_sectors_per_cluster(uint64_t total_sectors,
                                                  uint32_t bytes_per_sector) noexcept
{
    const uint64_t total_bytes = total_sectors * static_cast<uint64_t>(bytes_per_sector);
    uint32_t target_cluster_bytes = 4096U;
    if (total_bytes < (256ULL * 1024ULL))
    {
        target_cluster_bytes = bytes_per_sector;
    }
    else if (total_bytes <= (256ULL * 1024ULL * 1024ULL))
    {
        target_cluster_bytes = 4096U;
    }
    else if (total_bytes <= (32ULL * 1024ULL * 1024ULL * 1024ULL))
    {
        target_cluster_bytes = 32768U;
    }
    else
    {
        target_cluster_bytes = 131072U;
    }

    if (target_cluster_bytes < bytes_per_sector)
    {
        target_cluster_bytes = bytes_per_sector;
    }
    return target_cluster_bytes / bytes_per_sector;
}

[[nodiscard]] constexpr uint32_t ceil_div_u64_to_u32(uint64_t num, uint32_t den) noexcept
{
    if (num == 0U || den == 0U)
    {
        return 0U;
    }
    const uint64_t q = (num - 1U) / static_cast<uint64_t>(den) + 1U;
    return (q > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(q);
}

void serialize_file_entry(uint8_t out[k_dir_entry_size],
                          uint8_t secondary_count,
                          uint16_t attributes,
                          uint32_t create_ts,
                          uint32_t modify_ts,
                          uint32_t access_ts) noexcept
{
    std::memset(out, 0, k_dir_entry_size);
    out[0] = k_entry_file;
    out[1] = secondary_count;
    // SetChecksum at [2..3] written after full entry set is assembled
    (void)core::store_le16(std::span<uint8_t>(out, k_dir_entry_size), 4U, attributes);
    (void)core::store_le32(std::span<uint8_t>(out, k_dir_entry_size), 8U, create_ts);
    (void)core::store_le32(std::span<uint8_t>(out, k_dir_entry_size), 12U, modify_ts);
    (void)core::store_le32(std::span<uint8_t>(out, k_dir_entry_size), 16U, access_ts);
}

void serialize_stream_ext_entry(uint8_t out[k_dir_entry_size],
                                uint8_t general_secondary_flags,
                                uint8_t name_length,
                                uint16_t name_hash,
                                uint64_t valid_data_length,
                                uint32_t first_cluster,
                                uint64_t data_length) noexcept
{
    std::memset(out, 0, k_dir_entry_size);
    out[0] = k_entry_stream_ext;
    out[1] = static_cast<uint8_t>(general_secondary_flags | k_sflag_allocation_possible);
    out[3] = name_length;
    (void)core::store_le16(std::span<uint8_t>(out, k_dir_entry_size), 4U, name_hash);
    (void)core::store_le64(std::span<uint8_t>(out, k_dir_entry_size), 8U, valid_data_length);
    (void)core::store_le32(std::span<uint8_t>(out, k_dir_entry_size), 20U, first_cluster);
    (void)core::store_le64(std::span<uint8_t>(out, k_dir_entry_size), 24U, data_length);
}

void serialize_file_name_entry(uint8_t out[k_dir_entry_size],
                               std::span<const uint16_t> chunk) noexcept
{
    std::memset(out, 0, k_dir_entry_size);
    out[0] = k_entry_file_name;
    out[1] = 0x00U;
    const std::size_t n = (chunk.size() < k_chars_per_name_entry) ? chunk.size() : k_chars_per_name_entry;
    for (std::size_t i = 0U; i < n; ++i)
    {
        (void)core::store_le16(std::span<uint8_t>(out, k_dir_entry_size), 2U + i * 2U, chunk[i]);
    }
}

} // namespace

// ── Construction / destruction ────────────────────────────────────────────────

exfat_volume::exfat_volume(block::block_device& dev, exfat_arena& arena) noexcept
    : m_dev(dev)
    , m_arena(arena)
{
    m_arena.reset();
}

exfat_volume::~exfat_volume() noexcept
{
    if (m_mounted)
    {
        (void)unmount();
    }
}

fs::backend_capabilities exfat_volume::capabilities() const noexcept
{
    return fs::backend_capabilities{
        .fs_name = "exfat",
        .concurrency = fs::concurrency_mode::volume_serialized,
        .durability = fs::durability_model::non_journaled,
        .max_file_size = UINT64_MAX,
        .max_name_len = static_cast<uint32_t>(k_max_name_chars),
        .supports_rename = true,
        .supports_truncate = true,
        .supports_case_sensitive = false,
        .supports_stable_file_id = false,
        .supports_symlinks = false,
        .supports_hard_links = false,
        .supports_preallocate = true,
    };
}

bool exfat_volume::is_mounted() const noexcept
{
    return m_mounted;
}

uint16_t exfat_volume::upcase_char(uint16_t cp) const noexcept
{
    if (cp < 256U)
    {
        return m_arena.upcase_latin1[cp];
    }
    if (m_arena.upcase_extra_count == 0U)
    {
        return cp;
    }
    std::size_t lo = 0U;
    std::size_t hi = m_arena.upcase_extra_count;
    while (lo < hi)
    {
        const std::size_t mid = lo + (hi - lo) / 2U;
        const uint16_t key = m_arena.upcase_extra[mid].from;
        if (key == cp)
        {
            return m_arena.upcase_extra[mid].to;
        }
        if (key < cp)
        {
            lo = mid + 1U;
        }
        else
        {
            hi = mid;
        }
    }
    return cp;
}

// ── Geometry & low-level sector I/O ───────────────────────────────────────────

bool exfat_volume::is_valid_cluster(uint32_t cluster) const noexcept
{
    return cluster >= k_first_data_cluster &&
           cluster <= m_boot.cluster_count + 1U &&
           cluster <= k_max_cluster_number;
}

uint64_t exfat_volume::cluster_to_sector(uint32_t cluster) const noexcept
{
    return static_cast<uint64_t>(m_boot.cluster_heap_offset) +
           (static_cast<uint64_t>(cluster - k_first_data_cluster)
            << m_boot.sectors_per_cluster_shift);
}

uint32_t exfat_volume::active_fat_offset() const noexcept
{
    if (m_boot.number_of_fats == 2U && (m_boot.volume_flags & k_vflag_active_fat) != 0U)
    {
        return m_boot.fat_offset + m_boot.fat_length;
    }
    return m_boot.fat_offset;
}

chain_desc exfat_volume::root_chain() const noexcept
{
    return chain_desc{
        .first_cluster = m_boot.root_dir_cluster,
        .data_length = 0U,
        .no_fat_chain = false,
        .is_root = true,
    };
}

core::error exfat_volume::read_sector_raw(uint64_t lba, uint8_t* dst) noexcept
{
    return m_dev.read_sectors(lba, 1U, std::span<uint8_t>(dst, m_bytes_per_sector));
}

core::error exfat_volume::write_sector_raw(uint64_t lba, const uint8_t* src) noexcept
{
    return m_dev.write_sectors(lba, 1U, std::span<const uint8_t>(src, m_bytes_per_sector));
}

core::error exfat_volume::zero_cluster(uint32_t cluster) noexcept
{
    if (!is_valid_cluster(cluster))
    {
        return core::error::out_of_range;
    }
    std::memset(m_arena.aux_buf.data(), 0, m_bytes_per_sector);
    const uint64_t base_lba = cluster_to_sector(cluster);
    for (uint32_t s = 0U; s < m_sectors_per_cluster; ++s)
    {
        const core::error err = write_sector_raw(base_lba + s, m_arena.aux_buf.data());
        if (err != core::error::ok)
        {
            return err;
        }
    }
    return core::error::ok;
}

// ── Boot region parsing & validation ──────────────────────────────────────────

core::error exfat_volume::load_boot_region(uint64_t base_sector, boot_sector& out) noexcept
{
    const block::block_device_info dev_info = m_dev.info();
    if (dev_info.sector_size < 512U || dev_info.sector_size > exfat_arena::k_max_sector_size ||
        !is_power_of_two(dev_info.sector_size))
    {
        return core::error::unsupported;
    }
    if (dev_info.sector_count < base_sector + k_boot_region_sectors)
    {
        return core::error::corrupt_metadata;
    }

    m_bytes_per_sector = dev_info.sector_size;
    core::error err = read_sector_raw(base_sector, m_arena.sector_buf.data());
    if (err != core::error::ok)
    {
        return err;
    }

    const std::span<const uint8_t> sec0(m_arena.sector_buf.data(), m_bytes_per_sector);

    // FileSystemName == "EXFAT   "
    if (std::memcmp(sec0.data() + k_bpb_fs_name, k_fs_name.data(), k_fs_name.size()) != 0)
    {
        return core::error::corrupt_metadata;
    }

    // MustBeZero (bytes 11..63)
    for (std::size_t i = 0U; i < k_bpb_must_be_zero_len; ++i)
    {
        if (sec0[k_bpb_must_be_zero + i] != 0U)
        {
            return core::error::corrupt_metadata;
        }
    }

    // BootSignature == 0xAA55
    if (core::read_le16_unchecked(sec0.data() + k_bpb_boot_signature) != k_boot_signature)
    {
        return core::error::corrupt_metadata;
    }

    boot_sector bs{};
    bs.partition_offset = core::read_le64_unchecked(sec0.data() + k_bpb_partition_offset);
    bs.volume_length = core::read_le64_unchecked(sec0.data() + k_bpb_volume_length);
    bs.fat_offset = core::read_le32_unchecked(sec0.data() + k_bpb_fat_offset);
    bs.fat_length = core::read_le32_unchecked(sec0.data() + k_bpb_fat_length);
    bs.cluster_heap_offset = core::read_le32_unchecked(sec0.data() + k_bpb_cluster_heap_offset);
    bs.cluster_count = core::read_le32_unchecked(sec0.data() + k_bpb_cluster_count);
    bs.root_dir_cluster = core::read_le32_unchecked(sec0.data() + k_bpb_root_dir_cluster);
    bs.volume_serial = core::read_le32_unchecked(sec0.data() + k_bpb_volume_serial);
    bs.fs_revision = core::read_le16_unchecked(sec0.data() + k_bpb_fs_revision);
    bs.volume_flags = core::read_le16_unchecked(sec0.data() + k_bpb_volume_flags);
    bs.bytes_per_sector_shift = sec0[k_bpb_bytes_per_sector_shift];
    bs.sectors_per_cluster_shift = sec0[k_bpb_sectors_per_cluster_shift];
    bs.number_of_fats = sec0[k_bpb_number_of_fats];
    bs.drive_select = sec0[k_bpb_drive_select];
    bs.percent_in_use = sec0[k_bpb_percent_in_use];

    // Validate sector and cluster shifts (Section 3.1.15 & 3.1.16)
    if (bs.bytes_per_sector_shift < k_min_sector_shift ||
        bs.bytes_per_sector_shift > k_max_sector_shift)
    {
        return core::error::corrupt_metadata;
    }
    if (static_cast<uint32_t>(bs.bytes_per_sector_shift) +
            static_cast<uint32_t>(bs.sectors_per_cluster_shift) >
        k_max_cluster_shift_sum)
    {
        return core::error::corrupt_metadata;
    }
    if (bs.bytes_per_sector() != dev_info.sector_size)
    {
        return core::error::corrupt_metadata;
    }
    if (bs.number_of_fats != 1U && bs.number_of_fats != 2U)
    {
        return core::error::corrupt_metadata;
    }
    // FileSystemRevision major must be 1
    if ((bs.fs_revision >> 8U) != 1U)
    {
        return core::error::unsupported;
    }
    if (bs.fat_offset < 24U || bs.fat_length == 0U)
    {
        return core::error::corrupt_metadata;
    }
    const uint64_t fats_end =
        static_cast<uint64_t>(bs.fat_offset) +
        static_cast<uint64_t>(bs.fat_length) * static_cast<uint64_t>(bs.number_of_fats);
    if (static_cast<uint64_t>(bs.cluster_heap_offset) < fats_end)
    {
        return core::error::corrupt_metadata;
    }
    if (bs.cluster_count == 0U || bs.cluster_count > k_max_cluster_count)
    {
        return core::error::corrupt_metadata;
    }
    const uint64_t needed_fat_bytes = (static_cast<uint64_t>(bs.cluster_count) + 2ULL) * 4ULL;
    const uint64_t actual_fat_bytes =
        static_cast<uint64_t>(bs.fat_length) * static_cast<uint64_t>(bs.bytes_per_sector());
    if (actual_fat_bytes < needed_fat_bytes)
    {
        return core::error::corrupt_metadata;
    }
    const uint64_t heap_sectors =
        static_cast<uint64_t>(bs.cluster_count) << bs.sectors_per_cluster_shift;
    if (bs.volume_length > dev_info.sector_count ||
        static_cast<uint64_t>(bs.cluster_heap_offset) + heap_sectors > bs.volume_length)
    {
        return core::error::corrupt_metadata;
    }
    if (bs.root_dir_cluster < k_first_data_cluster ||
        bs.root_dir_cluster > bs.cluster_count + 1U)
    {
        return core::error::corrupt_metadata;
    }

    // Verify incremental Boot Checksum over sectors 0..10 against sector 11
    uint32_t computed = boot_checksum_step(0U, sec0, 0U);
    for (uint32_t s = 1U; s <= 10U; ++s)
    {
        err = read_sector_raw(base_sector + s, m_arena.aux_buf.data());
        if (err != core::error::ok)
        {
            return err;
        }
        const std::span<const uint8_t> sec_s(m_arena.aux_buf.data(), m_bytes_per_sector);
        // Extended boot sectors (1..8) must have trailing 0xAA550000 signature
        if (s >= 1U && s <= 8U)
        {
            const uint32_t ext_sig =
                core::read_le32_unchecked(sec_s.data() + m_bytes_per_sector - 4U);
            if (ext_sig != k_ext_boot_signature)
            {
                return core::error::corrupt_metadata;
            }
        }
        computed = boot_checksum_step(computed, sec_s, s);
    }

    // Read checksum sector (sector 11 / 23) and verify every 32-bit slot matches
    err = read_sector_raw(base_sector + k_main_checksum_sector, m_arena.aux_buf.data());
    if (err != core::error::ok)
    {
        return err;
    }
    for (uint32_t off = 0U; off < m_bytes_per_sector; off += 4U)
    {
        if (core::read_le32_unchecked(m_arena.aux_buf.data() + off) != computed)
        {
            return core::error::corrupt_metadata;
        }
    }

    out = bs;
    return core::error::ok;
}

core::error exfat_volume::set_volume_dirty(bool dirty) noexcept
{
    if (m_read_only)
    {
        return core::error::ok;
    }
    const uint64_t boot_lba = m_used_backup_boot ? k_backup_boot_sector : k_main_boot_sector;
    core::error err = read_sector_raw(boot_lba, m_arena.aux_buf.data());
    if (err != core::error::ok)
    {
        return err;
    }
    uint16_t flags = core::read_le16_unchecked(m_arena.aux_buf.data() + k_bpb_volume_flags);
    if (dirty)
    {
        flags = static_cast<uint16_t>(flags | k_vflag_volume_dirty);
    }
    else
    {
        flags = static_cast<uint16_t>(flags & static_cast<uint16_t>(~k_vflag_volume_dirty));
    }
    (void)core::store_le16(std::span<uint8_t>(m_arena.aux_buf.data(), m_bytes_per_sector),
                           k_bpb_volume_flags, flags);
    m_boot.volume_flags = flags;
    return write_sector_raw(boot_lba, m_arena.aux_buf.data());
}

// ── FAT cache & chain traversal ───────────────────────────────────────────────

core::error exfat_volume::fat_flush() noexcept
{
    if (!m_fat_buf_dirty || m_fat_buf_lba == UINT64_MAX)
    {
        return core::error::ok;
    }
    const core::error err = write_sector_raw(m_fat_buf_lba, m_arena.fat_buf.data());
    if (err != core::error::ok)
    {
        return err;
    }
    m_fat_buf_dirty = false;
    return core::error::ok;
}

core::error exfat_volume::fat_load_sector(uint64_t sector_lba) noexcept
{
    if (m_fat_buf_lba == sector_lba)
    {
        return core::error::ok;
    }
    const core::error ferr = fat_flush();
    if (ferr != core::error::ok)
    {
        return ferr;
    }
    const core::error rerr = read_sector_raw(sector_lba, m_arena.fat_buf.data());
    if (rerr != core::error::ok)
    {
        m_fat_buf_lba = UINT64_MAX;
        return rerr;
    }
    m_fat_buf_lba = sector_lba;
    m_fat_buf_dirty = false;
    return core::error::ok;
}

core::error exfat_volume::fat_read(uint32_t cluster, uint32_t& out_next) noexcept
{
    if (!is_valid_cluster(cluster))
    {
        return core::error::out_of_range;
    }
    const uint64_t byte_off = static_cast<uint64_t>(cluster) * 4ULL;
    const uint64_t sec_lba = static_cast<uint64_t>(active_fat_offset()) +
                             (byte_off / static_cast<uint64_t>(m_bytes_per_sector));
    const uint32_t off_in_sec = static_cast<uint32_t>(byte_off % static_cast<uint64_t>(m_bytes_per_sector));
    const core::error err = fat_load_sector(sec_lba);
    if (err != core::error::ok)
    {
        return err;
    }
    out_next = core::read_le32_unchecked(m_arena.fat_buf.data() + off_in_sec);
    return core::error::ok;
}

core::error exfat_volume::fat_write(uint32_t cluster, uint32_t value) noexcept
{
    if (!is_valid_cluster(cluster))
    {
        return core::error::out_of_range;
    }
    const uint64_t byte_off = static_cast<uint64_t>(cluster) * 4ULL;
    const uint64_t sec_lba = static_cast<uint64_t>(active_fat_offset()) +
                             (byte_off / static_cast<uint64_t>(m_bytes_per_sector));
    const uint32_t off_in_sec = static_cast<uint32_t>(byte_off % static_cast<uint64_t>(m_bytes_per_sector));
    const core::error err = fat_load_sector(sec_lba);
    if (err != core::error::ok)
    {
        return err;
    }
    (void)core::store_le32(std::span<uint8_t>(m_arena.fat_buf.data(), m_bytes_per_sector),
                           off_in_sec, value);
    m_fat_buf_dirty = true;
    return core::error::ok;
}

core::error exfat_volume::chain_next_cluster(const chain_desc& chain,
                                             uint32_t current_cluster,
                                             uint32_t& out_next) noexcept
{
    if (!is_valid_cluster(current_cluster))
    {
        return core::error::corrupt_metadata;
    }
    if (chain.no_fat_chain)
    {
        const uint32_t total_clusters = ceil_div_u64_to_u32(chain.data_length, m_bytes_per_cluster);
        const uint32_t idx = current_cluster - chain.first_cluster;
        if (idx + 1U >= total_clusters)
        {
            out_next = k_fat_entry_eoc;
            return core::error::ok;
        }
        const uint32_t next = current_cluster + 1U;
        if (!is_valid_cluster(next))
        {
            return core::error::corrupt_metadata;
        }
        out_next = next;
        return core::error::ok;
    }
    return fat_read(current_cluster, out_next);
}

core::error exfat_volume::chain_cluster_at(const chain_desc& chain,
                                           uint32_t cluster_index,
                                           uint32_t& out_cluster) noexcept
{
    if (!is_valid_cluster(chain.first_cluster))
    {
        return core::error::out_of_range;
    }
    if (chain.no_fat_chain)
    {
        const uint64_t target = static_cast<uint64_t>(chain.first_cluster) + cluster_index;
        if (target > m_boot.cluster_count + 1U || target > k_max_cluster_number)
        {
            return core::error::out_of_range;
        }
        out_cluster = static_cast<uint32_t>(target);
        return core::error::ok;
    }

    uint32_t cur = chain.first_cluster;
    for (uint32_t i = 0U; i < cluster_index; ++i)
    {
        uint32_t next = 0U;
        const core::error err = fat_read(cur, next);
        if (err != core::error::ok)
        {
            return err;
        }
        if (next == k_fat_entry_eoc)
        {
            return core::error::out_of_range;
        }
        if (!is_valid_cluster(next))
        {
            return core::error::corrupt_metadata;
        }
        cur = next;
    }
    out_cluster = cur;
    return core::error::ok;
}

core::error exfat_volume::chain_count_clusters(const chain_desc& chain,
                                               uint32_t& out_count) noexcept
{
    if (chain.first_cluster == 0U)
    {
        out_count = 0U;
        return core::error::ok;
    }
    if (!is_valid_cluster(chain.first_cluster))
    {
        return core::error::corrupt_metadata;
    }
    if (chain.no_fat_chain)
    {
        out_count = ceil_div_u64_to_u32(chain.data_length, m_bytes_per_cluster);
        return core::error::ok;
    }
    uint32_t cur = chain.first_cluster;
    uint32_t count = 0U;
    while (true)
    {
        ++count;
        if (count > m_boot.cluster_count)
        {
            return core::error::corrupt_metadata; // cycle in FAT
        }
        uint32_t next = 0U;
        const core::error err = fat_read(cur, next);
        if (err != core::error::ok)
        {
            return err;
        }
        if (next == k_fat_entry_eoc)
        {
            break;
        }
        if (!is_valid_cluster(next))
        {
            return core::error::corrupt_metadata;
        }
        cur = next;
    }
    out_count = count;
    return core::error::ok;
}

// ── Allocation Bitmap cache & cluster allocator ───────────────────────────────

core::error exfat_volume::bitmap_flush() noexcept
{
    if (!m_bitmap_buf_dirty || m_bitmap_buf_lba == UINT64_MAX)
    {
        return core::error::ok;
    }
    const core::error err = write_sector_raw(m_bitmap_buf_lba, m_arena.bitmap_buf.data());
    if (err != core::error::ok)
    {
        return err;
    }
    m_bitmap_buf_dirty = false;
    return core::error::ok;
}

core::error exfat_volume::bitmap_load_sector(uint64_t lba) noexcept
{
    if (m_bitmap_buf_lba == lba)
    {
        return core::error::ok;
    }
    const core::error ferr = bitmap_flush();
    if (ferr != core::error::ok)
    {
        return ferr;
    }
    const core::error rerr = read_sector_raw(lba, m_arena.bitmap_buf.data());
    if (rerr != core::error::ok)
    {
        m_bitmap_buf_lba = UINT64_MAX;
        return rerr;
    }
    m_bitmap_buf_lba = lba;
    m_bitmap_buf_dirty = false;
    return core::error::ok;
}

core::error exfat_volume::bitmap_sector_for_byte(uint64_t byte_offset, uint64_t& out_lba) noexcept
{
    if (byte_offset >= m_bitmap.data_length)
    {
        return core::error::out_of_range;
    }
    const uint32_t clus_idx = static_cast<uint32_t>(byte_offset / m_bytes_per_cluster);
    const uint32_t sec_in_clus =
        static_cast<uint32_t>((byte_offset % m_bytes_per_cluster) / m_bytes_per_sector);

    uint32_t clus = m_bitmap.first_cluster;
    if (clus_idx > 0U)
    {
        // Allocation Bitmap may span multiple clusters; check FAT chain first, fall back to contiguous
        // if FAT entry is 0 (some formatters mark bitmap contiguous without FAT links).
        for (uint32_t i = 0U; i < clus_idx; ++i)
        {
            uint32_t next = 0U;
            const core::error err = fat_read(clus, next);
            if (err != core::error::ok)
            {
                return err;
            }
            if (next == k_fat_entry_free)
            {
                next = clus + 1U;
            }
            if (!is_valid_cluster(next))
            {
                return core::error::corrupt_metadata;
            }
            clus = next;
        }
    }
    out_lba = cluster_to_sector(clus) + sec_in_clus;
    return core::error::ok;
}

core::error exfat_volume::bitmap_get(uint32_t cluster, bool& out_allocated) noexcept
{
    if (!is_valid_cluster(cluster))
    {
        return core::error::out_of_range;
    }
    const uint64_t bit_idx = static_cast<uint64_t>(cluster - k_first_data_cluster);
    const uint64_t byte_off = bit_idx >> 3U;
    const uint8_t bit_mask = static_cast<uint8_t>(1U << (bit_idx & 7U));

    uint64_t lba = 0U;
    core::error err = bitmap_sector_for_byte(byte_off, lba);
    if (err != core::error::ok)
    {
        return err;
    }
    err = bitmap_load_sector(lba);
    if (err != core::error::ok)
    {
        return err;
    }
    const uint32_t off_in_sec = static_cast<uint32_t>(byte_off % m_bytes_per_sector);
    out_allocated = (m_arena.bitmap_buf[off_in_sec] & bit_mask) != 0U;
    return core::error::ok;
}

core::error exfat_volume::bitmap_set(uint32_t cluster, bool allocated) noexcept
{
    if (!is_valid_cluster(cluster))
    {
        return core::error::out_of_range;
    }
    const uint64_t bit_idx = static_cast<uint64_t>(cluster - k_first_data_cluster);
    const uint64_t byte_off = bit_idx >> 3U;
    const uint8_t bit_mask = static_cast<uint8_t>(1U << (bit_idx & 7U));

    uint64_t lba = 0U;
    core::error err = bitmap_sector_for_byte(byte_off, lba);
    if (err != core::error::ok)
    {
        return err;
    }
    err = bitmap_load_sector(lba);
    if (err != core::error::ok)
    {
        return err;
    }
    const uint32_t off_in_sec = static_cast<uint32_t>(byte_off % m_bytes_per_sector);
    const bool was_alloc = (m_arena.bitmap_buf[off_in_sec] & bit_mask) != 0U;
    if (allocated && !was_alloc)
    {
        m_arena.bitmap_buf[off_in_sec] = static_cast<uint8_t>(m_arena.bitmap_buf[off_in_sec] | bit_mask);
        m_bitmap_buf_dirty = true;
        if (m_free_clusters > 0U)
        {
            --m_free_clusters;
        }
    }
    else if (!allocated && was_alloc)
    {
        m_arena.bitmap_buf[off_in_sec] =
            static_cast<uint8_t>(m_arena.bitmap_buf[off_in_sec] & static_cast<uint8_t>(~bit_mask));
        m_bitmap_buf_dirty = true;
        ++m_free_clusters;
    }
    return core::error::ok;
}

core::error exfat_volume::count_free_clusters() noexcept
{
    uint64_t allocated = 0U;
    const uint64_t full_bytes = static_cast<uint64_t>(m_boot.cluster_count) >> 3U;
    const uint32_t rem_bits = m_boot.cluster_count & 7U;
    const uint64_t total_bytes = full_bytes + (rem_bits > 0U ? 1U : 0U);

    uint64_t byte_off = 0U;
    while (byte_off < total_bytes)
    {
        uint64_t lba = 0U;
        core::error err = bitmap_sector_for_byte(byte_off, lba);
        if (err != core::error::ok)
        {
            return err;
        }
        err = bitmap_load_sector(lba);
        if (err != core::error::ok)
        {
            return err;
        }
        const uint32_t start_in_sec = static_cast<uint32_t>(byte_off % m_bytes_per_sector);
        const uint64_t remain = total_bytes - byte_off;
        const uint32_t avail = m_bytes_per_sector - start_in_sec;
        const uint32_t chunk = (remain < avail) ? static_cast<uint32_t>(remain) : avail;

        for (uint32_t i = 0U; i < chunk; ++i)
        {
            uint8_t b = m_arena.bitmap_buf[start_in_sec + i];
            if (byte_off + i == full_bytes && rem_bits > 0U)
            {
                b = static_cast<uint8_t>(b & static_cast<uint8_t>((1U << rem_bits) - 1U));
            }
            allocated += static_cast<uint64_t>(__builtin_popcount(b));
        }
        byte_off += chunk;
    }

    m_free_clusters =
        (allocated <= m_boot.cluster_count) ? (m_boot.cluster_count - allocated) : 0U;
    return core::error::ok;
}

core::error exfat_volume::alloc_cluster(uint32_t hint, uint32_t& out_cluster) noexcept
{
    if (m_free_clusters == 0U)
    {
        return core::error::no_space;
    }
    const uint32_t max_c = m_boot.cluster_count + 1U;
    uint32_t start = is_valid_cluster(hint) ? hint : m_next_alloc_cluster;
    if (!is_valid_cluster(start))
    {
        start = k_first_data_cluster;
    }

    uint32_t c = start;
    for (uint32_t scanned = 0U; scanned < m_boot.cluster_count; ++scanned)
    {
        bool used = true;
        const core::error err = bitmap_get(c, used);
        if (err != core::error::ok)
        {
            return err;
        }
        if (!used)
        {
            const core::error serr = bitmap_set(c, true);
            if (serr != core::error::ok)
            {
                return serr;
            }
            out_cluster = c;
            m_next_alloc_cluster = (c + 1U <= max_c) ? (c + 1U) : k_first_data_cluster;
            return core::error::ok;
        }
        ++c;
        if (c > max_c)
        {
            c = k_first_data_cluster;
        }
    }
    return core::error::no_space;
}

core::error exfat_volume::alloc_contiguous_run(uint32_t count, uint32_t& out_first) noexcept
{
    if (count == 0U)
    {
        return core::error::invalid_argument;
    }
    if (count > m_free_clusters)
    {
        return core::error::no_space;
    }
    const uint32_t max_c = m_boot.cluster_count + 1U;
    uint32_t run_start = k_first_data_cluster;
    uint32_t run_len = 0U;

    for (uint32_t c = k_first_data_cluster; c <= max_c; ++c)
    {
        bool used = true;
        const core::error err = bitmap_get(c, used);
        if (err != core::error::ok)
        {
            return err;
        }
        if (!used)
        {
            if (run_len == 0U)
            {
                run_start = c;
            }
            ++run_len;
            if (run_len == count)
            {
                for (uint32_t k = 0U; k < count; ++k)
                {
                    const core::error serr = bitmap_set(run_start + k, true);
                    if (serr != core::error::ok)
                    {
                        return serr;
                    }
                }
                out_first = run_start;
                m_next_alloc_cluster =
                    (run_start + count <= max_c) ? (run_start + count) : k_first_data_cluster;
                return core::error::ok;
            }
        }
        else
        {
            run_len = 0U;
        }
    }
    return core::error::no_space;
}

core::error exfat_volume::materialize_fat_chain(uint32_t first_cluster, uint32_t count) noexcept
{
    if (count == 0U || !is_valid_cluster(first_cluster))
    {
        return core::error::ok;
    }
    for (uint32_t i = 0U; i < count; ++i)
    {
        const uint32_t c = first_cluster + i;
        const uint32_t next = (i + 1U < count) ? (c + 1U) : k_fat_entry_eoc;
        const core::error err = fat_write(c, next);
        if (err != core::error::ok)
        {
            return err;
        }
    }
    return core::error::ok;
}

core::error exfat_volume::free_clusters(uint32_t first_cluster,
                                        uint32_t count_if_no_fat_chain,
                                        bool no_fat_chain) noexcept
{
    if (first_cluster == 0U)
    {
        return core::error::ok;
    }
    if (!is_valid_cluster(first_cluster))
    {
        return core::error::corrupt_metadata;
    }

    if (no_fat_chain)
    {
        for (uint32_t i = 0U; i < count_if_no_fat_chain; ++i)
        {
            const uint32_t c = first_cluster + i;
            if (!is_valid_cluster(c))
            {
                break;
            }
            const core::error err = bitmap_set(c, false);
            if (err != core::error::ok)
            {
                return err;
            }
        }
        return core::error::ok;
    }

    uint32_t cur = first_cluster;
    uint32_t guard = 0U;
    while (is_valid_cluster(cur) && guard < m_boot.cluster_count)
    {
        ++guard;
        uint32_t next = 0U;
        core::error err = fat_read(cur, next);
        if (err != core::error::ok)
        {
            return err;
        }
        err = fat_write(cur, k_fat_entry_free);
        if (err != core::error::ok)
        {
            return err;
        }
        err = bitmap_set(cur, false);
        if (err != core::error::ok)
        {
            return err;
        }
        if (next == k_fat_entry_eoc || next == k_fat_entry_free)
        {
            break;
        }
        cur = next;
    }
    return core::error::ok;
}

// ── Up-Case Table loader & case-insensitive comparison ────────────────────────

core::error exfat_volume::load_upcase_table() noexcept
{
    if (!is_valid_cluster(m_upcase.first_cluster) || m_upcase.data_length < 2U ||
        (m_upcase.data_length & 1ULL) != 0ULL)
    {
        return core::error::corrupt_metadata;
    }

    for (uint16_t i = 0U; i < 256U; ++i)
    {
        m_arena.upcase_latin1[i] = i;
    }
    m_arena.upcase_extra_count = 0U;
    m_arena.upcase_loaded = false;

    uint32_t checksum = 0U;
    uint32_t cp = 0U;
    bool pending_skip = false;
    uint64_t bytes_read = 0U;
    uint32_t cur_cluster = m_upcase.first_cluster;

    while (bytes_read < m_upcase.data_length)
    {
        if (!is_valid_cluster(cur_cluster))
        {
            return core::error::corrupt_metadata;
        }
        const uint64_t clus_lba = cluster_to_sector(cur_cluster);
        for (uint32_t s = 0U; s < m_sectors_per_cluster && bytes_read < m_upcase.data_length; ++s)
        {
            const core::error rerr = read_sector_raw(clus_lba + s, m_arena.aux_buf.data());
            if (rerr != core::error::ok)
            {
                return rerr;
            }
            const uint64_t rem = m_upcase.data_length - bytes_read;
            const std::size_t n =
                (rem < m_bytes_per_sector) ? static_cast<std::size_t>(rem) : m_bytes_per_sector;

            checksum = upcase_checksum_step(checksum, std::span<const uint8_t>(m_arena.aux_buf.data(), n));

            for (std::size_t off = 0U; off + 1U < n; off += 2U)
            {
                const uint16_t val = core::read_le16_unchecked(m_arena.aux_buf.data() + off);
                if (pending_skip)
                {
                    cp += static_cast<uint32_t>(val);
                    pending_skip = false;
                }
                else if (val == 0xFFFFU)
                {
                    pending_skip = true;
                }
                else
                {
                    if (cp < 256U)
                    {
                        m_arena.upcase_latin1[cp] = val;
                    }
                    else if (cp <= 0xFFFFU && val != static_cast<uint16_t>(cp))
                    {
                        if (m_arena.upcase_extra_count >= exfat_arena::k_max_upcase_mappings)
                        {
                            return core::error::unsupported;
                        }
                        m_arena.upcase_extra[m_arena.upcase_extra_count++] = upcase_mapping{
                            .from = static_cast<uint16_t>(cp),
                            .to = val,
                        };
                    }
                    ++cp;
                }
            }
            bytes_read += n;
        }

        if (bytes_read < m_upcase.data_length)
        {
            uint32_t next = 0U;
            const core::error ferr = fat_read(cur_cluster, next);
            if (ferr != core::error::ok)
            {
                return ferr;
            }
            if (next == k_fat_entry_free)
            {
                next = cur_cluster + 1U;
            }
            cur_cluster = next;
        }
    }

    if (checksum != m_upcase.checksum)
    {
        return core::error::corrupt_metadata;
    }

    m_arena.upcase_loaded = true;
    return core::error::ok;
}

bool exfat_volume::names_equal_ci(std::span<const uint16_t> a,
                                  std::span<const uint16_t> b) const noexcept
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (std::size_t i = 0U; i < a.size(); ++i)
    {
        if (upcase_char(a[i]) != upcase_char(b[i]))
        {
            return false;
        }
    }
    return true;
}

uint16_t exfat_volume::hash_utf16_name(std::span<const uint16_t> name) const noexcept
{
    std::array<uint16_t, k_max_name_chars> up{};
    const std::size_t n = (name.size() < k_max_name_chars) ? name.size() : k_max_name_chars;
    for (std::size_t i = 0U; i < n; ++i)
    {
        up[i] = upcase_char(name[i]);
    }
    return compute_name_hash(std::span<const uint16_t>(up.data(), n));
}

// ── Directory slot I/O & entry-set operations ─────────────────────────────────

core::error exfat_volume::dir_slot_location(const chain_desc& dir,
                                            uint64_t slot_idx,
                                            uint64_t& out_lba,
                                            uint32_t& out_offset) noexcept
{
    const uint64_t byte_off = slot_idx * static_cast<uint64_t>(k_dir_entry_size);
    if (!dir.is_root && byte_off >= dir.data_length)
    {
        return core::error::out_of_range;
    }
    const uint32_t clus_idx = static_cast<uint32_t>(byte_off / m_bytes_per_cluster);
    const uint32_t off_in_clus = static_cast<uint32_t>(byte_off % m_bytes_per_cluster);
    const uint32_t sec_in_clus = off_in_clus / m_bytes_per_sector;
    const uint32_t off_in_sec = off_in_clus % m_bytes_per_sector;

    uint32_t clus = 0U;
    const core::error err = chain_cluster_at(dir, clus_idx, clus);
    if (err != core::error::ok)
    {
        return err;
    }
    out_lba = cluster_to_sector(clus) + sec_in_clus;
    out_offset = off_in_sec;
    return core::error::ok;
}

core::error exfat_volume::dir_read_slot(const chain_desc& dir,
                                        uint64_t slot_idx,
                                        uint8_t out[k_dir_entry_size]) noexcept
{
    uint64_t lba = 0U;
    uint32_t off = 0U;
    core::error err = dir_slot_location(dir, slot_idx, lba, off);
    if (err != core::error::ok)
    {
        return err;
    }
    err = read_sector_raw(lba, m_arena.sector_buf.data());
    if (err != core::error::ok)
    {
        return err;
    }
    std::memcpy(out, m_arena.sector_buf.data() + off, k_dir_entry_size);
    return core::error::ok;
}

core::error exfat_volume::dir_write_slot(const chain_desc& dir,
                                         uint64_t slot_idx,
                                         const uint8_t in[k_dir_entry_size]) noexcept
{
    uint64_t lba = 0U;
    uint32_t off = 0U;
    core::error err = dir_slot_location(dir, slot_idx, lba, off);
    if (err != core::error::ok)
    {
        return err;
    }
    err = read_sector_raw(lba, m_arena.sector_buf.data());
    if (err != core::error::ok)
    {
        return err;
    }
    std::memcpy(m_arena.sector_buf.data() + off, in, k_dir_entry_size);
    return write_sector_raw(lba, m_arena.sector_buf.data());
}

core::error exfat_volume::dir_read_entry_set(
    const chain_desc& dir,
    uint64_t slot_idx,
    file_entry_info& out_info,
    std::array<uint16_t, k_max_name_chars>& out_name,
    uint64_t& out_slots_consumed) noexcept
{
    uint8_t set_buf[k_max_entry_set_count * k_dir_entry_size]{};
    core::error err = dir_read_slot(dir, slot_idx, set_buf);
    if (err != core::error::ok)
    {
        return err;
    }
    if (set_buf[0] != k_entry_file)
    {
        return core::error::corrupt_metadata;
    }
    const uint8_t secondary_count = set_buf[1];
    if (secondary_count < 2U || secondary_count > k_max_secondary_count)
    {
        return core::error::corrupt_metadata;
    }

    const uint32_t total_entries = 1U + static_cast<uint32_t>(secondary_count);
    for (uint32_t i = 1U; i < total_entries; ++i)
    {
        err = dir_read_slot(dir, slot_idx + i, set_buf + (i * k_dir_entry_size));
        if (err != core::error::ok)
        {
            return (err == core::error::out_of_range) ? core::error::corrupt_metadata : err;
        }
    }

    // Verify exact 16-bit entry-set checksum (Section 7.4.1)
    const uint16_t stored_csum = core::read_le16_unchecked(set_buf + 2U);
    const uint16_t computed_csum = entry_set_checksum(
        std::span<const uint8_t>(set_buf, total_entries * k_dir_entry_size));
    if (stored_csum != computed_csum)
    {
        return core::error::corrupt_metadata;
    }

    // Entry 1 must be 0xC0 Stream Extension
    const uint8_t* stream = set_buf + k_dir_entry_size;
    if (stream[0] != k_entry_stream_ext)
    {
        return core::error::corrupt_metadata;
    }

    file_entry_info info{};
    info.secondary_count = secondary_count;
    info.set_checksum = stored_csum;
    info.attributes = core::read_le16_unchecked(set_buf + 4U);
    info.create_timestamp = core::read_le32_unchecked(set_buf + 8U);
    info.modify_timestamp = core::read_le32_unchecked(set_buf + 12U);
    info.access_timestamp = core::read_le32_unchecked(set_buf + 16U);
    info.create_10ms = set_buf[20];
    info.modify_10ms = set_buf[21];
    info.create_utc_offset = set_buf[22];
    info.modify_utc_offset = set_buf[23];
    info.access_utc_offset = set_buf[24];

    info.general_secondary_flags = stream[1];
    info.name_length = stream[3];
    info.name_hash = core::read_le16_unchecked(stream + 4U);
    info.valid_data_length = core::read_le64_unchecked(stream + 8U);
    info.first_cluster = core::read_le32_unchecked(stream + 20U);
    info.data_length = core::read_le64_unchecked(stream + 24U);

    if (info.name_length == 0U)
    {
        return core::error::corrupt_metadata;
    }

    // Extract UTF-16LE filename from 0xC1 File Name entries
    std::size_t copied = 0U;
    for (uint32_t i = 2U; i < total_entries && copied < info.name_length; ++i)
    {
        const uint8_t* fn = set_buf + (i * k_dir_entry_size);
        if (fn[0] != k_entry_file_name)
        {
            break;
        }
        for (std::size_t k = 0U; k < k_chars_per_name_entry && copied < info.name_length; ++k)
        {
            out_name[copied++] = core::read_le16_unchecked(fn + 2U + k * 2U);
        }
    }
    if (copied < info.name_length)
    {
        return core::error::corrupt_metadata;
    }

    out_info = info;
    out_slots_consumed = total_entries;
    return core::error::ok;
}

core::error exfat_volume::dir_find(const chain_desc& dir,
                                   std::span<const uint16_t> target_name,
                                   dir_match& out) noexcept
{
    const uint16_t target_hash = hash_utf16_name(target_name);
    uint64_t slot = 0U;
    uint8_t raw[k_dir_entry_size]{};

    while (true)
    {
        const core::error rerr = dir_read_slot(dir, slot, raw);
        if (rerr == core::error::out_of_range)
        {
            return core::error::not_found;
        }
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        if (raw[0] == k_entry_end)
        {
            return core::error::not_found;
        }
        if (raw[0] == k_entry_file)
        {
            file_entry_info info{};
            std::array<uint16_t, k_max_name_chars> name_buf{};
            uint64_t consumed = 0U;
            const core::error serr = dir_read_entry_set(dir, slot, info, name_buf, consumed);
            if (serr != core::error::ok)
            {
                return serr;
            }
            if (info.name_length == target_name.size() && info.name_hash == target_hash &&
                names_equal_ci(std::span<const uint16_t>(name_buf.data(), info.name_length),
                               target_name))
            {
                out.parent_dir = dir;
                out.slot_idx = slot;
                out.info = info;
                out.utf16_name = name_buf;
                return core::error::ok;
            }
            slot += consumed;
            continue;
        }
        ++slot;
    }
}

core::error exfat_volume::dir_grow(resolved_dir& rdir) noexcept
{
    if (rdir.dir.is_root)
    {
        uint32_t cur = rdir.dir.first_cluster;
        uint32_t guard = 0U;
        while (guard < m_boot.cluster_count)
        {
            ++guard;
            uint32_t next = 0U;
            const core::error err = fat_read(cur, next);
            if (err != core::error::ok)
            {
                return err;
            }
            if (next == k_fat_entry_eoc)
            {
                break;
            }
            if (!is_valid_cluster(next))
            {
                return core::error::corrupt_metadata;
            }
            cur = next;
        }
        uint32_t new_c = 0U;
        core::error err = alloc_cluster(cur + 1U, new_c);
        if (err != core::error::ok)
        {
            return err;
        }
        err = zero_cluster(new_c);
        if (err != core::error::ok)
        {
            return err;
        }
        err = fat_write(cur, new_c);
        if (err != core::error::ok)
        {
            return err;
        }
        return fat_write(new_c, k_fat_entry_eoc);
    }

    // Subdirectory growth
    const uint32_t cur_clusters = ceil_div_u64_to_u32(rdir.dir.data_length, m_bytes_per_cluster);
    uint32_t new_c = 0U;
    if (rdir.dir.no_fat_chain)
    {
        const uint32_t candidate = rdir.dir.first_cluster + cur_clusters;
        bool cand_used = true;
        if (is_valid_cluster(candidate) && bitmap_get(candidate, cand_used) == core::error::ok &&
            !cand_used)
        {
            const core::error serr = bitmap_set(candidate, true);
            if (serr != core::error::ok)
            {
                return serr;
            }
            new_c = candidate;
        }
        else
        {
            // Fragmentation: materialize existing contiguous clusters into FAT
            core::error err = materialize_fat_chain(rdir.dir.first_cluster, cur_clusters);
            if (err != core::error::ok)
            {
                return err;
            }
            err = alloc_cluster(candidate, new_c);
            if (err != core::error::ok)
            {
                return err;
            }
            const uint32_t last_c = rdir.dir.first_cluster + cur_clusters - 1U;
            err = fat_write(last_c, new_c);
            if (err != core::error::ok)
            {
                return err;
            }
            err = fat_write(new_c, k_fat_entry_eoc);
            if (err != core::error::ok)
            {
                return err;
            }
            rdir.dir.no_fat_chain = false;
        }
    }
    else
    {
        uint32_t last_c = 0U;
        core::error err = chain_cluster_at(rdir.dir, cur_clusters - 1U, last_c);
        if (err != core::error::ok)
        {
            return err;
        }
        err = alloc_cluster(last_c + 1U, new_c);
        if (err != core::error::ok)
        {
            return err;
        }
        err = fat_write(last_c, new_c);
        if (err != core::error::ok)
        {
            return err;
        }
        err = fat_write(new_c, k_fat_entry_eoc);
        if (err != core::error::ok)
        {
            return err;
        }
    }

    const core::error zerr = zero_cluster(new_c);
    if (zerr != core::error::ok)
    {
        return zerr;
    }

    rdir.dir.data_length += static_cast<uint64_t>(m_bytes_per_cluster);
    if (rdir.has_parent)
    {
        const uint8_t sflags = static_cast<uint8_t>(
            k_sflag_allocation_possible | (rdir.dir.no_fat_chain ? k_sflag_no_fat_chain : 0U));
        return dir_update_entry_set_meta(rdir.parent_dir, rdir.parent_slot_idx,
                                         rdir.parent_secondary_count, rdir.dir.first_cluster,
                                         rdir.dir.data_length, rdir.dir.data_length, sflags);
    }
    return core::error::ok;
}

core::error exfat_volume::dir_find_free_slots(resolved_dir& rdir,
                                              uint32_t needed,
                                              uint64_t& out_start_slot) noexcept
{
    uint64_t run_start = 0U;
    uint32_t run_len = 0U;
    uint64_t slot = 0U;
    uint8_t raw[k_dir_entry_size]{};

    while (true)
    {
        const core::error rerr = dir_read_slot(rdir.dir, slot, raw);
        if (rerr == core::error::out_of_range)
        {
            // Grow directory by 1 cluster and continue scanning
            const core::error gerr = dir_grow(rdir);
            if (gerr != core::error::ok)
            {
                return gerr;
            }
            continue;
        }
        if (rerr != core::error::ok)
        {
            return rerr;
        }

        if (raw[0] == k_entry_end || (raw[0] & k_entry_in_use_mask) == 0U)
        {
            if (run_len == 0U)
            {
                run_start = slot;
            }
            ++run_len;
            if (run_len == needed)
            {
                out_start_slot = run_start;
                return core::error::ok;
            }
        }
        else
        {
            run_len = 0U;
        }
        ++slot;
    }
}

core::error exfat_volume::dir_create_entry_set(resolved_dir& rdir,
                                               std::span<const uint16_t> utf16_name,
                                               const file_entry_info& info,
                                               uint64_t& out_slot_idx,
                                               uint8_t& out_secondary_count) noexcept
{
    const uint32_t name_entries = static_cast<uint32_t>(
        (utf16_name.size() + k_chars_per_name_entry - 1U) / k_chars_per_name_entry);
    const uint8_t secondary_count = static_cast<uint8_t>(1U + name_entries);
    const uint32_t total_entries = 1U + static_cast<uint32_t>(secondary_count);

    uint64_t start_slot = 0U;
    core::error err = dir_find_free_slots(rdir, total_entries, start_slot);
    if (err != core::error::ok)
    {
        return err;
    }

    uint8_t set_buf[k_max_entry_set_count * k_dir_entry_size]{};
    const uint32_t ts = (info.create_timestamp != 0U) ? info.create_timestamp : k_default_dos_timestamp;
    const uint32_t mts = (info.modify_timestamp != 0U) ? info.modify_timestamp : ts;
    const uint32_t ats = (info.access_timestamp != 0U) ? info.access_timestamp : mts;

    serialize_file_entry(set_buf, secondary_count, info.attributes, ts, mts, ats);
    const uint16_t nhash = hash_utf16_name(utf16_name);
    serialize_stream_ext_entry(set_buf + k_dir_entry_size, info.general_secondary_flags,
                               static_cast<uint8_t>(utf16_name.size()), nhash,
                               info.valid_data_length, info.first_cluster, info.data_length);

    for (uint32_t i = 0U; i < name_entries; ++i)
    {
        const std::size_t offset = static_cast<std::size_t>(i) * k_chars_per_name_entry;
        const std::size_t rem = utf16_name.size() - offset;
        const std::size_t chunk_len = (rem < k_chars_per_name_entry) ? rem : k_chars_per_name_entry;
        serialize_file_name_entry(set_buf + ((2U + i) * k_dir_entry_size),
                                  utf16_name.subspan(offset, chunk_len));
    }

    const uint16_t csum = entry_set_checksum(
        std::span<const uint8_t>(set_buf, total_entries * k_dir_entry_size));
    (void)core::store_le16(std::span<uint8_t>(set_buf, k_dir_entry_size), 2U, csum);

    for (uint32_t i = 0U; i < total_entries; ++i)
    {
        err = dir_write_slot(rdir.dir, start_slot + i, set_buf + (i * k_dir_entry_size));
        if (err != core::error::ok)
        {
            return err;
        }
    }

    out_slot_idx = start_slot;
    out_secondary_count = secondary_count;
    return core::error::ok;
}

core::error exfat_volume::dir_update_entry_set_meta(
    const chain_desc& parent_dir,
    uint64_t slot_idx,
    uint8_t secondary_count,
    uint32_t first_cluster,
    uint64_t data_length,
    uint64_t valid_data_length,
    uint8_t general_secondary_flags) noexcept
{
    if (secondary_count < 2U || secondary_count > k_max_secondary_count)
    {
        return core::error::corrupt_metadata;
    }
    const uint32_t total_entries = 1U + static_cast<uint32_t>(secondary_count);
    uint8_t set_buf[k_max_entry_set_count * k_dir_entry_size]{};

    for (uint32_t i = 0U; i < total_entries; ++i)
    {
        const core::error err = dir_read_slot(parent_dir, slot_idx + i, set_buf + (i * k_dir_entry_size));
        if (err != core::error::ok)
        {
            return err;
        }
    }
    if (set_buf[0] != k_entry_file || set_buf[k_dir_entry_size] != k_entry_stream_ext)
    {
        return core::error::corrupt_metadata;
    }

    uint8_t* stream = set_buf + k_dir_entry_size;
    stream[1] = static_cast<uint8_t>(general_secondary_flags | k_sflag_allocation_possible);
    (void)core::store_le64(std::span<uint8_t>(stream, k_dir_entry_size), 8U, valid_data_length);
    (void)core::store_le32(std::span<uint8_t>(stream, k_dir_entry_size), 20U, first_cluster);
    (void)core::store_le64(std::span<uint8_t>(stream, k_dir_entry_size), 24U, data_length);

    const uint16_t csum = entry_set_checksum(
        std::span<const uint8_t>(set_buf, total_entries * k_dir_entry_size));
    (void)core::store_le16(std::span<uint8_t>(set_buf, k_dir_entry_size), 2U, csum);

    // Only entries 0 (SetChecksum) and 1 (Stream Extension) changed
    core::error err = dir_write_slot(parent_dir, slot_idx, set_buf);
    if (err != core::error::ok)
    {
        return err;
    }
    return dir_write_slot(parent_dir, slot_idx + 1U, stream);
}

core::error exfat_volume::dir_delete_entry_set(const chain_desc& parent_dir,
                                               uint64_t slot_idx,
                                               uint8_t secondary_count) noexcept
{
    const uint32_t total_entries = 1U + static_cast<uint32_t>(secondary_count);
    uint8_t raw[k_dir_entry_size]{};
    for (uint32_t i = 0U; i < total_entries; ++i)
    {
        core::error err = dir_read_slot(parent_dir, slot_idx + i, raw);
        if (err != core::error::ok)
        {
            return err;
        }
        raw[0] = static_cast<uint8_t>(raw[0] & static_cast<uint8_t>(~k_entry_in_use_mask));
        err = dir_write_slot(parent_dir, slot_idx + i, raw);
        if (err != core::error::ok)
        {
            return err;
        }
    }
    return core::error::ok;
}

core::error exfat_volume::dir_is_empty(const chain_desc& dir, bool& out_empty) noexcept
{
    uint64_t slot = 0U;
    uint8_t raw[k_dir_entry_size]{};
    while (true)
    {
        const core::error rerr = dir_read_slot(dir, slot, raw);
        if (rerr == core::error::out_of_range)
        {
            out_empty = true;
            return core::error::ok;
        }
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        if (raw[0] == k_entry_end)
        {
            out_empty = true;
            return core::error::ok;
        }
        if (raw[0] == k_entry_file)
        {
            out_empty = false;
            return core::error::ok;
        }
        ++slot;
    }
}

// ── Path resolution ───────────────────────────────────────────────────────────

core::error exfat_volume::resolve_parent_dir(std::string_view path,
                                             resolved_dir& out_parent,
                                             std::string_view& out_leaf) noexcept
{
    if (path.empty() || path[0] != '/')
    {
        return core::error::invalid_argument;
    }
    while (path.size() > 1U && path.back() == '/')
    {
        path.remove_suffix(1U);
    }
    if (path == "/")
    {
        return core::error::invalid_argument;
    }

    resolved_dir cur{};
    cur.dir = root_chain();
    cur.has_parent = false;

    std::size_t pos = 1U;
    while (pos < path.size())
    {
        const std::size_t slash = path.find('/', pos);
        if (slash == std::string_view::npos)
        {
            out_parent = cur;
            out_leaf = path.substr(pos);
            return out_leaf.empty() ? core::error::invalid_argument : core::error::ok;
        }

        const std::string_view comp = path.substr(pos, slash - pos);
        if (comp.empty())
        {
            pos = slash + 1U;
            continue;
        }

        std::array<uint16_t, k_max_name_chars> comp_u16{};
        std::size_t comp_len = 0U;
        core::error err = utf8_to_utf16(comp, comp_u16, comp_len);
        if (err != core::error::ok)
        {
            return err;
        }
        err = validate_exfat_name(std::span<const uint16_t>(comp_u16.data(), comp_len));
        if (err != core::error::ok)
        {
            return err;
        }

        dir_match match{};
        err = dir_find(cur.dir, std::span<const uint16_t>(comp_u16.data(), comp_len), match);
        if (err != core::error::ok)
        {
            return err;
        }
        if (!match.info.is_directory())
        {
            return core::error::not_a_directory;
        }

        resolved_dir next{};
        next.dir = chain_desc{
            .first_cluster = match.info.first_cluster,
            .data_length = match.info.data_length,
            .no_fat_chain = match.info.no_fat_chain(),
            .is_root = false,
        };
        next.has_parent = true;
        next.parent_dir = cur.dir;
        next.parent_slot_idx = match.slot_idx;
        next.parent_secondary_count = match.info.secondary_count;
        cur = next;
        pos = slash + 1U;
    }

    return core::error::invalid_argument;
}

core::error exfat_volume::resolve_directory(std::string_view path,
                                            resolved_dir& out_dir) noexcept
{
    if (path.empty() || path[0] != '/')
    {
        return core::error::invalid_argument;
    }
    while (path.size() > 1U && path.back() == '/')
    {
        path.remove_suffix(1U);
    }
    if (path == "/")
    {
        out_dir = resolved_dir{};
        out_dir.dir = root_chain();
        out_dir.has_parent = false;
        return core::error::ok;
    }

    resolved_dir parent{};
    std::string_view leaf{};
    core::error err = resolve_parent_dir(path, parent, leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    std::array<uint16_t, k_max_name_chars> leaf_u16{};
    std::size_t leaf_len = 0U;
    err = utf8_to_utf16(leaf, leaf_u16, leaf_len);
    if (err != core::error::ok)
    {
        return err;
    }
    err = validate_exfat_name(std::span<const uint16_t>(leaf_u16.data(), leaf_len));
    if (err != core::error::ok)
    {
        return err;
    }

    dir_match match{};
    err = dir_find(parent.dir, std::span<const uint16_t>(leaf_u16.data(), leaf_len), match);
    if (err != core::error::ok)
    {
        return err;
    }
    if (!match.info.is_directory())
    {
        return core::error::not_a_directory;
    }

    out_dir.dir = chain_desc{
        .first_cluster = match.info.first_cluster,
        .data_length = match.info.data_length,
        .no_fat_chain = match.info.no_fat_chain(),
        .is_root = false,
    };
    out_dir.has_parent = true;
    out_dir.parent_dir = parent.dir;
    out_dir.parent_slot_idx = match.slot_idx;
    out_dir.parent_secondary_count = match.info.secondary_count;
    return core::error::ok;
}

// ── mount / unmount / format ──────────────────────────────────────────────────

core::error exfat_volume::mount(bool read_only) noexcept
{
    if (m_mounted)
    {
        return core::error::already_mounted;
    }

    m_arena.reset();
    m_fat_buf_lba = UINT64_MAX;
    m_fat_buf_dirty = false;
    m_bitmap_buf_lba = UINT64_MAX;
    m_bitmap_buf_dirty = false;
    m_used_backup_boot = false;
    m_was_dirty_on_mount = false;

    // Try Main Boot Region (sectors 0..11), fall back to Backup Boot Region (sectors 12..23)
    boot_sector bs{};
    core::error err = load_boot_region(k_main_boot_sector, bs);
    if (err != core::error::ok)
    {
        const core::error backup_err = load_boot_region(k_backup_boot_sector, bs);
        if (backup_err != core::error::ok)
        {
            return err;
        }
        m_used_backup_boot = true;
    }

    m_boot = bs;
    m_bytes_per_sector = bs.bytes_per_sector();
    m_sectors_per_cluster = bs.sectors_per_cluster();
    m_bytes_per_cluster = bs.bytes_per_cluster();
    m_read_only = read_only || m_dev.info().read_only;
    m_was_dirty_on_mount = (bs.volume_flags & k_vflag_volume_dirty) != 0U;

    // Scan Root Directory for required 0x81 Allocation Bitmap and 0x82 Up-Case Table entries
    const uint8_t target_bitmap_flag =
        (m_boot.number_of_fats == 2U && (m_boot.volume_flags & k_vflag_active_fat) != 0U)
            ? k_bitmap_flag_second
            : 0U;
    bool found_bitmap = false;
    bool found_upcase = false;
    m_bitmap = alloc_bitmap_entry{};
    m_upcase = upcase_table_entry{};

    const chain_desc root = root_chain();
    uint64_t slot = 0U;
    uint8_t raw[k_dir_entry_size]{};
    while (true)
    {
        err = dir_read_slot(root, slot, raw);
        if (err == core::error::out_of_range)
        {
            break;
        }
        if (err != core::error::ok)
        {
            return err;
        }
        if (raw[0] == k_entry_end)
        {
            break;
        }
        if (raw[0] == k_entry_alloc_bitmap)
        {
            const uint8_t bflag = static_cast<uint8_t>(raw[1] & k_bitmap_flag_second);
            if (!found_bitmap || bflag == target_bitmap_flag)
            {
                m_bitmap.flags = raw[1];
                m_bitmap.first_cluster = core::read_le32_unchecked(raw + 20U);
                m_bitmap.data_length = core::read_le64_unchecked(raw + 24U);
                found_bitmap = true;
            }
        }
        else if (raw[0] == k_entry_upcase_table && !found_upcase)
        {
            m_upcase.checksum = core::read_le32_unchecked(raw + 4U);
            m_upcase.first_cluster = core::read_le32_unchecked(raw + 20U);
            m_upcase.data_length = core::read_le64_unchecked(raw + 24U);
            found_upcase = true;
        }
        ++slot;
    }

    if (!found_bitmap || !found_upcase)
    {
        return core::error::corrupt_metadata;
    }

    const uint64_t min_bitmap_bytes = (static_cast<uint64_t>(m_boot.cluster_count) + 7ULL) >> 3U;
    if (!is_valid_cluster(m_bitmap.first_cluster) || m_bitmap.data_length < min_bitmap_bytes)
    {
        return core::error::corrupt_metadata;
    }

    // Load and checksum-verify Up-Case Table
    err = load_upcase_table();
    if (err != core::error::ok)
    {
        return err;
    }

    // Count free clusters from Allocation Bitmap
    err = count_free_clusters();
    if (err != core::error::ok)
    {
        return err;
    }

    m_next_alloc_cluster = k_first_data_cluster;

    // Set VolumeDirty bit if mounted read-write (Section 3.1.14)
    if (!m_read_only)
    {
        err = set_volume_dirty(true);
        if (err != core::error::ok)
        {
            return err;
        }
    }

    m_mounted = true;
    return core::error::ok;
}

core::error exfat_volume::unmount() noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }

    core::error first_err = core::error::ok;
    for (auto& fh : m_arena.files)
    {
        if (fh.in_use)
        {
            const core::error ferr = flush_file_metadata(fh);
            if (first_err == core::error::ok && ferr != core::error::ok)
            {
                first_err = ferr;
            }
            fh.in_use = false;
        }
    }
    for (auto& dh : m_arena.dirs)
    {
        dh.in_use = false;
    }

    const core::error berr = bitmap_flush();
    if (first_err == core::error::ok && berr != core::error::ok)
    {
        first_err = berr;
    }
    const core::error ferr = fat_flush();
    if (first_err == core::error::ok && ferr != core::error::ok)
    {
        first_err = ferr;
    }

    if (!m_read_only && first_err == core::error::ok)
    {
        const core::error derr = set_volume_dirty(false);
        if (derr != core::error::ok)
        {
            first_err = derr;
        }
    }

    if (!m_read_only)
    {
        const core::error serr = m_dev.sync();
        if (first_err == core::error::ok && serr != core::error::ok)
        {
            first_err = serr;
        }
    }

    m_mounted = false;
    m_fat_buf_lba = UINT64_MAX;
    m_fat_buf_dirty = false;
    m_bitmap_buf_lba = UINT64_MAX;
    m_bitmap_buf_dirty = false;
    return first_err;
}

core::error exfat_volume::format(partition::destructive_authorization auth) noexcept
{
    return format(auth, format_options{});
}

core::error exfat_volume::format(partition::destructive_authorization auth,
                                 const format_options& opts) noexcept
{
    if (!auth.confirmed)
    {
        return core::error::authorization_required;
    }
    if (m_mounted)
    {
        return core::error::busy;
    }

    const block::block_device_info dev_info = m_dev.info();
    if (dev_info.read_only)
    {
        return core::error::read_only;
    }
    if (dev_info.sector_size < 512U || dev_info.sector_size > exfat_arena::k_max_sector_size ||
        !is_power_of_two(dev_info.sector_size))
    {
        return core::error::unsupported;
    }

    const uint32_t bps = dev_info.sector_size;
    const uint8_t bps_shift = log2_exact(bps);
    const uint64_t total_sectors = dev_info.sector_count;

    uint32_t spc = (opts.sectors_per_cluster == 0U)
                       ? choose_sectors_per_cluster(total_sectors, bps)
                       : opts.sectors_per_cluster;
    if (!is_power_of_two(spc))
    {
        return core::error::invalid_argument;
    }
    const uint8_t spc_shift = log2_exact(spc);
    if (static_cast<uint32_t>(bps_shift) + static_cast<uint32_t>(spc_shift) > k_max_cluster_shift_sum)
    {
        return core::error::invalid_argument;
    }

    const uint32_t fat_offset = 24U;
    if (total_sectors <= fat_offset + 8ULL * spc)
    {
        return core::error::no_space;
    }

    // Compute FAT length and cluster count iteratively
    uint64_t avail_sectors = total_sectors - fat_offset;
    uint64_t est_clusters = avail_sectors / spc;
    if (est_clusters > k_max_cluster_count)
    {
        est_clusters = k_max_cluster_count;
    }

    uint32_t fat_length =
        ceil_div_u64_to_u32((est_clusters + 2ULL) * 4ULL, bps);
    uint32_t cluster_heap_offset = fat_offset + fat_length;
    // Align cluster heap to sectors_per_cluster when space permits (improves flash alignment)
    if (spc > 1U && (cluster_heap_offset % spc) != 0U)
    {
        const uint32_t aligned = ((cluster_heap_offset + spc - 1U) / spc) * spc;
        if (static_cast<uint64_t>(aligned) + 4ULL * spc <= total_sectors)
        {
            cluster_heap_offset = aligned;
        }
    }

    if (static_cast<uint64_t>(cluster_heap_offset) >= total_sectors)
    {
        return core::error::no_space;
    }
    uint64_t cluster_count64 = (total_sectors - cluster_heap_offset) / spc;
    if (cluster_count64 > k_max_cluster_count)
    {
        cluster_count64 = k_max_cluster_count;
    }
    if (cluster_count64 < 4ULL)
    {
        return core::error::no_space;
    }
    const uint32_t cluster_count = static_cast<uint32_t>(cluster_count64);
    fat_length = ceil_div_u64_to_u32((static_cast<uint64_t>(cluster_count) + 2ULL) * 4ULL, bps);
    if (fat_offset + fat_length > cluster_heap_offset)
    {
        return core::error::no_space;
    }

    const uint32_t bpc = bps * spc;
    const uint64_t bitmap_bytes = (static_cast<uint64_t>(cluster_count) + 7ULL) >> 3U;
    const uint32_t bitmap_clusters = ceil_div_u64_to_u32(bitmap_bytes, bpc);
    const uint32_t bitmap_first_cluster = k_first_data_cluster;
    const uint32_t upcase_first_cluster = bitmap_first_cluster + bitmap_clusters;
    const uint32_t root_first_cluster = upcase_first_cluster + 1U;

    if (static_cast<uint64_t>(root_first_cluster) > static_cast<uint64_t>(cluster_count) + 1ULL)
    {
        return core::error::no_space;
    }

    // Set temporary geometry so raw sector helpers work during format
    m_bytes_per_sector = bps;
    m_sectors_per_cluster = spc;
    m_bytes_per_cluster = bpc;
    m_boot = boot_sector{
        .partition_offset = opts.partition_offset,
        .volume_length = total_sectors,
        .fat_offset = fat_offset,
        .fat_length = fat_length,
        .cluster_heap_offset = cluster_heap_offset,
        .cluster_count = cluster_count,
        .root_dir_cluster = root_first_cluster,
        .volume_serial = opts.volume_serial,
        .fs_revision = k_fs_revision_1_00,
        .volume_flags = 0U,
        .bytes_per_sector_shift = bps_shift,
        .sectors_per_cluster_shift = spc_shift,
        .number_of_fats = 1U,
        .drive_select = 0x80U,
        .percent_in_use = 0xFFU,
    };
    m_fat_buf_lba = UINT64_MAX;
    m_fat_buf_dirty = false;
    m_bitmap_buf_lba = UINT64_MAX;
    m_bitmap_buf_dirty = false;

    // 1. Write FAT region (zeroed except entries 0, 1, bitmap chain, upcase EOC, root EOC)
    const uint32_t entries_per_fat_sec = bps / 4U;
    const uint32_t highest_init_fat_sec = root_first_cluster / entries_per_fat_sec;

    std::memset(m_arena.fat_buf.data(), 0, bps);
    // Zero remaining FAT sectors only up to what's needed (or full FAT for small volumes;
    // for >4 GiB volumes, FAT can be large so we zero every FAT sector cleanly).
    // Note: Only zero sectors beyond highest_init_fat_sec if fat_length is modest, or always zero
    // all FAT sectors? Wait: on a 16 GiB sparse volume with 128 KiB clusters, cluster_count = 131,072
    // -> FAT is 512 KiB = 1024 sectors (instant!). So zeroing all FAT sectors is both fast and clean!
    for (uint32_t s = 0U; s < fat_length; ++s)
    {
        if (s <= highest_init_fat_sec)
        {
            std::memset(m_arena.fat_buf.data(), 0, bps);
            const uint32_t base_c = s * entries_per_fat_sec;
            for (uint32_t k = 0U; k < entries_per_fat_sec; ++k)
            {
                const uint32_t c = base_c + k;
                uint32_t val = 0U;
                if (c == 0U)
                {
                    val = k_fat_entry_media;
                }
                else if (c == 1U)
                {
                    val = k_fat_entry_eoc;
                }
                else if (c >= bitmap_first_cluster && c < bitmap_first_cluster + bitmap_clusters)
                {
                    val = (c + 1U < bitmap_first_cluster + bitmap_clusters) ? (c + 1U)
                                                                            : k_fat_entry_eoc;
                }
                else if (c == upcase_first_cluster || c == root_first_cluster)
                {
                    val = k_fat_entry_eoc;
                }
                if (val != 0U)
                {
                    (void)core::store_le32(std::span<uint8_t>(m_arena.fat_buf.data(), bps),
                                           k * 4U, val);
                }
            }
            const core::error err = write_sector_raw(fat_offset + s, m_arena.fat_buf.data());
            if (err != core::error::ok)
            {
                return err;
            }
            std::memset(m_arena.fat_buf.data(), 0, bps);
        }
        else
        {
            const core::error err = write_sector_raw(fat_offset + s, m_arena.fat_buf.data());
            if (err != core::error::ok)
            {
                return err;
            }
        }
    }

    // 2. Write Allocation Bitmap clusters (mark clusters 2..root_first_cluster as allocated)
    const uint32_t pre_alloc_clusters = root_first_cluster - k_first_data_cluster + 1U;
    for (uint32_t bc = 0U; bc < bitmap_clusters; ++bc)
    {
        const uint64_t base_lba = cluster_to_sector(bitmap_first_cluster + bc);
        for (uint32_t s = 0U; s < spc; ++s)
        {
            std::memset(m_arena.bitmap_buf.data(), 0, bps);
            const uint64_t sec_byte_start =
                (static_cast<uint64_t>(bc) * bpc) + (static_cast<uint64_t>(s) * bps);
            const uint64_t sec_bit_start = sec_byte_start * 8ULL;
            if (sec_bit_start < pre_alloc_clusters)
            {
                const uint64_t bits_in_sec =
                    ((pre_alloc_clusters - sec_bit_start) < (static_cast<uint64_t>(bps) * 8ULL))
                        ? (pre_alloc_clusters - sec_bit_start)
                        : (static_cast<uint64_t>(bps) * 8ULL);
                for (uint64_t b = 0U; b < bits_in_sec; ++b)
                {
                    const std::size_t byte_idx = static_cast<std::size_t>(b >> 3U);
                    m_arena.bitmap_buf[byte_idx] =
                        static_cast<uint8_t>(m_arena.bitmap_buf[byte_idx] | (1U << (b & 7U)));
                }
            }
            const core::error err = write_sector_raw(base_lba + s, m_arena.bitmap_buf.data());
            if (err != core::error::ok)
            {
                return err;
            }
        }
    }

    // 3. Write Up-Case Table cluster
    core::error err = zero_cluster(upcase_first_cluster);
    if (err != core::error::ok)
    {
        return err;
    }
    std::memset(m_arena.aux_buf.data(), 0, bps);
    const std::size_t upcase_bytes =
        build_standard_upcase_table(std::span<uint8_t>(m_arena.aux_buf.data(), bps));
    const uint32_t upcase_csum = upcase_checksum_step(
        0U, std::span<const uint8_t>(m_arena.aux_buf.data(), upcase_bytes));
    err = write_sector_raw(cluster_to_sector(upcase_first_cluster), m_arena.aux_buf.data());
    if (err != core::error::ok)
    {
        return err;
    }

    // 4. Write Root Directory cluster (0x83 Volume Label, 0x81 Allocation Bitmap, 0x82 Up-Case Table)
    err = zero_cluster(root_first_cluster);
    if (err != core::error::ok)
    {
        return err;
    }
    std::memset(m_arena.sector_buf.data(), 0, bps);
    std::size_t entry_off = 0U;

    if (!opts.volume_label.empty())
    {
        std::array<uint16_t, k_max_name_chars> lbl_u16{};
        std::size_t lbl_len = 0U;
        if (utf8_to_utf16(opts.volume_label, lbl_u16, lbl_len) == core::error::ok && lbl_len > 0U)
        {
            const std::size_t clamped = (lbl_len > 11U) ? 11U : lbl_len;
            uint8_t* ent = m_arena.sector_buf.data() + entry_off;
            ent[0] = k_entry_volume_label;
            ent[1] = static_cast<uint8_t>(clamped);
            for (std::size_t i = 0U; i < clamped; ++i)
            {
                (void)core::store_le16(std::span<uint8_t>(ent, k_dir_entry_size), 2U + i * 2U,
                                       lbl_u16[i]);
            }
            entry_off += k_dir_entry_size;
        }
    }

    // 0x81 Allocation Bitmap entry
    {
        uint8_t* ent = m_arena.sector_buf.data() + entry_off;
        ent[0] = k_entry_alloc_bitmap;
        ent[1] = 0x00U;
        (void)core::store_le32(std::span<uint8_t>(ent, k_dir_entry_size), 20U, bitmap_first_cluster);
        (void)core::store_le64(std::span<uint8_t>(ent, k_dir_entry_size), 24U, bitmap_bytes);
        entry_off += k_dir_entry_size;
    }

    // 0x82 Up-Case Table entry
    {
        uint8_t* ent = m_arena.sector_buf.data() + entry_off;
        ent[0] = k_entry_upcase_table;
        (void)core::store_le32(std::span<uint8_t>(ent, k_dir_entry_size), 4U, upcase_csum);
        (void)core::store_le32(std::span<uint8_t>(ent, k_dir_entry_size), 20U, upcase_first_cluster);
        (void)core::store_le64(std::span<uint8_t>(ent, k_dir_entry_size), 24U,
                               static_cast<uint64_t>(upcase_bytes));
    }

    err = write_sector_raw(cluster_to_sector(root_first_cluster), m_arena.sector_buf.data());
    if (err != core::error::ok)
    {
        return err;
    }

    // 5. Build and write Main Boot Region (0..11) and Backup Boot Region (12..23)
    auto write_boot_region = [&](uint64_t base) noexcept -> core::error {
        uint32_t csum = 0U;

        // Sector 0: Main/Backup Boot Sector
        std::memset(m_arena.sector_buf.data(), 0, bps);
        std::span<uint8_t> sec0(m_arena.sector_buf.data(), bps);
        std::memcpy(sec0.data() + k_bpb_jump_boot, k_jump_boot.data(), k_jump_boot.size());
        std::memcpy(sec0.data() + k_bpb_fs_name, k_fs_name.data(), k_fs_name.size());
        (void)core::store_le64(sec0, k_bpb_partition_offset, m_boot.partition_offset);
        (void)core::store_le64(sec0, k_bpb_volume_length, m_boot.volume_length);
        (void)core::store_le32(sec0, k_bpb_fat_offset, m_boot.fat_offset);
        (void)core::store_le32(sec0, k_bpb_fat_length, m_boot.fat_length);
        (void)core::store_le32(sec0, k_bpb_cluster_heap_offset, m_boot.cluster_heap_offset);
        (void)core::store_le32(sec0, k_bpb_cluster_count, m_boot.cluster_count);
        (void)core::store_le32(sec0, k_bpb_root_dir_cluster, m_boot.root_dir_cluster);
        (void)core::store_le32(sec0, k_bpb_volume_serial, m_boot.volume_serial);
        (void)core::store_le16(sec0, k_bpb_fs_revision, m_boot.fs_revision);
        (void)core::store_le16(sec0, k_bpb_volume_flags, 0U);
        sec0[k_bpb_bytes_per_sector_shift] = m_boot.bytes_per_sector_shift;
        sec0[k_bpb_sectors_per_cluster_shift] = m_boot.sectors_per_cluster_shift;
        sec0[k_bpb_number_of_fats] = m_boot.number_of_fats;
        sec0[k_bpb_drive_select] = m_boot.drive_select;
        sec0[k_bpb_percent_in_use] = 0xFFU;
        (void)core::store_le16(sec0, k_bpb_boot_signature, k_boot_signature);

        csum = boot_checksum_step(csum, sec0, 0U);
        core::error werr = write_sector_raw(base, sec0.data());
        if (werr != core::error::ok)
        {
            return werr;
        }

        // Sectors 1..8: Extended Boot Sectors (trailing 0xAA550000)
        std::memset(m_arena.aux_buf.data(), 0, bps);
        std::span<uint8_t> ext_sec(m_arena.aux_buf.data(), bps);
        (void)core::store_le32(ext_sec, bps - 4U, k_ext_boot_signature);
        for (uint32_t s = 1U; s <= 8U; ++s)
        {
            csum = boot_checksum_step(csum, ext_sec, s);
            werr = write_sector_raw(base + s, ext_sec.data());
            if (werr != core::error::ok)
            {
                return werr;
            }
        }

        // Sectors 9..10: OEM Parameters & Reserved (all zeros)
        std::memset(m_arena.aux_buf.data(), 0, bps);
        std::span<uint8_t> zero_sec(m_arena.aux_buf.data(), bps);
        for (uint32_t s = 9U; s <= 10U; ++s)
        {
            csum = boot_checksum_step(csum, zero_sec, s);
            werr = write_sector_raw(base + s, zero_sec.data());
            if (werr != core::error::ok)
            {
                return werr;
            }
        }

        // Sector 11: Boot Checksum (repeated 32-bit LE checksum across entire sector)
        std::span<uint8_t> csum_sec(m_arena.aux_buf.data(), bps);
        for (uint32_t off = 0U; off < bps; off += 4U)
        {
            (void)core::store_le32(csum_sec, off, csum);
        }
        return write_sector_raw(base + k_main_checksum_sector, csum_sec.data());
    };

    err = write_boot_region(k_main_boot_sector);
    if (err != core::error::ok)
    {
        return err;
    }
    err = write_boot_region(k_backup_boot_sector);
    if (err != core::error::ok)
    {
        return err;
    }

    return m_dev.sync();
}

// ── statvfs / stat ────────────────────────────────────────────────────────────

core::result<fs::space_info> exfat_volume::statvfs() noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    const uint64_t cap =
        static_cast<uint64_t>(m_boot.cluster_count) * static_cast<uint64_t>(m_bytes_per_cluster);
    const uint64_t free_b = m_free_clusters * static_cast<uint64_t>(m_bytes_per_cluster);
    return fs::space_info{
        .capacity_bytes = cap,
        .free_bytes = free_b,
        .available_bytes = free_b,
        .block_size = m_bytes_per_cluster,
    };
}

core::result<fs::file_status> exfat_volume::stat(std::string_view path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (path.empty() || path[0] != '/')
    {
        return core::error::invalid_argument;
    }
    while (path.size() > 1U && path.back() == '/')
    {
        path.remove_suffix(1U);
    }
    if (path == "/")
    {
        return fs::file_status{
            .type = fs::file_type::directory,
            .size = 0U,
            .mtime_unix_s = 0U,
            .permissions = 0755U,
            .file_id = 0U,
            .link_count = 1U,
        };
    }

    resolved_dir parent{};
    std::string_view leaf{};
    core::error err = resolve_parent_dir(path, parent, leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    std::array<uint16_t, k_max_name_chars> leaf_u16{};
    std::size_t leaf_len = 0U;
    err = utf8_to_utf16(leaf, leaf_u16, leaf_len);
    if (err != core::error::ok)
    {
        return err;
    }
    err = validate_exfat_name(std::span<const uint16_t>(leaf_u16.data(), leaf_len));
    if (err != core::error::ok)
    {
        return err;
    }

    dir_match match{};
    err = dir_find(parent.dir, std::span<const uint16_t>(leaf_u16.data(), leaf_len), match);
    if (err != core::error::ok)
    {
        return err;
    }

    const bool is_dir = match.info.is_directory();
    uint32_t perms = is_dir ? 0755U : 0644U;
    if ((match.info.attributes & k_attr_read_only) != 0U)
    {
        perms &= ~0222U;
    }

    return fs::file_status{
        .type = is_dir ? fs::file_type::directory : fs::file_type::regular,
        .size = is_dir ? 0U : match.info.data_length,
        .mtime_unix_s = dos_timestamp_to_unix(match.info.modify_timestamp),
        .permissions = perms,
        .file_id = 0U,
        .link_count = 1U,
    };
}

// ── File helpers ──────────────────────────────────────────────────────────────

bool exfat_volume::is_file_open(const chain_desc& parent_dir, uint64_t slot_idx) const noexcept
{
    for (const auto& fh : m_arena.files)
    {
        if (fh.in_use && fh.parent_dir.first_cluster == parent_dir.first_cluster &&
            fh.entry_slot_idx == slot_idx)
        {
            return true;
        }
    }
    return false;
}

core::error exfat_volume::flush_file_metadata(file_slot& fh) noexcept
{
    if (!fh.dirty)
    {
        return core::error::ok;
    }
    const uint8_t sflags = static_cast<uint8_t>(
        k_sflag_allocation_possible | (fh.no_fat_chain ? k_sflag_no_fat_chain : 0U));
    const core::error err =
        dir_update_entry_set_meta(fh.parent_dir, fh.entry_slot_idx, fh.secondary_count,
                                  fh.first_cluster, fh.data_length, fh.valid_data_length, sflags);
    if (err != core::error::ok)
    {
        return err;
    }
    fh.dirty = false;
    return core::error::ok;
}

core::error exfat_volume::ensure_file_clusters(file_slot& fh,
                                               uint32_t target_clusters,
                                               bool allow_no_fat_chain) noexcept
{
    if (target_clusters <= fh.allocated_clusters)
    {
        return core::error::ok;
    }

    const uint32_t needed = target_clusters - fh.allocated_clusters;
    if (needed > m_free_clusters)
    {
        return core::error::no_space;
    }

    // Case 1: Empty file — try contiguous run first!
    if (fh.allocated_clusters == 0U)
    {
        uint32_t first_c = 0U;
        if (alloc_contiguous_run(needed, first_c) == core::error::ok)
        {
            fh.first_cluster = first_c;
            fh.allocated_clusters = needed;
            fh.cached_cluster = first_c;
            fh.cached_cluster_index = 0U;
            if (allow_no_fat_chain)
            {
                fh.no_fat_chain = true;
            }
            else
            {
                const core::error merr = materialize_fat_chain(first_c, needed);
                if (merr != core::error::ok)
                {
                    return merr;
                }
                fh.no_fat_chain = false;
            }
            fh.dirty = true;
            return core::error::ok;
        }

        // Contiguous run not available: allocate fragmented FAT chain
        uint32_t prev_c = 0U;
        for (uint32_t i = 0U; i < needed; ++i)
        {
            uint32_t new_c = 0U;
            core::error err = alloc_cluster(prev_c + 1U, new_c);
            if (err != core::error::ok)
            {
                return err;
            }
            if (i == 0U)
            {
                fh.first_cluster = new_c;
                fh.cached_cluster = new_c;
                fh.cached_cluster_index = 0U;
            }
            else
            {
                err = fat_write(prev_c, new_c);
                if (err != core::error::ok)
                {
                    return err;
                }
            }
            err = fat_write(new_c, k_fat_entry_eoc);
            if (err != core::error::ok)
            {
                return err;
            }
            prev_c = new_c;
            ++fh.allocated_clusters;
        }
        fh.no_fat_chain = false;
        fh.dirty = true;
        return core::error::ok;
    }

    // Case 2: Existing file with NoFatChain
    if (fh.no_fat_chain)
    {
        // Check if we can extend contiguously
        bool all_contig = allow_no_fat_chain;
        if (all_contig)
        {
            const uint32_t start_c = fh.first_cluster + fh.allocated_clusters;
            for (uint32_t i = 0U; i < needed; ++i)
            {
                const uint32_t c = start_c + i;
                bool used = true;
                if (!is_valid_cluster(c) || bitmap_get(c, used) != core::error::ok || used)
                {
                    all_contig = false;
                    break;
                }
            }
            if (all_contig)
            {
                for (uint32_t i = 0U; i < needed; ++i)
                {
                    const core::error serr = bitmap_set(start_c + i, true);
                    if (serr != core::error::ok)
                    {
                        return serr;
                    }
                }
                fh.allocated_clusters += needed;
                fh.dirty = true;
                return core::error::ok;
            }
        }

        // Cannot keep NoFatChain: materialize existing contiguous run into FAT
        const core::error merr = materialize_fat_chain(fh.first_cluster, fh.allocated_clusters);
        if (merr != core::error::ok)
        {
            return merr;
        }
        fh.no_fat_chain = false;
        fh.dirty = true;
    }

    // Case 3: Extend existing FAT chain
    const chain_desc fchain{
        .first_cluster = fh.first_cluster,
        .data_length = fh.data_length,
        .no_fat_chain = false,
        .is_root = false,
    };
    uint32_t last_c = 0U;
    core::error err = chain_cluster_at(fchain, fh.allocated_clusters - 1U, last_c);
    if (err != core::error::ok)
    {
        return err;
    }

    for (uint32_t i = 0U; i < needed; ++i)
    {
        uint32_t new_c = 0U;
        err = alloc_cluster(last_c + 1U, new_c);
        if (err != core::error::ok)
        {
            return err;
        }
        err = fat_write(last_c, new_c);
        if (err != core::error::ok)
        {
            return err;
        }
        err = fat_write(new_c, k_fat_entry_eoc);
        if (err != core::error::ok)
        {
            return err;
        }
        last_c = new_c;
        ++fh.allocated_clusters;
    }
    fh.dirty = true;
    return core::error::ok;
}

core::error exfat_volume::zero_fill_file_range(file_slot& fh,
                                               uint64_t start_off,
                                               uint64_t end_off) noexcept
{
    if (start_off >= end_off)
    {
        return core::error::ok;
    }
    const chain_desc fchain{
        .first_cluster = fh.first_cluster,
        .data_length = static_cast<uint64_t>(fh.allocated_clusters) * m_bytes_per_cluster,
        .no_fat_chain = fh.no_fat_chain,
        .is_root = false,
    };

    uint64_t pos = start_off;
    while (pos < end_off)
    {
        const uint32_t clus_idx = static_cast<uint32_t>(pos / m_bytes_per_cluster);
        const uint32_t off_in_clus = static_cast<uint32_t>(pos % m_bytes_per_cluster);
        const uint32_t sec_in_clus = off_in_clus / m_bytes_per_sector;
        const uint32_t off_in_sec = off_in_clus % m_bytes_per_sector;

        uint32_t clus = 0U;
        if (fh.cached_cluster != 0U && fh.cached_cluster_index == clus_idx)
        {
            clus = fh.cached_cluster;
        }
        else if (fh.cached_cluster != 0U && fh.cached_cluster_index + 1U == clus_idx)
        {
            const core::error nerr = chain_next_cluster(fchain, fh.cached_cluster, clus);
            if (nerr != core::error::ok || !is_valid_cluster(clus))
            {
                return (nerr != core::error::ok) ? nerr : core::error::corrupt_metadata;
            }
            fh.cached_cluster = clus;
            fh.cached_cluster_index = clus_idx;
        }
        else
        {
            const core::error cerr = chain_cluster_at(fchain, clus_idx, clus);
            if (cerr != core::error::ok)
            {
                return cerr;
            }
            fh.cached_cluster = clus;
            fh.cached_cluster_index = clus_idx;
        }

        const uint64_t lba = cluster_to_sector(clus) + sec_in_clus;
        const uint64_t rem = end_off - pos;
        const uint32_t avail = m_bytes_per_sector - off_in_sec;
        const uint32_t chunk = (rem < avail) ? static_cast<uint32_t>(rem) : avail;

        if (off_in_sec == 0U && chunk == m_bytes_per_sector)
        {
            std::memset(m_arena.sector_buf.data(), 0, m_bytes_per_sector);
        }
        else
        {
            const core::error rerr = read_sector_raw(lba, m_arena.sector_buf.data());
            if (rerr != core::error::ok)
            {
                return rerr;
            }
            std::memset(m_arena.sector_buf.data() + off_in_sec, 0, chunk);
        }
        const core::error werr = write_sector_raw(lba, m_arena.sector_buf.data());
        if (werr != core::error::ok)
        {
            return werr;
        }
        pos += chunk;
    }
    return core::error::ok;
}

// ── File operations ───────────────────────────────────────────────────────────

core::result<fs::backend_handle> exfat_volume::open(std::string_view path,
                                                    fs::open_flags flags) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }

    const bool wants_write = fs::has_flag(flags, fs::open_flags::write) ||
                             fs::has_flag(flags, fs::open_flags::create) ||
                             fs::has_flag(flags, fs::open_flags::truncate) ||
                             fs::has_flag(flags, fs::open_flags::append);
    if (wants_write && m_read_only)
    {
        return core::error::read_only;
    }
    if (path == "/")
    {
        return core::error::is_a_directory;
    }

    // Reserve a free handle slot first
    uint32_t slot_id = UINT32_MAX;
    for (uint32_t i = 0U; i < exfat_arena::k_max_open_files; ++i)
    {
        if (!m_arena.files[i].in_use)
        {
            slot_id = i;
            break;
        }
    }
    if (slot_id == UINT32_MAX)
    {
        return core::error::handle_exhausted;
    }

    resolved_dir parent{};
    std::string_view leaf{};
    core::error err = resolve_parent_dir(path, parent, leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    std::array<uint16_t, k_max_name_chars> leaf_u16{};
    std::size_t leaf_len = 0U;
    err = utf8_to_utf16(leaf, leaf_u16, leaf_len);
    if (err != core::error::ok)
    {
        return err;
    }
    err = validate_exfat_name(std::span<const uint16_t>(leaf_u16.data(), leaf_len));
    if (err != core::error::ok)
    {
        return err;
    }

    dir_match match{};
    err = dir_find(parent.dir, std::span<const uint16_t>(leaf_u16.data(), leaf_len), match);

    file_slot fh{};
    fh.in_use = true;
    fh.flags = flags;

    if (err == core::error::ok)
    {
        if (match.info.is_directory())
        {
            return core::error::is_a_directory;
        }
        if (fs::has_flag(flags, fs::open_flags::create) &&
            fs::has_flag(flags, fs::open_flags::exclusive))
        {
            return core::error::already_exists;
        }
        if (wants_write && (match.info.attributes & k_attr_read_only) != 0U)
        {
            return core::error::read_only;
        }

        fh.first_cluster = match.info.first_cluster;
        fh.data_length = match.info.data_length;
        fh.valid_data_length = (match.info.valid_data_length <= match.info.data_length)
                                   ? match.info.valid_data_length
                                   : match.info.data_length;
        fh.no_fat_chain = match.info.no_fat_chain();
        fh.parent_dir = parent.dir;
        fh.entry_slot_idx = match.slot_idx;
        fh.secondary_count = match.info.secondary_count;

        const chain_desc fchain{
            .first_cluster = fh.first_cluster,
            .data_length = fh.data_length,
            .no_fat_chain = fh.no_fat_chain,
            .is_root = false,
        };
        err = chain_count_clusters(fchain, fh.allocated_clusters);
        if (err != core::error::ok)
        {
            return err;
        }

        if (fs::has_flag(flags, fs::open_flags::truncate))
        {
            err = free_clusters(fh.first_cluster, fh.allocated_clusters, fh.no_fat_chain);
            if (err != core::error::ok)
            {
                return err;
            }
            fh.first_cluster = 0U;
            fh.data_length = 0U;
            fh.valid_data_length = 0U;
            fh.allocated_clusters = 0U;
            fh.no_fat_chain = true;
            fh.dirty = true;
            err = flush_file_metadata(fh);
            if (err != core::error::ok)
            {
                return err;
            }
        }
    }
    else if (err == core::error::not_found)
    {
        if (!fs::has_flag(flags, fs::open_flags::create))
        {
            return core::error::not_found;
        }
        file_entry_info new_info{};
        new_info.attributes = k_attr_archive;
        new_info.general_secondary_flags =
            static_cast<uint8_t>(k_sflag_allocation_possible | k_sflag_no_fat_chain);
        new_info.first_cluster = 0U;
        new_info.data_length = 0U;
        new_info.valid_data_length = 0U;

        uint64_t new_slot = 0U;
        uint8_t new_sec_cnt = 0U;
        err = dir_create_entry_set(parent, std::span<const uint16_t>(leaf_u16.data(), leaf_len),
                                   new_info, new_slot, new_sec_cnt);
        if (err != core::error::ok)
        {
            return err;
        }

        fh.first_cluster = 0U;
        fh.data_length = 0U;
        fh.valid_data_length = 0U;
        fh.allocated_clusters = 0U;
        fh.no_fat_chain = true;
        fh.parent_dir = parent.dir;
        fh.entry_slot_idx = new_slot;
        fh.secondary_count = new_sec_cnt;
    }
    else
    {
        return err;
    }

    fh.position = fs::has_flag(flags, fs::open_flags::append) ? fh.data_length : 0U;
    fh.cached_cluster = fh.first_cluster;
    fh.cached_cluster_index = 0U;
    m_arena.files[slot_id] = fh;
    return fs::backend_handle{.id = slot_id};
}

core::error exfat_volume::close(fs::backend_handle h) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (!h.valid() || h.id >= exfat_arena::k_max_open_files || !m_arena.files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    file_slot& fh = m_arena.files[h.id];
    const core::error err = flush_file_metadata(fh);
    fh.in_use = false;
    return err;
}

core::result<std::size_t> exfat_volume::read(fs::backend_handle h,
                                             std::span<uint8_t> out) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (!h.valid() || h.id >= exfat_arena::k_max_open_files || !m_arena.files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    file_slot& fh = m_arena.files[h.id];
    if (!fs::has_flag(fh.flags, fs::open_flags::read))
    {
        return core::error::permission_denied;
    }
    if (out.empty() || fh.position >= fh.data_length)
    {
        return static_cast<std::size_t>(0U);
    }

    const uint64_t avail_total = fh.data_length - fh.position;
    const std::size_t to_read =
        (avail_total < out.size()) ? static_cast<std::size_t>(avail_total) : out.size();

    const chain_desc fchain{
        .first_cluster = fh.first_cluster,
        .data_length = static_cast<uint64_t>(fh.allocated_clusters) * m_bytes_per_cluster,
        .no_fat_chain = fh.no_fat_chain,
        .is_root = false,
    };

    std::size_t total_read = 0U;
    while (total_read < to_read)
    {
        // Bytes in [valid_data_length, data_length) MUST read as zero (exFAT Spec Section 7.6.5)
        if (fh.position >= fh.valid_data_length)
        {
            const std::size_t zero_len = to_read - total_read;
            std::memset(out.data() + total_read, 0, zero_len);
            fh.position += zero_len;
            total_read += zero_len;
            break;
        }

        const uint32_t clus_idx = static_cast<uint32_t>(fh.position / m_bytes_per_cluster);
        const uint32_t off_in_clus = static_cast<uint32_t>(fh.position % m_bytes_per_cluster);
        const uint32_t sec_in_clus = off_in_clus / m_bytes_per_sector;
        const uint32_t off_in_sec = off_in_clus % m_bytes_per_sector;

        uint32_t clus = 0U;
        if (fh.cached_cluster != 0U && fh.cached_cluster_index == clus_idx)
        {
            clus = fh.cached_cluster;
        }
        else if (fh.cached_cluster != 0U && fh.cached_cluster_index + 1U == clus_idx)
        {
            const core::error nerr = chain_next_cluster(fchain, fh.cached_cluster, clus);
            if (nerr != core::error::ok || !is_valid_cluster(clus))
            {
                return (nerr != core::error::ok) ? nerr : core::error::corrupt_metadata;
            }
            fh.cached_cluster = clus;
            fh.cached_cluster_index = clus_idx;
        }
        else
        {
            const core::error cerr = chain_cluster_at(fchain, clus_idx, clus);
            if (cerr != core::error::ok)
            {
                return cerr;
            }
            fh.cached_cluster = clus;
            fh.cached_cluster_index = clus_idx;
        }

        const uint64_t lba = cluster_to_sector(clus) + sec_in_clus;
        const uint64_t valid_rem = fh.valid_data_length - fh.position;
        const std::size_t req_rem = to_read - total_read;
        const std::size_t sec_avail = m_bytes_per_sector - off_in_sec;
        std::size_t chunk = (req_rem < sec_avail) ? req_rem : sec_avail;
        if (valid_rem < chunk)
        {
            chunk = static_cast<std::size_t>(valid_rem);
        }

        const core::error rerr = read_sector_raw(lba, m_arena.sector_buf.data());
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        std::memcpy(out.data() + total_read, m_arena.sector_buf.data() + off_in_sec, chunk);
        fh.position += chunk;
        total_read += chunk;
    }

    return total_read;
}

core::result<std::size_t> exfat_volume::write(fs::backend_handle h,
                                              std::span<const uint8_t> data) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (!h.valid() || h.id >= exfat_arena::k_max_open_files || !m_arena.files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    file_slot& fh = m_arena.files[h.id];
    if (!fs::has_flag(fh.flags, fs::open_flags::write) &&
        !fs::has_flag(fh.flags, fs::open_flags::append))
    {
        return core::error::permission_denied;
    }
    if (data.empty())
    {
        return static_cast<std::size_t>(0U);
    }

    if (fs::has_flag(fh.flags, fs::open_flags::append))
    {
        fh.position = fh.data_length;
    }

    if (UINT64_MAX - fh.position < data.size())
    {
        return core::error::out_of_range;
    }
    const uint64_t end_pos = fh.position + data.size();
    const uint32_t needed_clusters = ceil_div_u64_to_u32(end_pos, m_bytes_per_cluster);

    core::error err = ensure_file_clusters(fh, needed_clusters, true);
    if (err != core::error::ok)
    {
        return err;
    }

    // Zero-fill any hole between valid_data_length and current write position
    if (fh.position > fh.valid_data_length)
    {
        err = zero_fill_file_range(fh, fh.valid_data_length, fh.position);
        if (err != core::error::ok)
        {
            return err;
        }
    }

    const chain_desc fchain{
        .first_cluster = fh.first_cluster,
        .data_length = static_cast<uint64_t>(fh.allocated_clusters) * m_bytes_per_cluster,
        .no_fat_chain = fh.no_fat_chain,
        .is_root = false,
    };

    std::size_t total_written = 0U;
    while (total_written < data.size())
    {
        const uint32_t clus_idx = static_cast<uint32_t>(fh.position / m_bytes_per_cluster);
        const uint32_t off_in_clus = static_cast<uint32_t>(fh.position % m_bytes_per_cluster);
        const uint32_t sec_in_clus = off_in_clus / m_bytes_per_sector;
        const uint32_t off_in_sec = off_in_clus % m_bytes_per_sector;

        uint32_t clus = 0U;
        if (fh.cached_cluster != 0U && fh.cached_cluster_index == clus_idx)
        {
            clus = fh.cached_cluster;
        }
        else if (fh.cached_cluster != 0U && fh.cached_cluster_index + 1U == clus_idx)
        {
            err = chain_next_cluster(fchain, fh.cached_cluster, clus);
            if (err != core::error::ok || !is_valid_cluster(clus))
            {
                return (err != core::error::ok) ? err : core::error::corrupt_metadata;
            }
            fh.cached_cluster = clus;
            fh.cached_cluster_index = clus_idx;
        }
        else
        {
            err = chain_cluster_at(fchain, clus_idx, clus);
            if (err != core::error::ok)
            {
                return err;
            }
            fh.cached_cluster = clus;
            fh.cached_cluster_index = clus_idx;
        }

        const uint64_t lba = cluster_to_sector(clus) + sec_in_clus;
        const std::size_t rem = data.size() - total_written;
        const std::size_t sec_avail = m_bytes_per_sector - off_in_sec;
        const std::size_t chunk = (rem < sec_avail) ? rem : sec_avail;

        if (off_in_sec == 0U && chunk == m_bytes_per_sector)
        {
            err = write_sector_raw(lba, data.data() + total_written);
        }
        else
        {
            err = read_sector_raw(lba, m_arena.sector_buf.data());
            if (err != core::error::ok)
            {
                return err;
            }
            std::memcpy(m_arena.sector_buf.data() + off_in_sec, data.data() + total_written, chunk);
            err = write_sector_raw(lba, m_arena.sector_buf.data());
        }
        if (err != core::error::ok)
        {
            return err;
        }

        fh.position += chunk;
        total_written += chunk;
    }

    if (fh.position > fh.data_length)
    {
        fh.data_length = fh.position;
    }
    if (fh.position > fh.valid_data_length)
    {
        fh.valid_data_length = fh.position;
    }
    fh.dirty = true;
    return total_written;
}

core::result<uint64_t> exfat_volume::seek(fs::backend_handle h,
                                          int64_t offset,
                                          fs::seek_origin origin) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (!h.valid() || h.id >= exfat_arena::k_max_open_files || !m_arena.files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    file_slot& fh = m_arena.files[h.id];

    uint64_t base = 0U;
    switch (origin)
    {
        case fs::seek_origin::set:
            base = 0U;
            break;
        case fs::seek_origin::cur:
            base = fh.position;
            break;
        case fs::seek_origin::end:
            base = fh.data_length;
            break;
        default:
            return core::error::invalid_argument;
    }

    uint64_t target = 0U;
    if (offset < 0)
    {
        // Safely negate int64_t including INT64_MIN
        const uint64_t mag = static_cast<uint64_t>(-(offset + 1)) + 1ULL;
        if (mag > base)
        {
            return core::error::invalid_argument;
        }
        target = base - mag;
    }
    else
    {
        const uint64_t add = static_cast<uint64_t>(offset);
        if (UINT64_MAX - base < add)
        {
            return core::error::out_of_range;
        }
        target = base + add;
    }

    fh.position = target;
    return target;
}

core::result<uint64_t> exfat_volume::tell(fs::backend_handle h) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (!h.valid() || h.id >= exfat_arena::k_max_open_files || !m_arena.files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    return m_arena.files[h.id].position;
}

core::error exfat_volume::truncate(fs::backend_handle h, uint64_t new_size) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (!h.valid() || h.id >= exfat_arena::k_max_open_files || !m_arena.files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    file_slot& fh = m_arena.files[h.id];
    if (!fs::has_flag(fh.flags, fs::open_flags::write))
    {
        return core::error::permission_denied;
    }

    const uint32_t needed_clusters = ceil_div_u64_to_u32(new_size, m_bytes_per_cluster);

    if (new_size < fh.data_length)
    {
        // Shrinking file
        if (needed_clusters == 0U)
        {
            const core::error err =
                free_clusters(fh.first_cluster, fh.allocated_clusters, fh.no_fat_chain);
            if (err != core::error::ok)
            {
                return err;
            }
            fh.first_cluster = 0U;
            fh.allocated_clusters = 0U;
            fh.no_fat_chain = true;
            fh.cached_cluster = 0U;
            fh.cached_cluster_index = 0U;
        }
        else if (needed_clusters < fh.allocated_clusters)
        {
            if (fh.no_fat_chain)
            {
                for (uint32_t i = needed_clusters; i < fh.allocated_clusters; ++i)
                {
                    const core::error err = bitmap_set(fh.first_cluster + i, false);
                    if (err != core::error::ok)
                    {
                        return err;
                    }
                }
            }
            else
            {
                const chain_desc fchain{
                    .first_cluster = fh.first_cluster,
                    .data_length = fh.data_length,
                    .no_fat_chain = false,
                    .is_root = false,
                };
                uint32_t last_keep = 0U;
                core::error err = chain_cluster_at(fchain, needed_clusters - 1U, last_keep);
                if (err != core::error::ok)
                {
                    return err;
                }
                uint32_t first_free = 0U;
                err = fat_read(last_keep, first_free);
                if (err != core::error::ok)
                {
                    return err;
                }
                err = fat_write(last_keep, k_fat_entry_eoc);
                if (err != core::error::ok)
                {
                    return err;
                }
                if (is_valid_cluster(first_free))
                {
                    err = free_clusters(first_free, 0U, false);
                    if (err != core::error::ok)
                    {
                        return err;
                    }
                }
            }
            fh.allocated_clusters = needed_clusters;
            fh.cached_cluster = fh.first_cluster;
            fh.cached_cluster_index = 0U;
        }
        fh.data_length = new_size;
        if (fh.valid_data_length > new_size)
        {
            fh.valid_data_length = new_size;
        }
    }
    else if (new_size > fh.data_length)
    {
        // Growing file: allocate clusters; valid_data_length stays unchanged so reads in
        // [valid_data_length, data_length) return zeroes per exFAT Spec Section 7.6.5.
        const core::error err = ensure_file_clusters(fh, needed_clusters, true);
        if (err != core::error::ok)
        {
            return err;
        }
        fh.data_length = new_size;
    }

    fh.dirty = true;
    return flush_file_metadata(fh);
}

core::error exfat_volume::preallocate(fs::backend_handle h, uint64_t new_size) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (!h.valid() || h.id >= exfat_arena::k_max_open_files || !m_arena.files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    file_slot& fh = m_arena.files[h.id];
    if (!fs::has_flag(fh.flags, fs::open_flags::write))
    {
        return core::error::permission_denied;
    }

    const uint32_t target_clusters = ceil_div_u64_to_u32(new_size, m_bytes_per_cluster);
    if (target_clusters <= fh.allocated_clusters)
    {
        return core::error::ok;
    }

    // Materialize FAT chain (allow_no_fat_chain = false) so preallocated clusters beyond
    // DataLength are tracked safely in the FAT without altering logical DataLength.
    const core::error err = ensure_file_clusters(fh, target_clusters, false);
    if (err != core::error::ok)
    {
        return err;
    }
    return flush_file_metadata(fh);
}

core::error exfat_volume::sync_file(fs::backend_handle h) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (!h.valid() || h.id >= exfat_arena::k_max_open_files || !m_arena.files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    core::error err = flush_file_metadata(m_arena.files[h.id]);
    if (err != core::error::ok)
    {
        return err;
    }
    return sync_volume();
}

core::error exfat_volume::sync_volume() noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    for (auto& fh : m_arena.files)
    {
        if (fh.in_use && fh.dirty)
        {
            const core::error ferr = flush_file_metadata(fh);
            if (ferr != core::error::ok)
            {
                return ferr;
            }
        }
    }
    core::error err = bitmap_flush();
    if (err != core::error::ok)
    {
        return err;
    }
    err = fat_flush();
    if (err != core::error::ok)
    {
        return err;
    }
    return m_dev.sync();
}

// ── Directory & namespace operations ──────────────────────────────────────────

core::error exfat_volume::mkdir(std::string_view path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (path == "/")
    {
        return core::error::already_exists;
    }

    resolved_dir parent{};
    std::string_view leaf{};
    core::error err = resolve_parent_dir(path, parent, leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    std::array<uint16_t, k_max_name_chars> leaf_u16{};
    std::size_t leaf_len = 0U;
    err = utf8_to_utf16(leaf, leaf_u16, leaf_len);
    if (err != core::error::ok)
    {
        return err;
    }
    err = validate_exfat_name(std::span<const uint16_t>(leaf_u16.data(), leaf_len));
    if (err != core::error::ok)
    {
        return err;
    }

    dir_match existing{};
    err = dir_find(parent.dir, std::span<const uint16_t>(leaf_u16.data(), leaf_len), existing);
    if (err == core::error::ok)
    {
        return core::error::already_exists;
    }
    if (err != core::error::not_found)
    {
        return err;
    }

    uint32_t new_clus = 0U;
    err = alloc_cluster(m_next_alloc_cluster, new_clus);
    if (err != core::error::ok)
    {
        return err;
    }
    err = zero_cluster(new_clus);
    if (err != core::error::ok)
    {
        return err;
    }

    file_entry_info info{};
    info.attributes = k_attr_directory;
    info.general_secondary_flags =
        static_cast<uint8_t>(k_sflag_allocation_possible | k_sflag_no_fat_chain);
    info.first_cluster = new_clus;
    info.data_length = m_bytes_per_cluster;
    info.valid_data_length = m_bytes_per_cluster;

    uint64_t slot_idx = 0U;
    uint8_t sec_cnt = 0U;
    err = dir_create_entry_set(parent, std::span<const uint16_t>(leaf_u16.data(), leaf_len),
                               info, slot_idx, sec_cnt);
    if (err != core::error::ok)
    {
        (void)bitmap_set(new_clus, false);
        return err;
    }
    return core::error::ok;
}

core::error exfat_volume::rmdir(std::string_view path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (path == "/")
    {
        return core::error::busy;
    }

    resolved_dir parent{};
    std::string_view leaf{};
    core::error err = resolve_parent_dir(path, parent, leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    std::array<uint16_t, k_max_name_chars> leaf_u16{};
    std::size_t leaf_len = 0U;
    err = utf8_to_utf16(leaf, leaf_u16, leaf_len);
    if (err != core::error::ok)
    {
        return err;
    }
    err = validate_exfat_name(std::span<const uint16_t>(leaf_u16.data(), leaf_len));
    if (err != core::error::ok)
    {
        return err;
    }

    dir_match match{};
    err = dir_find(parent.dir, std::span<const uint16_t>(leaf_u16.data(), leaf_len), match);
    if (err != core::error::ok)
    {
        return err;
    }
    if (!match.info.is_directory())
    {
        return core::error::not_a_directory;
    }

    const chain_desc target_dir{
        .first_cluster = match.info.first_cluster,
        .data_length = match.info.data_length,
        .no_fat_chain = match.info.no_fat_chain(),
        .is_root = false,
    };
    bool empty = false;
    err = dir_is_empty(target_dir, empty);
    if (err != core::error::ok)
    {
        return err;
    }
    if (!empty)
    {
        return core::error::directory_not_empty;
    }

    const uint32_t clus_count = ceil_div_u64_to_u32(match.info.data_length, m_bytes_per_cluster);
    err = free_clusters(match.info.first_cluster, clus_count, match.info.no_fat_chain());
    if (err != core::error::ok)
    {
        return err;
    }
    return dir_delete_entry_set(parent.dir, match.slot_idx, match.info.secondary_count);
}

core::error exfat_volume::unlink(std::string_view path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (path == "/")
    {
        return core::error::is_a_directory;
    }

    resolved_dir parent{};
    std::string_view leaf{};
    core::error err = resolve_parent_dir(path, parent, leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    std::array<uint16_t, k_max_name_chars> leaf_u16{};
    std::size_t leaf_len = 0U;
    err = utf8_to_utf16(leaf, leaf_u16, leaf_len);
    if (err != core::error::ok)
    {
        return err;
    }
    err = validate_exfat_name(std::span<const uint16_t>(leaf_u16.data(), leaf_len));
    if (err != core::error::ok)
    {
        return err;
    }

    dir_match match{};
    err = dir_find(parent.dir, std::span<const uint16_t>(leaf_u16.data(), leaf_len), match);
    if (err != core::error::ok)
    {
        return err;
    }
    if (match.info.is_directory())
    {
        return core::error::is_a_directory;
    }
    if (is_file_open(parent.dir, match.slot_idx))
    {
        return core::error::busy;
    }

    const uint32_t clus_count = ceil_div_u64_to_u32(match.info.data_length, m_bytes_per_cluster);
    err = free_clusters(match.info.first_cluster, clus_count, match.info.no_fat_chain());
    if (err != core::error::ok)
    {
        return err;
    }
    return dir_delete_entry_set(parent.dir, match.slot_idx, match.info.secondary_count);
}

core::error exfat_volume::rename(std::string_view old_path, std::string_view new_path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (old_path == "/" || new_path == "/")
    {
        return core::error::invalid_argument;
    }

    resolved_dir old_parent{};
    std::string_view old_leaf{};
    core::error err = resolve_parent_dir(old_path, old_parent, old_leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    resolved_dir new_parent{};
    std::string_view new_leaf{};
    err = resolve_parent_dir(new_path, new_parent, new_leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    std::array<uint16_t, k_max_name_chars> old_u16{};
    std::size_t old_len = 0U;
    err = utf8_to_utf16(old_leaf, old_u16, old_len);
    if (err != core::error::ok)
    {
        return err;
    }
    err = validate_exfat_name(std::span<const uint16_t>(old_u16.data(), old_len));
    if (err != core::error::ok)
    {
        return err;
    }

    std::array<uint16_t, k_max_name_chars> new_u16{};
    std::size_t new_len = 0U;
    err = utf8_to_utf16(new_leaf, new_u16, new_len);
    if (err != core::error::ok)
    {
        return err;
    }
    err = validate_exfat_name(std::span<const uint16_t>(new_u16.data(), new_len));
    if (err != core::error::ok)
    {
        return err;
    }

    dir_match src{};
    err = dir_find(old_parent.dir, std::span<const uint16_t>(old_u16.data(), old_len), src);
    if (err != core::error::ok)
    {
        return err;
    }
    if (is_file_open(old_parent.dir, src.slot_idx))
    {
        return core::error::busy;
    }

    // Prevent moving a directory into itself or any of its own descendants
    if (src.info.is_directory())
    {
        if (new_parent.dir.first_cluster == src.info.first_cluster)
        {
            return core::error::invalid_argument;
        }
        // Walk new_path's parent components from root to verify src is not an ancestor
        std::string_view np = new_path;
        while (np.size() > 1U && np.back() == '/')
        {
            np.remove_suffix(1U);
        }
        const std::size_t last_slash = np.rfind('/');
        if (last_slash != std::string_view::npos && last_slash > 0U)
        {
            std::string_view prefix = np.substr(0U, last_slash);
            while (prefix.size() > 1U)
            {
                resolved_dir anc{};
                if (resolve_directory(prefix, anc) == core::error::ok &&
                    anc.dir.first_cluster == src.info.first_cluster)
                {
                    return core::error::invalid_argument;
                }
                const std::size_t s = prefix.rfind('/');
                if (s == std::string_view::npos || s == 0U)
                {
                    break;
                }
                prefix = prefix.substr(0U, s);
            }
        }
    }

    const bool same_parent = (old_parent.dir.first_cluster == new_parent.dir.first_cluster);
    if (same_parent &&
        names_equal_ci(std::span<const uint16_t>(old_u16.data(), old_len),
                       std::span<const uint16_t>(new_u16.data(), new_len)))
    {
        // Same directory & case-insensitively equal: exact match is no-op; case-only rename updates spelling in place
        bool exact = (old_len == new_len);
        for (std::size_t i = 0U; exact && i < old_len; ++i)
        {
            if (src.utf16_name[i] != new_u16[i])
            {
                exact = false;
            }
        }
        if (exact)
        {
            return core::error::ok;
        }
    }
    else
    {
        // Reject if destination already exists
        dir_match dst_exist{};
        err = dir_find(new_parent.dir, std::span<const uint16_t>(new_u16.data(), new_len), dst_exist);
        if (err == core::error::ok)
        {
            return core::error::already_exists;
        }
        if (err != core::error::not_found)
        {
            return err;
        }
    }

    // Create destination entry set first, then delete source entry set
    uint64_t new_slot = 0U;
    uint8_t new_sec_cnt = 0U;
    err = dir_create_entry_set(new_parent, std::span<const uint16_t>(new_u16.data(), new_len),
                               src.info, new_slot, new_sec_cnt);
    if (err != core::error::ok)
    {
        return err;
    }

    // If same_parent and dir_create_entry_set grew new_parent, sync old_parent's updated metadata
    if (same_parent)
    {
        old_parent.dir = new_parent.dir;
    }
    return dir_delete_entry_set(old_parent.dir, src.slot_idx, src.info.secondary_count);
}

// ── Directory iteration ───────────────────────────────────────────────────────

core::result<fs::backend_handle> exfat_volume::opendir(std::string_view path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }

    uint32_t slot_id = UINT32_MAX;
    for (uint32_t i = 0U; i < exfat_arena::k_max_open_dirs; ++i)
    {
        if (!m_arena.dirs[i].in_use)
        {
            slot_id = i;
            break;
        }
    }
    if (slot_id == UINT32_MAX)
    {
        return core::error::handle_exhausted;
    }

    resolved_dir rdir{};
    const core::error err = resolve_directory(path, rdir);
    if (err != core::error::ok)
    {
        return err;
    }

    m_arena.dirs[slot_id] = dir_slot{
        .in_use = true,
        .dir = rdir.dir,
        .next_slot_idx = 0U,
    };
    return fs::backend_handle{.id = slot_id};
}

core::result<bool> exfat_volume::readdir(fs::backend_handle dir_h, fs::dir_entry& out) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (!dir_h.valid() || dir_h.id >= exfat_arena::k_max_open_dirs ||
        !m_arena.dirs[dir_h.id].in_use)
    {
        return core::error::invalid_argument;
    }

    dir_slot& dh = m_arena.dirs[dir_h.id];
    uint8_t raw[k_dir_entry_size]{};

    while (true)
    {
        const core::error rerr = dir_read_slot(dh.dir, dh.next_slot_idx, raw);
        if (rerr == core::error::out_of_range)
        {
            return false;
        }
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        if (raw[0] == k_entry_end)
        {
            return false;
        }
        if (raw[0] == k_entry_file)
        {
            file_entry_info info{};
            std::array<uint16_t, k_max_name_chars> name_u16{};
            uint64_t consumed = 0U;
            const core::error serr =
                dir_read_entry_set(dh.dir, dh.next_slot_idx, info, name_u16, consumed);
            if (serr != core::error::ok)
            {
                return serr;
            }
            dh.next_slot_idx += consumed;

            const core::error uerr = utf16_to_utf8(
                std::span<const uint16_t>(name_u16.data(), info.name_length), out.name);
            if (uerr != core::error::ok)
            {
                return uerr;
            }
            out.type = info.is_directory() ? fs::file_type::directory : fs::file_type::regular;
            out.size = info.is_directory() ? 0U : info.data_length;
            return true;
        }
        ++dh.next_slot_idx;
    }
}

core::error exfat_volume::closedir(fs::backend_handle dir_h) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (!dir_h.valid() || dir_h.id >= exfat_arena::k_max_open_dirs ||
        !m_arena.dirs[dir_h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    m_arena.dirs[dir_h.id].in_use = false;
    return core::error::ok;
}

} // namespace atlas::exfat
