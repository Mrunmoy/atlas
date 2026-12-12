// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/fat/fat_volume.hpp"

#include "atlas/core/byte_order.hpp"

#include <cstring>

namespace atlas::fat
{

namespace
{

// FATGEN103 BPB offsets
constexpr uint32_t k_bpb_bytes_per_sec = 11U;
constexpr uint32_t k_bpb_sec_per_clus = 13U;
constexpr uint32_t k_bpb_resvd_sec_cnt = 14U;
constexpr uint32_t k_bpb_num_fats = 16U;
constexpr uint32_t k_bpb_root_ent_cnt = 17U;
constexpr uint32_t k_bpb_tot_sec16 = 19U;
constexpr uint32_t k_bpb_fat_sz16 = 22U;
constexpr uint32_t k_bpb_tot_sec32 = 32U;
constexpr uint32_t k_bpb_fat_sz32 = 36U;
constexpr uint32_t k_bpb_root_clus32 = 44U;
constexpr uint32_t k_bpb_sig510 = 510U;

// FAT directory entry offsets (32 bytes)
constexpr uint32_t k_dir_entry_size = 32U;
constexpr uint32_t k_dir_attr = 11U;
constexpr uint32_t k_dir_fst_clus_hi = 20U;
constexpr uint32_t k_dir_fst_clus_lo = 26U;
constexpr uint32_t k_dir_file_size = 28U;

constexpr uint8_t k_attr_read_only = 0x01U;
constexpr uint8_t k_attr_volume_id = 0x08U;
constexpr uint8_t k_attr_directory = 0x10U;
constexpr uint8_t k_attr_archive = 0x20U;
constexpr uint8_t k_attr_lfn = 0x0FU;

constexpr uint32_t k_fat16_eoc_min = 0xFFF8U;
constexpr uint32_t k_fat32_eoc_min = 0x0FFFFFF8U;
constexpr uint32_t k_fat32_mask = 0x0FFFFFFFU;
constexpr uint32_t k_fat16_eoc = 0xFFFFU;
constexpr uint32_t k_fat32_eoc = 0x0FFFFFFFU;

constexpr uint8_t k_dir_free = 0xE5U;
constexpr uint8_t k_dir_end = 0x00U;

[[nodiscard]] bool is_power_of_two(uint32_t v) noexcept
{
    return v != 0U && (v & (v - 1U)) == 0U;
}

[[nodiscard]] bool is_legal_fat83_char(char c) noexcept
{
    const auto uc = static_cast<unsigned char>(c);
    if (uc < 0x20U || uc >= 0x80U)
    {
        return false;
    }
    switch (c)
    {
        case '"':
        case '*':
        case '+':
        case ',':
        case '/':
        case ':':
        case ';':
        case '<':
        case '=':
        case '>':
        case '?':
        case '[':
        case '\\':
        case ']':
        case '|':
        case '.':
        case ' ': return false;
        default: return true;
    }
}

[[nodiscard]] char to_upper_ascii(char c) noexcept
{
    return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
}

[[nodiscard]] bool to_fat_83_name(std::string_view name, uint8_t out[11]) noexcept
{
    if (name.empty() || name == "." || name == "..")
    {
        return false;
    }
    std::memset(out, ' ', 11U);

    const std::size_t dot = name.find('.');
    std::string_view base = (dot == std::string_view::npos) ? name : name.substr(0U, dot);
    std::string_view ext =
        (dot == std::string_view::npos) ? std::string_view{} : name.substr(dot + 1U);

    if (base.empty() || base.size() > 8U || ext.size() > 3U)
    {
        return false;
    }
    if (ext.find('.') != std::string_view::npos)
    {
        return false;
    }

    for (std::size_t i = 0; i < base.size(); ++i)
    {
        if (!is_legal_fat83_char(base[i]))
        {
            return false;
        }
        out[i] = static_cast<uint8_t>(to_upper_ascii(base[i]));
    }
    for (std::size_t i = 0; i < ext.size(); ++i)
    {
        if (!is_legal_fat83_char(ext[i]))
        {
            return false;
        }
        out[8U + i] = static_cast<uint8_t>(to_upper_ascii(ext[i]));
    }
    return true;
}

void from_fat_83_name(const uint8_t raw[11], core::fixed_string<fs::k_max_name_len>& out) noexcept
{
    out.clear();
    std::size_t base_end = 8U;
    while (base_end > 0U && raw[base_end - 1U] == ' ')
    {
        --base_end;
    }
    std::size_t ext_end = 3U;
    while (ext_end > 0U && raw[8U + ext_end - 1U] == ' ')
    {
        --ext_end;
    }
    for (std::size_t i = 0; i < base_end; ++i)
    {
        (void)out.push_back(static_cast<char>(raw[i]));
    }
    if (ext_end > 0U)
    {
        (void)out.push_back('.');
        for (std::size_t i = 0; i < ext_end; ++i)
        {
            (void)out.push_back(static_cast<char>(raw[8U + i]));
        }
    }
}

[[nodiscard]] uint8_t lfn_checksum(const uint8_t short_name[11]) noexcept
{
    uint8_t sum = 0U;
    for (std::size_t i = 0; i < 11U; ++i)
    {
        sum = static_cast<uint8_t>((((sum & 1U) != 0U) ? 0x80U : 0U) + (sum >> 1U) + short_name[i]);
    }
    return sum;
}

[[nodiscard]] bool equals_ignore_ascii_case(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        if (to_upper_ascii(a[i]) != to_upper_ascii(b[i]))
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_valid_vfat_name(std::string_view name) noexcept
{
    if (name.empty() || name.size() > fs::k_max_name_len || name == "." || name == "..")
    {
        return false;
    }
    // Trailing dots or spaces are illegal in VFAT filenames
    if (name.back() == '.' || name.back() == ' ')
    {
        return false;
    }
    for (char c : name)
    {
        const auto uc = static_cast<unsigned char>(c);
        if (uc < 0x20U || uc >= 0x80U)
        {
            return false;
        }
        switch (c)
        {
            case '/':
            case '\\':
            case ':':
            case '*':
            case '?':
            case '"':
            case '<':
            case '>':
            case '|': return false;
            default: break;
        }
    }
    return true;
}

[[nodiscard]] bool is_pure_upper_83(std::string_view name, uint8_t out[11]) noexcept
{
    if (!to_fat_83_name(name, out))
    {
        return false;
    }
    // If any lowercase letter is present, use LFN to preserve case
    for (char c : name)
    {
        if (c >= 'a' && c <= 'z')
        {
            return false;
        }
    }
    return true;
}

constexpr uint8_t k_lfn_char_offsets[13] = {1U,  3U,  5U,  7U,  9U,  14U, 16U,
                                            18U, 20U, 22U, 24U, 28U, 30U};

void build_lfn_entry(uint8_t out_entry[32], uint8_t ord, bool is_last, uint8_t checksum,
                     std::string_view name, std::size_t start_char) noexcept
{
    std::memset(out_entry, 0, 32U);
    out_entry[0] = static_cast<uint8_t>(ord | (is_last ? 0x40U : 0x00U));
    out_entry[k_dir_attr] = k_attr_lfn;
    out_entry[12] = 0U; // LDIR_Type
    out_entry[13] = checksum;
    out_entry[26] = 0U; // LDIR_FstClusLO
    out_entry[27] = 0U;

    for (std::size_t j = 0; j < 13U; ++j)
    {
        const std::size_t idx = start_char + j;
        uint16_t ch = 0xFFFFU;
        if (idx < name.size())
        {
            ch = static_cast<uint16_t>(static_cast<unsigned char>(name[idx]));
        }
        else if (idx == name.size())
        {
            ch = 0x0000U;
        }
        const uint8_t off = k_lfn_char_offsets[j];
        out_entry[off] = static_cast<uint8_t>(ch & 0xFFU);
        out_entry[off + 1U] = static_cast<uint8_t>((ch >> 8U) & 0xFFU);
    }
}

[[nodiscard]] uint32_t entry_start_cluster(const uint8_t* entry, bool is_fat32) noexcept
{
    const uint16_t lo = core::read_le16_unchecked(entry + k_dir_fst_clus_lo);
    const uint16_t hi = is_fat32 ? core::read_le16_unchecked(entry + k_dir_fst_clus_hi) : 0U;
    return (static_cast<uint32_t>(hi) << 16U) | static_cast<uint32_t>(lo);
}

void set_entry_cluster(uint8_t* entry, uint32_t cluster) noexcept
{
    entry[k_dir_fst_clus_lo] = static_cast<uint8_t>(cluster & 0xFFU);
    entry[k_dir_fst_clus_lo + 1U] = static_cast<uint8_t>((cluster >> 8U) & 0xFFU);
    entry[k_dir_fst_clus_hi] = static_cast<uint8_t>((cluster >> 16U) & 0xFFU);
    entry[k_dir_fst_clus_hi + 1U] = static_cast<uint8_t>((cluster >> 24U) & 0xFFU);
}

void set_entry_size(uint8_t* entry, uint32_t size) noexcept
{
    entry[k_dir_file_size] = static_cast<uint8_t>(size & 0xFFU);
    entry[k_dir_file_size + 1U] = static_cast<uint8_t>((size >> 8U) & 0xFFU);
    entry[k_dir_file_size + 2U] = static_cast<uint8_t>((size >> 16U) & 0xFFU);
    entry[k_dir_file_size + 3U] = static_cast<uint8_t>((size >> 24U) & 0xFFU);
}

} // namespace

fat_volume::fat_volume(block::block_device& dev) noexcept
    : m_dev(dev)
{
}

fat_volume::~fat_volume() noexcept
{
    if (m_fs.mounted)
    {
        const core::error err = unmount();
        (void)err;
    }
}

fs::backend_capabilities fat_volume::capabilities() const noexcept
{
    return fs::backend_capabilities{
        .fs_name = (m_fs.type == fat_type::fat16) ? "fat16" : "fat32",
        .concurrency = fs::concurrency_mode::volume_serialized,
        .durability = fs::durability_model::non_journaled,
        .max_file_size = 0xFFFFFFFFULL,
        .max_name_len = fs::k_max_name_len,
        .supports_rename = true,
        .supports_truncate = true,
        .supports_case_sensitive = false,
    };
}

bool fat_volume::is_valid_cluster(uint32_t cluster) const noexcept
{
    return cluster >= 2U && cluster < m_fs.data_clusters + 2U;
}

uint32_t fat_volume::cluster_to_sector(uint32_t cluster) const noexcept
{
    return m_fs.data_start_sector + ((cluster - 2U) * static_cast<uint32_t>(m_fs.sec_per_clus));
}

bool fat_volume::is_eoc(uint32_t value) const noexcept
{
    return (m_fs.type == fat_type::fat16) ? (value >= k_fat16_eoc_min) : (value >= k_fat32_eoc_min);
}

bool fat_volume::is_free_cluster(uint32_t value) const noexcept
{
    return (m_fs.type == fat_type::fat16) ? (value == 0U) : ((value & k_fat32_mask) == 0U);
}

uint32_t fat_volume::read_fat_entry_at(const uint8_t* sec_buf, uint32_t idx_in_sec) const noexcept
{
    if (m_fs.type == fat_type::fat16)
    {
        return static_cast<uint32_t>(core::read_le16_unchecked(sec_buf + (idx_in_sec * 2U)));
    }
    return core::read_le32_unchecked(sec_buf + (idx_in_sec * 4U)) & k_fat32_mask;
}

void fat_volume::write_fat_entry_at(uint8_t* sec_buf, uint32_t idx_in_sec,
                                    uint32_t value) const noexcept
{
    if (m_fs.type == fat_type::fat16)
    {
        const uint32_t off = idx_in_sec * 2U;
        sec_buf[off] = static_cast<uint8_t>(value & 0xFFU);
        sec_buf[off + 1U] = static_cast<uint8_t>((value >> 8U) & 0xFFU);
    }
    else
    {
        // Preserve upper 4 reserved bits of FAT32 entry (FATGEN103 §4)
        const uint32_t off = idx_in_sec * 4U;
        const uint32_t existing = core::read_le32_unchecked(sec_buf + off);
        const uint32_t merged = (existing & 0xF0000000U) | (value & k_fat32_mask);
        sec_buf[off] = static_cast<uint8_t>(merged & 0xFFU);
        sec_buf[off + 1U] = static_cast<uint8_t>((merged >> 8U) & 0xFFU);
        sec_buf[off + 2U] = static_cast<uint8_t>((merged >> 16U) & 0xFFU);
        sec_buf[off + 3U] = static_cast<uint8_t>((merged >> 24U) & 0xFFU);
    }
}

core::error fat_volume::read_sector(uint32_t sector, uint8_t* buf) noexcept
{
    return m_dev.read_sectors(sector, 1U, std::span<uint8_t>(buf, k_sector_size));
}

core::error fat_volume::write_sector(uint32_t sector, const uint8_t* buf) noexcept
{
    return m_dev.write_sectors(sector, 1U, std::span<const uint8_t>(buf, k_sector_size));
}

uint8_t* fat_volume::fat_slot_ptr(std::size_t idx) noexcept
{
    return m_fat_cache_data.data() + (idx * k_sector_size);
}

const uint8_t* fat_volume::fat_slot_ptr(std::size_t idx) const noexcept
{
    return m_fat_cache_data.data() + (idx * k_sector_size);
}

std::size_t fat_volume::find_fat_cache_slot(uint32_t sec_offset) const noexcept
{
    for (std::size_t i = 0U; i < k_fat_cache_slots; ++i)
    {
        if (m_fat_cache_meta[i].valid && m_fat_cache_meta[i].sec_offset == sec_offset)
        {
            return i;
        }
    }
    return k_fat_cache_slots;
}

core::error fat_volume::invalidate_fsinfo_free_count() noexcept
{
    if (m_fs.type == fat_type::fat32 && !m_fs.read_only && !m_fs.fsinfo_free_unknown &&
        m_fs.fsinfo_sector > 0U && m_fs.fsinfo_sector < m_fs.resvd_sec_cnt)
    {
        const core::error rerr = read_sector(m_fs.fsinfo_sector, m_sector_buf.data());
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        if (core::read_le32_unchecked(m_sector_buf.data()) == 0x41615252U &&
            core::read_le32_unchecked(m_sector_buf.data() + 484U) == 0x61417272U)
        {
            (void)core::store_le32(m_sector_buf, 488U, 0xFFFFFFFFU);
            const core::error werr = write_sector(m_fs.fsinfo_sector, m_sector_buf.data());
            if (werr != core::error::ok)
            {
                return werr;
            }
        }
        m_fs.fsinfo_free_unknown = true;
    }
    return core::error::ok;
}

core::error fat_volume::flush_fat_slot(std::size_t idx) noexcept
{
    if (!m_fat_cache_meta[idx].valid || !m_fat_cache_meta[idx].dirty)
    {
        return core::error::ok;
    }
    const core::error ierr = invalidate_fsinfo_free_count();
    if (ierr != core::error::ok)
    {
        return ierr;
    }
    const uint8_t* buf = fat_slot_ptr(idx);
    const uint32_t sec_off = m_fat_cache_meta[idx].sec_offset;
    for (uint8_t f = 0U; f < m_fs.num_fats; ++f)
    {
        const uint32_t fat_sec =
            m_fs.fat_start_sector + (static_cast<uint32_t>(f) * m_fs.fat_size) + sec_off;
        const core::error werr = write_sector(fat_sec, buf);
        if (werr != core::error::ok)
        {
            return werr;
        }
    }
    m_fat_cache_meta[idx].dirty = false;
    return core::error::ok;
}

core::error fat_volume::fat_cache_get(uint32_t sec_offset, std::size_t& out_idx) noexcept
{
    if (sec_offset >= m_fs.fat_size)
    {
        return core::error::corrupt_metadata;
    }

    auto next_seq = [&]() noexcept -> uint32_t
    {
        if (m_fs.fat_cache_seq >= 0xF0000000U)
        {
            for (std::size_t i = 0U; i < k_fat_cache_slots; ++i)
            {
                if (m_fat_cache_meta[i].valid)
                {
                    m_fat_cache_meta[i].last_use = 1U;
                }
            }
            m_fs.fat_cache_seq = 1U;
        }
        return ++m_fs.fat_cache_seq;
    };

    const std::size_t hit = find_fat_cache_slot(sec_offset);
    if (hit < k_fat_cache_slots)
    {
        m_fat_cache_meta[hit].last_use = next_seq();
        out_idx = hit;
        return core::error::ok;
    }

    std::size_t victim = k_fat_cache_slots;
    for (std::size_t i = 0U; i < k_fat_cache_slots; ++i)
    {
        if (!m_fat_cache_meta[i].valid)
        {
            victim = i;
            break;
        }
    }
    if (victim == k_fat_cache_slots)
    {
        victim = 0U;
        for (std::size_t i = 1U; i < k_fat_cache_slots; ++i)
        {
            if (m_fat_cache_meta[i].last_use < m_fat_cache_meta[victim].last_use)
            {
                victim = i;
            }
        }
        if (m_fat_cache_meta[victim].dirty)
        {
            const core::error ferr = flush_fat_slot(victim);
            if (ferr != core::error::ok)
            {
                return ferr;
            }
        }
    }

    const core::error rerr = read_sector(m_fs.fat_start_sector + sec_offset, fat_slot_ptr(victim));
    if (rerr != core::error::ok)
    {
        m_fat_cache_meta[victim].valid = false;
        m_fat_cache_meta[victim].dirty = false;
        return rerr;
    }

    m_fat_cache_meta[victim].sec_offset = sec_offset;
    m_fat_cache_meta[victim].valid = true;
    m_fat_cache_meta[victim].dirty = false;
    m_fat_cache_meta[victim].last_use = next_seq();
    out_idx = victim;
    return core::error::ok;
}

core::error fat_volume::flush_fat_cache() noexcept
{
    auto swap_fat_slots = [&](std::size_t a, std::size_t b) noexcept
    {
        if (a == b)
        {
            return;
        }
        const fat_cache_meta tmp_meta = m_fat_cache_meta[a];
        m_fat_cache_meta[a] = m_fat_cache_meta[b];
        m_fat_cache_meta[b] = tmp_meta;

        uint8_t* pa = fat_slot_ptr(a);
        uint8_t* pb = fat_slot_ptr(b);
        std::memcpy(m_sector_buf.data(), pa, k_sector_size);
        std::memcpy(pa, pb, k_sector_size);
        std::memcpy(pb, m_sector_buf.data(), k_sector_size);
    };

    // Partition dirty slots to [0 .. dirty_cnt)
    std::size_t dirty_cnt = 0U;
    for (std::size_t i = 0U; i < k_fat_cache_slots; ++i)
    {
        if (m_fat_cache_meta[i].valid && m_fat_cache_meta[i].dirty)
        {
            swap_fat_slots(i, dirty_cnt);
            ++dirty_cnt;
        }
    }
    if (dirty_cnt == 0U)
    {
        return core::error::ok;
    }

    const core::error ierr = invalidate_fsinfo_free_count();
    if (ierr != core::error::ok)
    {
        return ierr;
    }

    // Sort dirty slots by ascending sec_offset so contiguous FAT sectors coalesce into one write
    for (std::size_t i = 0U; i < dirty_cnt; ++i)
    {
        std::size_t min_idx = i;
        for (std::size_t j = i + 1U; j < dirty_cnt; ++j)
        {
            if (m_fat_cache_meta[j].sec_offset < m_fat_cache_meta[min_idx].sec_offset)
            {
                min_idx = j;
            }
        }
        swap_fat_slots(i, min_idx);
    }

    std::size_t idx = 0U;
    while (idx < dirty_cnt)
    {
        std::size_t end = idx + 1U;
        while (end < dirty_cnt &&
               m_fat_cache_meta[end].sec_offset == m_fat_cache_meta[end - 1U].sec_offset + 1U)
        {
            if (m_fs.max_transfer_sectors > 0U &&
                static_cast<uint32_t>(end - idx) >= m_fs.max_transfer_sectors)
            {
                break;
            }
            ++end;
        }
        const uint32_t run_len = static_cast<uint32_t>(end - idx);
        const uint32_t base_off = m_fat_cache_meta[idx].sec_offset;
        const std::span<const uint8_t> payload(fat_slot_ptr(idx),
                                               static_cast<std::size_t>(run_len) * k_sector_size);

        for (uint8_t f = 0U; f < m_fs.num_fats; ++f)
        {
            const uint32_t fat_sec =
                m_fs.fat_start_sector + (static_cast<uint32_t>(f) * m_fs.fat_size) + base_off;
            const core::error werr = m_dev.write_sectors(fat_sec, run_len, payload);
            if (werr != core::error::ok)
            {
                return werr;
            }
        }
        for (std::size_t k = idx; k < end; ++k)
        {
            m_fat_cache_meta[k].dirty = false;
        }
        idx = end;
    }
    return core::error::ok;
}

bool fat_volume::has_dirty_fat_cache() const noexcept
{
    for (std::size_t i = 0U; i < k_fat_cache_slots; ++i)
    {
        if (m_fat_cache_meta[i].valid && m_fat_cache_meta[i].dirty)
        {
            return true;
        }
    }
    return false;
}

uint8_t* fat_volume::data_slot_ptr(std::size_t idx) noexcept
{
    return m_data_cache_data.data() + (idx * k_sector_size);
}

std::size_t fat_volume::find_data_cache_slot(uint32_t lba) const noexcept
{
    for (std::size_t i = 0U; i < k_data_cache_slots; ++i)
    {
        if (m_data_cache_meta[i].valid && m_data_cache_meta[i].lba == lba)
        {
            return i;
        }
    }
    return k_data_cache_slots;
}

core::error fat_volume::flush_data_slot(std::size_t idx) noexcept
{
    if (!m_data_cache_meta[idx].valid || !m_data_cache_meta[idx].dirty)
    {
        return core::error::ok;
    }
    const core::error werr = write_sector(m_data_cache_meta[idx].lba, data_slot_ptr(idx));
    if (werr != core::error::ok)
    {
        return werr;
    }
    m_data_cache_meta[idx].dirty = false;
    return core::error::ok;
}

core::error fat_volume::flush_data_cache() noexcept
{
    if constexpr (k_data_cache_slots == 2U)
    {
        if (m_data_cache_meta[0].valid && m_data_cache_meta[0].dirty &&
            m_data_cache_meta[1].valid && m_data_cache_meta[1].dirty &&
            (m_fs.max_transfer_sectors == 0U || m_fs.max_transfer_sectors >= 2U))
        {
            const uint32_t lba0 = m_data_cache_meta[0].lba;
            const uint32_t lba1 = m_data_cache_meta[1].lba;
            if (lba0 + 1U == lba1 || lba1 + 1U == lba0)
            {
                if (lba1 < lba0)
                {
                    const data_cache_meta tmp = m_data_cache_meta[0];
                    m_data_cache_meta[0] = m_data_cache_meta[1];
                    m_data_cache_meta[1] = tmp;

                    std::memcpy(m_sector_buf.data(), data_slot_ptr(0U), k_sector_size);
                    std::memcpy(data_slot_ptr(0U), data_slot_ptr(1U), k_sector_size);
                    std::memcpy(data_slot_ptr(1U), m_sector_buf.data(), k_sector_size);
                }
                const core::error werr = m_dev.write_sectors(
                    m_data_cache_meta[0].lba, 2U,
                    std::span<const uint8_t>(m_data_cache_data.data(), 2U * k_sector_size));
                if (werr != core::error::ok)
                {
                    return werr;
                }
                m_data_cache_meta[0].dirty = false;
                m_data_cache_meta[1].dirty = false;
                return core::error::ok;
            }
        }
    }
    for (std::size_t i = 0U; i < k_data_cache_slots; ++i)
    {
        const core::error ferr = flush_data_slot(i);
        if (ferr != core::error::ok)
        {
            return ferr;
        }
    }
    return core::error::ok;
}

core::error fat_volume::flush_data_cache_range(uint32_t lba_start, uint32_t count) noexcept
{
    const uint64_t lba_end = static_cast<uint64_t>(lba_start) + count;
    for (std::size_t i = 0U; i < k_data_cache_slots; ++i)
    {
        if (m_data_cache_meta[i].valid && m_data_cache_meta[i].dirty &&
            m_data_cache_meta[i].lba >= lba_start &&
            static_cast<uint64_t>(m_data_cache_meta[i].lba) < lba_end)
        {
            const core::error ferr = flush_data_slot(i);
            if (ferr != core::error::ok)
            {
                return ferr;
            }
        }
    }
    return core::error::ok;
}

void fat_volume::invalidate_data_cache_range(uint32_t lba_start, uint32_t count) noexcept
{
    const uint64_t lba_end = static_cast<uint64_t>(lba_start) + count;
    for (std::size_t i = 0U; i < k_data_cache_slots; ++i)
    {
        if (m_data_cache_meta[i].valid && m_data_cache_meta[i].lba >= lba_start &&
            static_cast<uint64_t>(m_data_cache_meta[i].lba) < lba_end)
        {
            m_data_cache_meta[i].valid = false;
            m_data_cache_meta[i].dirty = false;
        }
    }
}

core::error fat_volume::data_cache_get_for_read(uint32_t lba, std::size_t& out_idx) noexcept
{
    auto next_seq = [&]() noexcept -> uint32_t
    {
        if (m_fs.data_cache_seq >= 0xF0000000U)
        {
            for (std::size_t i = 0U; i < k_data_cache_slots; ++i)
            {
                if (m_data_cache_meta[i].valid)
                {
                    m_data_cache_meta[i].last_use = 1U;
                }
            }
            m_fs.data_cache_seq = 1U;
        }
        return ++m_fs.data_cache_seq;
    };

    const std::size_t hit = find_data_cache_slot(lba);
    if (hit < k_data_cache_slots)
    {
        m_data_cache_meta[hit].last_use = next_seq();
        out_idx = hit;
        return core::error::ok;
    }

    std::size_t victim = k_data_cache_slots;
    for (std::size_t i = 0U; i < k_data_cache_slots; ++i)
    {
        if (!m_data_cache_meta[i].valid)
        {
            victim = i;
            break;
        }
    }
    if (victim == k_data_cache_slots)
    {
        victim = 0U;
        for (std::size_t i = 1U; i < k_data_cache_slots; ++i)
        {
            if (m_data_cache_meta[i].last_use < m_data_cache_meta[victim].last_use)
            {
                victim = i;
            }
        }
        if (m_data_cache_meta[victim].dirty)
        {
            const core::error ferr = flush_data_slot(victim);
            if (ferr != core::error::ok)
            {
                return ferr;
            }
        }
    }

    const core::error rerr = read_sector(lba, data_slot_ptr(victim));
    if (rerr != core::error::ok)
    {
        m_data_cache_meta[victim].valid = false;
        m_data_cache_meta[victim].dirty = false;
        return rerr;
    }
    m_data_cache_meta[victim].lba = lba;
    m_data_cache_meta[victim].valid = true;
    m_data_cache_meta[victim].dirty = false;
    m_data_cache_meta[victim].last_use = next_seq();
    out_idx = victim;
    return core::error::ok;
}

core::error fat_volume::data_cache_get_for_write(uint32_t lba, bool need_read,
                                                 std::size_t& out_idx) noexcept
{
    auto next_seq = [&]() noexcept -> uint32_t
    {
        if (m_fs.data_cache_seq >= 0xF0000000U)
        {
            for (std::size_t i = 0U; i < k_data_cache_slots; ++i)
            {
                if (m_data_cache_meta[i].valid)
                {
                    m_data_cache_meta[i].last_use = 1U;
                }
            }
            m_fs.data_cache_seq = 1U;
        }
        return ++m_fs.data_cache_seq;
    };

    const std::size_t hit = find_data_cache_slot(lba);
    if (hit < k_data_cache_slots)
    {
        m_data_cache_meta[hit].dirty = true;
        m_data_cache_meta[hit].last_use = next_seq();
        out_idx = hit;
        return core::error::ok;
    }

    std::size_t victim = k_data_cache_slots;
    for (std::size_t i = 0U; i < k_data_cache_slots; ++i)
    {
        if (!m_data_cache_meta[i].valid)
        {
            victim = i;
            break;
        }
    }
    if (victim == k_data_cache_slots)
    {
        victim = 0U;
        for (std::size_t i = 1U; i < k_data_cache_slots; ++i)
        {
            if (m_data_cache_meta[i].last_use < m_data_cache_meta[victim].last_use)
            {
                victim = i;
            }
        }
        if (m_data_cache_meta[victim].dirty)
        {
            const core::error ferr = flush_data_slot(victim);
            if (ferr != core::error::ok)
            {
                return ferr;
            }
        }
    }

    if (need_read)
    {
        const core::error rerr = read_sector(lba, data_slot_ptr(victim));
        if (rerr != core::error::ok)
        {
            m_data_cache_meta[victim].valid = false;
            m_data_cache_meta[victim].dirty = false;
            return rerr;
        }
    }
    else
    {
        std::memset(data_slot_ptr(victim), 0, k_sector_size);
    }

    m_data_cache_meta[victim].lba = lba;
    m_data_cache_meta[victim].valid = true;
    m_data_cache_meta[victim].dirty = true;
    m_data_cache_meta[victim].last_use = next_seq();
    out_idx = victim;
    return core::error::ok;
}

bool fat_volume::has_dirty_data_cache() const noexcept
{
    for (std::size_t i = 0U; i < k_data_cache_slots; ++i)
    {
        if (m_data_cache_meta[i].valid && m_data_cache_meta[i].dirty)
        {
            return true;
        }
    }
    return false;
}

void fat_volume::invalidate_caches() noexcept
{
    for (auto& m : m_fat_cache_meta)
    {
        m = fat_cache_meta{};
    }
    for (auto& m : m_data_cache_meta)
    {
        m = data_cache_meta{};
    }
}

core::error fat_volume::fat_read(uint32_t cluster, uint32_t& value) noexcept
{
    if (!is_valid_cluster(cluster))
    {
        return core::error::corrupt_metadata;
    }
    const uint32_t entry_size = (m_fs.type == fat_type::fat16) ? 2U : 4U;
    const uint32_t entries_per_sec = k_sector_size / entry_size;
    const uint32_t sec_off = cluster / entries_per_sec;
    const uint32_t idx_in_sec = cluster % entries_per_sec;

    std::size_t slot = 0U;
    const core::error err = fat_cache_get(sec_off, slot);
    if (err != core::error::ok)
    {
        return err;
    }
    value = read_fat_entry_at(fat_slot_ptr(slot), idx_in_sec);
    return core::error::ok;
}

core::error fat_volume::fat_write(uint32_t cluster, uint32_t value) noexcept
{
    if (!is_valid_cluster(cluster))
    {
        return core::error::corrupt_metadata;
    }
    const uint32_t entry_size = (m_fs.type == fat_type::fat16) ? 2U : 4U;
    const uint32_t entries_per_sec = k_sector_size / entry_size;
    const uint32_t sec_off = cluster / entries_per_sec;
    const uint32_t idx_in_sec = cluster % entries_per_sec;

    std::size_t slot = 0U;
    const core::error err = fat_cache_get(sec_off, slot);
    if (err != core::error::ok)
    {
        return err;
    }
    write_fat_entry_at(fat_slot_ptr(slot), idx_in_sec, value);
    m_fat_cache_meta[slot].dirty = true;
    return core::error::ok;
}

core::error fat_volume::alloc_cluster(uint32_t& out_cluster) noexcept
{
    const uint32_t entry_size = (m_fs.type == fat_type::fat16) ? 2U : 4U;
    const uint32_t entries_per_sec = k_sector_size / entry_size;
    const uint32_t max_cluster = m_fs.data_clusters + 2U;
    const uint32_t start = is_valid_cluster(m_fs.next_free_cluster) ? m_fs.next_free_cluster : 2U;

    auto scan_range = [&](uint32_t begin_c, uint32_t end_c) -> core::error
    {
        for (uint32_t c = begin_c; c < end_c;)
        {
            const uint32_t sec_idx = c / entries_per_sec;
            std::size_t slot = 0U;
            const core::error gerr = fat_cache_get(sec_idx, slot);
            if (gerr != core::error::ok)
            {
                return gerr;
            }
            uint8_t* sec_data = fat_slot_ptr(slot);
            const uint32_t start_in_sec = c % entries_per_sec;
            for (uint32_t i = start_in_sec; i < entries_per_sec && c < end_c; ++i, ++c)
            {
                if (read_fat_entry_at(sec_data, i) == 0U)
                {
                    const uint32_t eoc = (m_fs.type == fat_type::fat16) ? k_fat16_eoc : k_fat32_eoc;
                    write_fat_entry_at(sec_data, i, eoc);
                    m_fat_cache_meta[slot].dirty = true;
                    m_fs.next_free_cluster = (c + 1U < max_cluster) ? (c + 1U) : 2U;
                    if (m_fs.free_count_valid && m_fs.free_cluster_count > 0U)
                    {
                        --m_fs.free_cluster_count;
                    }
                    out_cluster = c;
                    return core::error::ok;
                }
            }
        }
        return core::error::no_space;
    };

    const core::error r1 = scan_range(start, max_cluster);
    if (r1 != core::error::no_space)
    {
        return r1;
    }
    if (start > 2U)
    {
        return scan_range(2U, start);
    }
    return core::error::no_space;
}

core::error fat_volume::free_chain(uint32_t cluster) noexcept
{
    const uint32_t entry_size = (m_fs.type == fat_type::fat16) ? 2U : 4U;
    const uint32_t entries_per_sec = k_sector_size / entry_size;
    uint32_t cur = cluster;
    uint32_t steps = 0U;
    uint32_t cached_sec_idx = UINT32_MAX;
    std::size_t slot = 0U;

    while (is_valid_cluster(cur))
    {
        if (++steps > m_fs.data_clusters)
        {
            return core::error::corrupt_metadata;
        }
        const uint32_t sec_idx = cur / entries_per_sec;
        const uint32_t idx_in_sec = cur % entries_per_sec;
        if (sec_idx != cached_sec_idx)
        {
            const core::error gerr = fat_cache_get(sec_idx, slot);
            if (gerr != core::error::ok)
            {
                return gerr;
            }
            cached_sec_idx = sec_idx;
        }
        uint8_t* sec_data = fat_slot_ptr(slot);
        const uint32_t next = read_fat_entry_at(sec_data, idx_in_sec);
        write_fat_entry_at(sec_data, idx_in_sec, 0U);
        m_fat_cache_meta[slot].dirty = true;

        invalidate_data_cache_range(cluster_to_sector(cur),
                                    static_cast<uint32_t>(m_fs.sec_per_clus));
        if (!is_valid_cluster(m_fs.next_free_cluster) || cur < m_fs.next_free_cluster)
        {
            m_fs.next_free_cluster = cur;
        }
        if (m_fs.free_count_valid && !is_free_cluster(next) &&
            m_fs.free_cluster_count < m_fs.data_clusters)
        {
            ++m_fs.free_cluster_count;
        }
        if (is_eoc(next) || is_free_cluster(next))
        {
            break;
        }
        cur = next;
    }
    return core::error::ok;
}

core::error fat_volume::find_in_dir(uint32_t cluster, const uint8_t* fat_name, uint32_t& out_sector,
                                    uint32_t& out_offset, uint8_t* out_entry) noexcept
{
    auto scan_sector = [&](uint32_t sec, bool& end_reached) -> core::error
    {
        const core::error err = read_sector(sec, m_sector_buf.data());
        if (err != core::error::ok)
        {
            return err;
        }
        for (uint32_t off = 0U; off < k_sector_size; off += k_dir_entry_size)
        {
            const uint8_t* e = m_sector_buf.data() + off;
            if (e[0] == k_dir_end)
            {
                end_reached = true;
                return core::error::not_found;
            }
            if (e[0] == k_dir_free || e[k_dir_attr] == k_attr_lfn ||
                (e[k_dir_attr] & k_attr_volume_id) != 0U)
            {
                continue;
            }
            if (std::memcmp(e, fat_name, 11U) == 0)
            {
                out_sector = sec;
                out_offset = off;
                if (out_entry != nullptr)
                {
                    std::memcpy(out_entry, e, k_dir_entry_size);
                }
                return core::error::ok;
            }
        }
        return core::error::not_found;
    };

    bool end_reached = false;
    if (cluster == 0U && m_fs.type == fat_type::fat16)
    {
        for (uint32_t s = 0U; s < m_fs.root_dir_sectors; ++s)
        {
            const core::error err = scan_sector(m_fs.root_dir_start_sector + s, end_reached);
            if (err != core::error::not_found || end_reached)
            {
                return err;
            }
        }
        return core::error::not_found;
    }

    uint32_t cur = (cluster == 0U) ? m_fs.root_cluster : cluster;
    uint32_t steps = 0U;
    while (is_valid_cluster(cur))
    {
        if (++steps > m_fs.data_clusters)
        {
            return core::error::corrupt_metadata;
        }
        const uint32_t base_sec = cluster_to_sector(cur);
        for (uint32_t s = 0U; s < m_fs.sec_per_clus; ++s)
        {
            const core::error err = scan_sector(base_sec + s, end_reached);
            if (err != core::error::not_found || end_reached)
            {
                return err;
            }
        }
        uint32_t next = 0U;
        const core::error rerr = fat_read(cur, next);
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        if (is_eoc(next))
        {
            break;
        }
        cur = next;
    }
    return core::error::not_found;
}

namespace
{

void feed_lfn_entry(const uint8_t* e, uint32_t sec, uint32_t off, bool& active,
                    uint8_t& expected_ord, uint8_t& checksum, uint8_t& slot_count,
                    std::array<char, fs::k_max_name_len + 1U>& buf, std::size_t& max_len,
                    std::array<uint32_t, 20U>* slot_secs,
                    std::array<uint32_t, 20U>* slot_offs) noexcept
{
    const uint8_t raw_ord = e[0];
    const uint8_t ord = static_cast<uint8_t>(raw_ord & 0x1FU);
    const bool is_last = (raw_ord & 0x40U) != 0U;
    if (ord == 0U || ord > 20U || e[12] != 0U)
    {
        active = false;
        slot_count = 0U;
        return;
    }
    if (is_last)
    {
        active = true;
        expected_ord = ord;
        checksum = e[13];
        slot_count = 0U;
        buf.fill('\0');
        max_len = 0U;
    }
    else if (!active || ord != expected_ord || e[13] != checksum)
    {
        active = false;
        slot_count = 0U;
        return;
    }

    if (slot_secs != nullptr && slot_offs != nullptr && slot_count < 20U)
    {
        (*slot_secs)[slot_count] = sec;
        (*slot_offs)[slot_count] = off;
    }
    ++slot_count;

    const std::size_t base = static_cast<std::size_t>(ord - 1U) * 13U;
    for (std::size_t j = 0; j < 13U; ++j)
    {
        const uint8_t coff = k_lfn_char_offsets[j];
        const uint16_t u16 = core::read_le16_unchecked(e + coff);
        if (u16 == 0x0000U || u16 == 0xFFFFU)
        {
            if (is_last && base + j < max_len)
            {
                max_len = base + j;
            }
            break;
        }
        const std::size_t pos = base + j;
        if (pos < fs::k_max_name_len)
        {
            buf[pos] = (u16 < 0x80U) ? static_cast<char>(u16) : '?';
            if (pos + 1U > max_len)
            {
                max_len = pos + 1U;
            }
        }
        else
        {
            // Name exceeds Atlas k_max_name_len
            active = false;
            slot_count = 0U;
            return;
        }
    }
    --expected_ord;
}

} // namespace

core::error fat_volume::find_in_dir_name(uint32_t cluster, std::string_view name,
                                         dir_match& out) noexcept
{
    if (!is_valid_vfat_name(name))
    {
        return core::error::invalid_argument;
    }

    lfn_state lfn{};
    std::array<uint32_t, 20U> slot_secs{};
    std::array<uint32_t, 20U> slot_offs{};
    core::fixed_string<fs::k_max_name_len> short_str;

    auto scan_sector = [&](uint32_t sec, bool& end_reached) -> core::error
    {
        const core::error err = read_sector(sec, m_sector_buf.data());
        if (err != core::error::ok)
        {
            return err;
        }
        for (uint32_t off = 0U; off < k_sector_size; off += k_dir_entry_size)
        {
            const uint8_t* e = m_sector_buf.data() + off;
            if (e[0] == k_dir_end)
            {
                end_reached = true;
                return core::error::not_found;
            }
            if (e[0] == k_dir_free)
            {
                lfn.active = false;
                lfn.slot_count = 0U;
                continue;
            }
            if (e[k_dir_attr] == k_attr_lfn)
            {
                feed_lfn_entry(e, sec, off, lfn.active, lfn.expected_ord, lfn.checksum,
                               lfn.slot_count, lfn.buf, lfn.max_len, &slot_secs, &slot_offs);
                continue;
            }
            if ((e[k_dir_attr] & k_attr_volume_id) != 0U)
            {
                lfn.active = false;
                lfn.slot_count = 0U;
                continue;
            }

            const bool lfn_valid =
                lfn.active && lfn.expected_ord == 0U && lfn_checksum(e) == lfn.checksum;
            bool matched = false;
            if (lfn_valid)
            {
                std::size_t actual_len = 0U;
                while (actual_len < lfn.max_len && lfn.buf[actual_len] != '\0')
                {
                    ++actual_len;
                }
                if (equals_ignore_ascii_case(std::string_view(lfn.buf.data(), actual_len), name))
                {
                    matched = true;
                }
            }
            if (!matched)
            {
                from_fat_83_name(e, short_str);
                if (equals_ignore_ascii_case(short_str.view(), name))
                {
                    matched = true;
                }
            }

            if (matched)
            {
                out.sector = sec;
                out.offset = off;
                std::memcpy(out.entry, e, k_dir_entry_size);
                out.lfn_count = lfn_valid ? lfn.slot_count : 0U;
                for (uint8_t i = 0U; i < out.lfn_count; ++i)
                {
                    out.lfn_slots[i] = dir_slot_loc{.sector = slot_secs[i], .offset = slot_offs[i]};
                }
                return core::error::ok;
            }

            lfn.active = false;
            lfn.slot_count = 0U;
        }
        return core::error::not_found;
    };

    bool end_reached = false;
    if (cluster == 0U && m_fs.type == fat_type::fat16)
    {
        for (uint32_t s = 0U; s < m_fs.root_dir_sectors; ++s)
        {
            const core::error err = scan_sector(m_fs.root_dir_start_sector + s, end_reached);
            if (err != core::error::not_found || end_reached)
            {
                return err;
            }
        }
        return core::error::not_found;
    }

    uint32_t cur = (cluster == 0U) ? m_fs.root_cluster : cluster;
    uint32_t steps = 0U;
    while (is_valid_cluster(cur))
    {
        if (++steps > m_fs.data_clusters)
        {
            return core::error::corrupt_metadata;
        }
        const uint32_t base_sec = cluster_to_sector(cur);
        for (uint32_t s = 0U; s < m_fs.sec_per_clus; ++s)
        {
            const core::error err = scan_sector(base_sec + s, end_reached);
            if (err != core::error::not_found || end_reached)
            {
                return err;
            }
        }
        uint32_t next = 0U;
        const core::error rerr = fat_read(cur, next);
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        if (is_eoc(next))
        {
            break;
        }
        cur = next;
    }
    return core::error::not_found;
}

core::error fat_volume::find_free_slots(uint32_t cluster, uint32_t count,
                                        std::span<dir_slot_loc> out_slots) noexcept
{
    if (count == 0U || out_slots.size() < count)
    {
        return core::error::invalid_argument;
    }
    uint32_t run = 0U;

    auto scan_sector = [&](uint32_t sec) -> core::error
    {
        const core::error err = read_sector(sec, m_sector_buf.data());
        if (err != core::error::ok)
        {
            return err;
        }
        for (uint32_t off = 0U; off < k_sector_size; off += k_dir_entry_size)
        {
            const uint8_t first = m_sector_buf[off];
            if (first == k_dir_end || first == k_dir_free)
            {
                out_slots[run] = dir_slot_loc{.sector = sec, .offset = off};
                ++run;
                if (run == count)
                {
                    return core::error::ok;
                }
            }
            else
            {
                run = 0U;
            }
        }
        return core::error::not_found;
    };

    if (cluster == 0U && m_fs.type == fat_type::fat16)
    {
        for (uint32_t s = 0U; s < m_fs.root_dir_sectors; ++s)
        {
            const core::error err = scan_sector(m_fs.root_dir_start_sector + s);
            if (err != core::error::not_found)
            {
                return err;
            }
        }
        return core::error::no_space;
    }

    uint32_t cur = (cluster == 0U) ? m_fs.root_cluster : cluster;
    uint32_t prev = 0U;
    uint32_t steps = 0U;
    while (is_valid_cluster(cur))
    {
        if (++steps > m_fs.data_clusters)
        {
            return core::error::corrupt_metadata;
        }
        const uint32_t base_sec = cluster_to_sector(cur);
        for (uint32_t s = 0U; s < m_fs.sec_per_clus; ++s)
        {
            const core::error err = scan_sector(base_sec + s);
            if (err != core::error::not_found)
            {
                return err;
            }
        }
        prev = cur;
        uint32_t next = 0U;
        const core::error rerr = fat_read(cur, next);
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        if (is_eoc(next))
        {
            break;
        }
        cur = next;
    }

    // Grow directory cluster chain until we have `count` contiguous free slots
    while (run < count)
    {
        uint32_t new_clus = 0U;
        const core::error aerr = alloc_cluster(new_clus);
        if (aerr != core::error::ok)
        {
            return aerr;
        }
        std::memset(m_sector_buf.data(), 0, k_sector_size);
        const uint32_t new_base = cluster_to_sector(new_clus);
        for (uint32_t s = 0U; s < m_fs.sec_per_clus; ++s)
        {
            const core::error werr = write_sector(new_base + s, m_sector_buf.data());
            if (werr != core::error::ok)
            {
                (void)free_chain(new_clus);
                return werr;
            }
        }
        const core::error lerr = fat_write(prev, new_clus);
        if (lerr != core::error::ok)
        {
            (void)free_chain(new_clus);
            return lerr;
        }
        prev = new_clus;

        for (uint32_t s = 0U; s < m_fs.sec_per_clus && run < count; ++s)
        {
            for (uint32_t off = 0U; off < k_sector_size && run < count; off += k_dir_entry_size)
            {
                out_slots[run] = dir_slot_loc{.sector = new_base + s, .offset = off};
                ++run;
            }
        }
    }
    return core::error::ok;
}

core::error fat_volume::generate_short_alias(uint32_t cluster, std::string_view name,
                                             uint8_t out_short[11]) noexcept
{
    // Strip leading dots/spaces, extract sanitized base and last extension
    const std::size_t last_dot = name.rfind('.');
    std::string_view base_src =
        (last_dot == std::string_view::npos || last_dot == 0U) ? name : name.substr(0U, last_dot);
    std::string_view ext_src = (last_dot == std::string_view::npos || last_dot == 0U)
                                   ? std::string_view{}
                                   : name.substr(last_dot + 1U);

    char base_clean[8]{};
    std::size_t base_len = 0U;
    for (char c : base_src)
    {
        if (base_len >= 6U)
        {
            break;
        }
        if (c == ' ' || c == '.')
        {
            continue;
        }
        const char up = to_upper_ascii(c);
        base_clean[base_len++] = is_legal_fat83_char(up) ? up : '_';
    }
    if (base_len == 0U)
    {
        base_clean[0] = 'F';
        base_len = 1U;
    }

    char ext_clean[3]{};
    std::size_t ext_len = 0U;
    for (char c : ext_src)
    {
        if (ext_len >= 3U)
        {
            break;
        }
        if (c == ' ' || c == '.')
        {
            continue;
        }
        const char up = to_upper_ascii(c);
        ext_clean[ext_len++] = is_legal_fat83_char(up) ? up : '_';
    }

    for (uint32_t num = 1U; num <= 9999U; ++num)
    {
        char num_buf[8]{};
        std::size_t nlen = 0U;
        uint32_t v = num;
        while (v > 0U)
        {
            num_buf[nlen++] = static_cast<char>('0' + (v % 10U));
            v /= 10U;
        }
        const std::size_t max_prefix = 8U - (1U + nlen);
        const std::size_t prefix_len = (base_len < max_prefix) ? base_len : max_prefix;

        std::memset(out_short, ' ', 11U);
        for (std::size_t i = 0; i < prefix_len; ++i)
        {
            out_short[i] = static_cast<uint8_t>(base_clean[i]);
        }
        out_short[prefix_len] = static_cast<uint8_t>('~');
        for (std::size_t i = 0; i < nlen; ++i)
        {
            out_short[prefix_len + 1U + i] = static_cast<uint8_t>(num_buf[nlen - 1U - i]);
        }
        for (std::size_t i = 0; i < ext_len; ++i)
        {
            out_short[8U + i] = static_cast<uint8_t>(ext_clean[i]);
        }

        uint32_t ds = 0U;
        uint32_t doff = 0U;
        const core::error ferr = find_in_dir(cluster, out_short, ds, doff, nullptr);
        if (ferr == core::error::not_found)
        {
            return core::error::ok;
        }
        if (ferr != core::error::ok)
        {
            return ferr;
        }
    }
    return core::error::no_space;
}

core::error fat_volume::create_dir_entry(uint32_t cluster, std::string_view name, uint8_t attr,
                                         uint32_t first_cluster, uint32_t file_size,
                                         uint32_t& out_sector, uint32_t& out_offset,
                                         uint8_t* out_short_entry, dir_match* out_match) noexcept
{
    if (!is_valid_vfat_name(name))
    {
        return core::error::invalid_argument;
    }

    uint8_t short_name[11]{};
    uint32_t lfn_count = 0U;
    if (!is_pure_upper_83(name, short_name))
    {
        const core::error aerr = generate_short_alias(cluster, name, short_name);
        if (aerr != core::error::ok)
        {
            return aerr;
        }
        lfn_count = static_cast<uint32_t>((name.size() + 12U) / 13U);
    }

    std::array<dir_slot_loc, 21U> slots{};
    const core::error serr = find_free_slots(cluster, lfn_count + 1U,
                                             std::span<dir_slot_loc>(slots.data(), lfn_count + 1U));
    if (serr != core::error::ok)
    {
        return serr;
    }

    uint8_t short_entry[32]{};
    std::memcpy(short_entry, short_name, 11U);
    short_entry[k_dir_attr] = attr;
    // Valid FAT dates: 1980-01-01 (day=1, month=1, year=0 -> 0x0021)
    short_entry[16] = 0x21U;
    short_entry[18] = 0x21U;
    short_entry[24] = 0x21U;
    set_entry_cluster(short_entry, first_cluster);
    set_entry_size(short_entry, file_size);

    const uint8_t cksum = lfn_checksum(short_name);
    const uint32_t total_slots = lfn_count + 1U;
    auto rollback_written = [&](uint32_t written_count) noexcept
    {
        if (written_count == 0U)
        {
            return;
        }
        dir_match partial{};
        partial.lfn_count = static_cast<uint8_t>(written_count - 1U);
        for (uint8_t p = 0U; p < partial.lfn_count; ++p)
        {
            partial.lfn_slots[p] = slots[p];
        }
        partial.sector = slots[written_count - 1U].sector;
        partial.offset = slots[written_count - 1U].offset;
        (void)delete_dir_match(partial);
    };

    uint32_t i = 0U;
    while (i < total_slots)
    {
        const uint32_t sec = slots[i].sector;
        const core::error rerr = read_sector(sec, m_sector_buf.data());
        if (rerr != core::error::ok)
        {
            rollback_written(i);
            return rerr;
        }
        uint32_t j = i;
        while (j < total_slots && slots[j].sector == sec)
        {
            if (slots[j].offset + k_dir_entry_size > k_sector_size)
            {
                rollback_written(i);
                return core::error::invalid_argument;
            }
            if (j < lfn_count)
            {
                const uint8_t ord = static_cast<uint8_t>(lfn_count - j);
                const bool is_last = (j == 0U);
                build_lfn_entry(m_sector_buf.data() + slots[j].offset, ord, is_last, cksum, name,
                                static_cast<std::size_t>(ord - 1U) * 13U);
            }
            else
            {
                std::memcpy(m_sector_buf.data() + slots[j].offset, short_entry, k_dir_entry_size);
            }
            ++j;
        }
        const core::error werr = write_sector(sec, m_sector_buf.data());
        if (werr != core::error::ok)
        {
            rollback_written(i);
            return werr;
        }
        i = j;
    }

    out_sector = slots[lfn_count].sector;
    out_offset = slots[lfn_count].offset;
    if (out_short_entry != nullptr)
    {
        std::memcpy(out_short_entry, short_entry, 32U);
    }
    if (out_match != nullptr)
    {
        out_match->sector = out_sector;
        out_match->offset = out_offset;
        std::memcpy(out_match->entry, short_entry, k_dir_entry_size);
        out_match->lfn_count = static_cast<uint8_t>(lfn_count);
        for (uint32_t k = 0U; k < lfn_count; ++k)
        {
            out_match->lfn_slots[k] = slots[k];
        }
    }
    return core::error::ok;
}

core::error fat_volume::delete_dir_match(const dir_match& match) noexcept
{
    const uint32_t total = static_cast<uint32_t>(match.lfn_count) + 1U;
    auto slot_at = [&](uint32_t idx) noexcept -> dir_slot_loc
    {
        if (idx < match.lfn_count)
        {
            return match.lfn_slots[idx];
        }
        return dir_slot_loc{.sector = match.sector, .offset = match.offset};
    };

    uint32_t i = 0U;
    while (i < total)
    {
        const uint32_t sec = slot_at(i).sector;
        const core::error rerr = read_sector(sec, m_sector_buf.data());
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        uint32_t j = i;
        while (j < total && slot_at(j).sector == sec)
        {
            m_sector_buf[slot_at(j).offset] = k_dir_free;
            ++j;
        }
        const core::error werr = write_sector(sec, m_sector_buf.data());
        if (werr != core::error::ok)
        {
            return werr;
        }
        i = j;
    }
    return core::error::ok;
}

core::error fat_volume::find_free_entry(uint32_t cluster, uint32_t& out_sector,
                                        uint32_t& out_offset) noexcept
{
    auto scan_sector = [&](uint32_t sec) -> core::error
    {
        const core::error err = read_sector(sec, m_sector_buf.data());
        if (err != core::error::ok)
        {
            return err;
        }
        for (uint32_t off = 0U; off < k_sector_size; off += k_dir_entry_size)
        {
            const uint8_t first = m_sector_buf[off];
            if (first == k_dir_end || first == k_dir_free)
            {
                out_sector = sec;
                out_offset = off;
                return core::error::ok;
            }
        }
        return core::error::not_found;
    };

    if (cluster == 0U && m_fs.type == fat_type::fat16)
    {
        for (uint32_t s = 0U; s < m_fs.root_dir_sectors; ++s)
        {
            const core::error err = scan_sector(m_fs.root_dir_start_sector + s);
            if (err != core::error::not_found)
            {
                return err;
            }
        }
        return core::error::no_space;
    }

    uint32_t cur = (cluster == 0U) ? m_fs.root_cluster : cluster;
    uint32_t prev = 0U;
    uint32_t steps = 0U;
    while (is_valid_cluster(cur))
    {
        if (++steps > m_fs.data_clusters)
        {
            return core::error::corrupt_metadata;
        }
        const uint32_t base_sec = cluster_to_sector(cur);
        for (uint32_t s = 0U; s < m_fs.sec_per_clus; ++s)
        {
            const core::error err = scan_sector(base_sec + s);
            if (err != core::error::not_found)
            {
                return err;
            }
        }
        prev = cur;
        uint32_t next = 0U;
        const core::error rerr = fat_read(cur, next);
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        if (is_eoc(next))
        {
            break;
        }
        cur = next;
    }

    // Grow directory by allocating a zeroed cluster
    uint32_t new_clus = 0U;
    const core::error aerr = alloc_cluster(new_clus);
    if (aerr != core::error::ok)
    {
        return aerr;
    }
    m_sector_buf.fill(0U);
    const uint32_t base_sec = cluster_to_sector(new_clus);
    for (uint32_t s = 0U; s < m_fs.sec_per_clus; ++s)
    {
        const core::error werr = write_sector(base_sec + s, m_sector_buf.data());
        if (werr != core::error::ok)
        {
            (void)free_chain(new_clus);
            return werr;
        }
    }
    const core::error lerr = fat_write(prev, new_clus);
    if (lerr != core::error::ok)
    {
        (void)free_chain(new_clus);
        return lerr;
    }
    out_sector = base_sec;
    out_offset = 0U;
    return core::error::ok;
}

core::error fat_volume::write_dir_entry(uint32_t sector, uint32_t offset,
                                        const uint8_t* entry) noexcept
{
    if (offset + k_dir_entry_size > k_sector_size)
    {
        return core::error::invalid_argument;
    }
    const core::error rerr = read_sector(sector, m_sector_buf.data());
    if (rerr != core::error::ok)
    {
        return rerr;
    }
    std::memcpy(m_sector_buf.data() + offset, entry, k_dir_entry_size);
    return write_sector(sector, m_sector_buf.data());
}

core::error fat_volume::resolve_path(std::string_view path, uint32_t& parent_cluster,
                                     std::string_view& leaf_name) noexcept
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
        parent_cluster = (m_fs.type == fat_type::fat32) ? m_fs.root_cluster : 0U;
        leaf_name = {};
        return core::error::ok;
    }

    uint32_t cur_dir = (m_fs.type == fat_type::fat32) ? m_fs.root_cluster : 0U;
    std::size_t pos = 1U;
    while (true)
    {
        const std::size_t slash = path.find('/', pos);
        if (slash == std::string_view::npos)
        {
            parent_cluster = cur_dir;
            leaf_name = path.substr(pos);
            return leaf_name.empty() ? core::error::invalid_argument : core::error::ok;
        }
        const std::string_view comp = path.substr(pos, slash - pos);
        dir_match match{};
        const core::error ferr = find_in_dir_name(cur_dir, comp, match);
        if (ferr != core::error::ok)
        {
            return ferr;
        }
        if ((match.entry[k_dir_attr] & k_attr_directory) == 0U)
        {
            return core::error::not_a_directory;
        }
        cur_dir = entry_start_cluster(match.entry, m_fs.type == fat_type::fat32);
        pos = slash + 1U;
    }
}

core::error fat_volume::update_dir_entry_size(file_handle& fh) noexcept
{
    if (fh.start_cluster == fh.persisted_start_cluster && fh.size == fh.persisted_size)
    {
        return core::error::ok;
    }
    const core::error rerr = read_sector(fh.dir_sector, m_sector_buf.data());
    if (rerr != core::error::ok)
    {
        return rerr;
    }
    uint8_t* e = m_sector_buf.data() + fh.dir_offset;
    set_entry_cluster(e, fh.start_cluster);
    set_entry_size(e, fh.size);
    const core::error werr = write_sector(fh.dir_sector, m_sector_buf.data());
    if (werr == core::error::ok)
    {
        fh.persisted_start_cluster = fh.start_cluster;
        fh.persisted_size = fh.size;
    }
    return werr;
}

core::error fat_volume::follow_chain(uint32_t start_cluster, uint32_t target_offset,
                                     uint32_t& out_cluster, uint32_t& out_cluster_offset) noexcept
{
    if (start_cluster == 0U)
    {
        out_cluster = 0U;
        out_cluster_offset = 0U;
        return core::error::ok;
    }
    uint32_t cur = start_cluster;
    uint32_t rem = target_offset;
    uint32_t steps = 0U;
    while (rem >= m_fs.cluster_size)
    {
        if (++steps > m_fs.data_clusters)
        {
            return core::error::corrupt_metadata;
        }
        uint32_t next = 0U;
        const core::error err = fat_read(cur, next);
        if (err != core::error::ok)
        {
            return err;
        }
        if (is_eoc(next))
        {
            out_cluster = cur;
            out_cluster_offset = m_fs.cluster_size;
            return core::error::ok;
        }
        cur = next;
        rem -= m_fs.cluster_size;
    }
    out_cluster = cur;
    out_cluster_offset = rem;
    return core::error::ok;
}

core::error fat_volume::is_dir_empty(uint32_t cluster, bool& empty) noexcept
{
    empty = true;
    uint32_t cur = cluster;
    uint32_t steps = 0U;
    while (is_valid_cluster(cur))
    {
        if (++steps > m_fs.data_clusters)
        {
            return core::error::corrupt_metadata;
        }
        const uint32_t base_sec = cluster_to_sector(cur);
        for (uint32_t s = 0U; s < m_fs.sec_per_clus; ++s)
        {
            const core::error err = read_sector(base_sec + s, m_sector_buf.data());
            if (err != core::error::ok)
            {
                return err;
            }
            for (uint32_t off = 0U; off < k_sector_size; off += k_dir_entry_size)
            {
                const uint8_t* e = m_sector_buf.data() + off;
                if (e[0] == k_dir_end)
                {
                    return core::error::ok;
                }
                if (e[0] == k_dir_free || e[k_dir_attr] == k_attr_lfn)
                {
                    continue;
                }
                if ((e[0] == '.' && e[1] == ' ') || (e[0] == '.' && e[1] == '.' && e[2] == ' '))
                {
                    continue;
                }
                empty = false;
                return core::error::ok;
            }
        }
        uint32_t next = 0U;
        const core::error rerr = fat_read(cur, next);
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        if (is_eoc(next))
        {
            break;
        }
        cur = next;
    }
    return core::error::ok;
}

core::error fat_volume::mount(bool read_only) noexcept
{
    if (m_fs.mounted)
    {
        return core::error::already_mounted;
    }
    const block::block_device_info bi = m_dev.info();
    if (bi.sector_size != k_sector_size || bi.sector_count < 64U)
    {
        return core::error::invalid_argument;
    }

    const core::error rerr = read_sector(0U, m_sector_buf.data());
    if (rerr != core::error::ok)
    {
        return rerr;
    }
    if (m_sector_buf[k_bpb_sig510] != 0x55U || m_sector_buf[k_bpb_sig510 + 1U] != 0xAAU)
    {
        return core::error::corrupt_metadata;
    }

    invalidate_caches();
    m_fs = state{};
    m_fs.max_transfer_sectors = bi.max_transfer_sectors;
    m_fs.bytes_per_sec = core::read_le16_unchecked(m_sector_buf.data() + k_bpb_bytes_per_sec);
    m_fs.sec_per_clus = m_sector_buf[k_bpb_sec_per_clus];
    m_fs.resvd_sec_cnt = core::read_le16_unchecked(m_sector_buf.data() + k_bpb_resvd_sec_cnt);
    m_fs.num_fats = m_sector_buf[k_bpb_num_fats];
    m_fs.root_ent_cnt = core::read_le16_unchecked(m_sector_buf.data() + k_bpb_root_ent_cnt);

    const uint16_t tot16 = core::read_le16_unchecked(m_sector_buf.data() + k_bpb_tot_sec16);
    const uint32_t tot32 = core::read_le32_unchecked(m_sector_buf.data() + k_bpb_tot_sec32);
    m_fs.total_sectors = (tot16 != 0U) ? static_cast<uint32_t>(tot16) : tot32;

    const uint16_t fsz16 = core::read_le16_unchecked(m_sector_buf.data() + k_bpb_fat_sz16);
    const uint32_t fsz32 = core::read_le32_unchecked(m_sector_buf.data() + k_bpb_fat_sz32);
    m_fs.fat_size = (fsz16 != 0U) ? static_cast<uint32_t>(fsz16) : fsz32;

    if (m_fs.bytes_per_sec != k_sector_size || !is_power_of_two(m_fs.sec_per_clus) ||
        m_fs.resvd_sec_cnt == 0U || m_fs.num_fats == 0U || m_fs.num_fats > 2U ||
        m_fs.total_sectors == 0U || m_fs.fat_size == 0U ||
        static_cast<uint64_t>(m_fs.total_sectors) > bi.sector_count)
    {
        return core::error::corrupt_metadata;
    }

    m_fs.root_dir_sectors =
        ((static_cast<uint32_t>(m_fs.root_ent_cnt) * k_dir_entry_size) + (k_sector_size - 1U)) /
        k_sector_size;
    m_fs.fat_start_sector = m_fs.resvd_sec_cnt;
    m_fs.root_dir_start_sector =
        m_fs.fat_start_sector + (static_cast<uint32_t>(m_fs.num_fats) * m_fs.fat_size);
    m_fs.data_start_sector = m_fs.root_dir_start_sector + m_fs.root_dir_sectors;
    if (m_fs.data_start_sector >= m_fs.total_sectors)
    {
        return core::error::corrupt_metadata;
    }

    const uint32_t data_sectors = m_fs.total_sectors - m_fs.data_start_sector;
    m_fs.data_clusters = data_sectors / static_cast<uint32_t>(m_fs.sec_per_clus);
    m_fs.cluster_size = static_cast<uint32_t>(m_fs.sec_per_clus) * k_sector_size;

    // FATGEN103 §3.5: FAT type determined strictly by count of data clusters
    if (m_fs.data_clusters < 4085U)
    {
        return core::error::unsupported; // FAT12 not in initial scope
    }
    if (m_fs.data_clusters < 65525U)
    {
        m_fs.type = fat_type::fat16;
        m_fs.root_cluster = 0U;
        m_fs.next_free_cluster = 2U;
    }
    else
    {
        m_fs.type = fat_type::fat32;
        m_fs.root_cluster = core::read_le32_unchecked(m_sector_buf.data() + k_bpb_root_clus32);
        if (!is_valid_cluster(m_fs.root_cluster))
        {
            return core::error::corrupt_metadata;
        }
        m_fs.fsinfo_sector = core::read_le16_unchecked(m_sector_buf.data() + 48U);
        m_fs.next_free_cluster = 3U;
        if (m_fs.fsinfo_sector > 0U && m_fs.fsinfo_sector < m_fs.resvd_sec_cnt)
        {
            if (read_sector(m_fs.fsinfo_sector, m_sector_buf.data()) == core::error::ok &&
                core::read_le32_unchecked(m_sector_buf.data()) == 0x41615252U &&
                core::read_le32_unchecked(m_sector_buf.data() + 484U) == 0x61417272U &&
                m_sector_buf[510] == 0x55U && m_sector_buf[511] == 0xAAU)
            {
                const uint32_t fsi_free = core::read_le32_unchecked(m_sector_buf.data() + 488U);
                m_fs.fsinfo_free_unknown = (fsi_free == 0xFFFFFFFFU);
                const uint32_t fsi_nxt = core::read_le32_unchecked(m_sector_buf.data() + 492U);
                if (is_valid_cluster(fsi_nxt))
                {
                    m_fs.next_free_cluster = fsi_nxt;
                }
            }
        }
    }

    m_fs.read_only = read_only || bi.read_only;
    m_fs.mounted = true;
    return core::error::ok;
}

core::error fat_volume::unmount() noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    core::error first_err = core::error::ok;
    auto record_err = [&](core::error err) noexcept
    {
        if (first_err == core::error::ok && err != core::error::ok)
        {
            first_err = err;
        }
    };

    record_err(flush_data_cache());
    record_err(flush_fat_cache());

    for (file_handle& fh : m_fs.files)
    {
        if (fh.in_use && fh.dirty)
        {
            record_err(update_dir_entry_size(fh));
            fh.dirty = false;
        }
        fh.in_use = false;
    }
    for (dir_handle& dh : m_fs.dirs)
    {
        dh.in_use = false;
    }
    if (m_fs.type == fat_type::fat32 && !m_fs.read_only && m_fs.fsinfo_sector > 0U &&
        m_fs.fsinfo_sector < m_fs.resvd_sec_cnt)
    {
        // FATGEN103 §5: Set FSI_Free_Count to 0xFFFFFFFF (unknown) and persist FSI_Nxt_Free hint
        if (read_sector(m_fs.fsinfo_sector, m_sector_buf.data()) == core::error::ok &&
            core::read_le32_unchecked(m_sector_buf.data()) == 0x41615252U &&
            core::read_le32_unchecked(m_sector_buf.data() + 484U) == 0x61417272U)
        {
            const uint32_t fsi_nxt =
                is_valid_cluster(m_fs.next_free_cluster) ? m_fs.next_free_cluster : 0xFFFFFFFFU;
            (void)core::store_le32(m_sector_buf, 488U, 0xFFFFFFFFU);
            (void)core::store_le32(m_sector_buf, 492U, fsi_nxt);
            record_err(write_sector(m_fs.fsinfo_sector, m_sector_buf.data()));
        }
    }
    record_err(m_dev.sync());
    invalidate_caches();
    m_fs.mounted = false;
    return first_err;
}

bool fat_volume::is_mounted() const noexcept
{
    return m_fs.mounted;
}

core::error fat_volume::format(partition::destructive_authorization auth) noexcept
{
    if (!auth.confirmed)
    {
        return core::error::authorization_required;
    }
    if (m_fs.mounted)
    {
        return core::error::busy;
    }
    const block::block_device_info bi = m_dev.info();
    if (bi.sector_size != k_sector_size || bi.sector_count < 8192U || bi.read_only)
    {
        return core::error::invalid_argument;
    }

    invalidate_caches();
    const uint32_t total_sec =
        (bi.sector_count > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : static_cast<uint32_t>(bi.sector_count);

    // Choose FAT16 for < 64 MiB (131072 sectors), FAT32 above (FATGEN103 >= 65525 clusters)
    const bool use_fat32 = (total_sec >= 131072U);
    const uint8_t spc = use_fat32
                            ? ((total_sec >= 532480U) ? 8U : ((total_sec >= 266240U) ? 4U : 1U))
                            : ((total_sec >= 32768U) ? 4U : 1U);
    const uint16_t rsvd = use_fat32 ? 32U : 1U;
    const uint8_t nfats = 2U;
    const uint16_t root_ents = use_fat32 ? 0U : 512U;
    const uint32_t root_secs =
        ((static_cast<uint32_t>(root_ents) * k_dir_entry_size) + (k_sector_size - 1U)) /
        k_sector_size;

    const uint32_t tmp1 = total_sec - rsvd - root_secs;
    const uint32_t tmp2 = (256U * static_cast<uint32_t>(spc)) + nfats;
    const uint32_t fat_sz =
        use_fat32 ? ((tmp1 + (tmp2 / 2U) - 1U) / (tmp2 / 2U)) : ((tmp1 + tmp2 - 1U) / tmp2);
    const uint32_t data_start = rsvd + (static_cast<uint32_t>(nfats) * fat_sz) + root_secs;

    // Build boot sector
    m_sector_buf.fill(0U);
    m_sector_buf[0] = 0xEBU;
    m_sector_buf[1] = use_fat32 ? 0x58U : 0x3CU;
    m_sector_buf[2] = 0x90U;
    std::memcpy(m_sector_buf.data() + 3U, "ATLASFAT", 8U);
    (void)core::store_le16(m_sector_buf, k_bpb_bytes_per_sec, k_sector_size);
    m_sector_buf[k_bpb_sec_per_clus] = spc;
    (void)core::store_le16(m_sector_buf, k_bpb_resvd_sec_cnt, rsvd);
    m_sector_buf[k_bpb_num_fats] = nfats;
    (void)core::store_le16(m_sector_buf, k_bpb_root_ent_cnt, root_ents);
    if (!use_fat32 && total_sec < 65536U)
    {
        (void)core::store_le16(m_sector_buf, k_bpb_tot_sec16, static_cast<uint16_t>(total_sec));
    }
    else
    {
        (void)core::store_le32(m_sector_buf, k_bpb_tot_sec32, total_sec);
    }
    m_sector_buf[21] = 0xF8U;                        // media descriptor
    (void)core::store_le16(m_sector_buf, 24U, 63U);  // BPB_SecPerTrk
    (void)core::store_le16(m_sector_buf, 26U, 255U); // BPB_NumHeads
    if (!use_fat32)
    {
        (void)core::store_le16(m_sector_buf, k_bpb_fat_sz16, static_cast<uint16_t>(fat_sz));
        m_sector_buf[38] = 0x29U;
        std::memcpy(m_sector_buf.data() + 43U, "NO NAME    ", 11U);
        std::memcpy(m_sector_buf.data() + 54U, "FAT16   ", 8U);
    }
    else
    {
        (void)core::store_le32(m_sector_buf, k_bpb_fat_sz32, fat_sz);
        (void)core::store_le32(m_sector_buf, k_bpb_root_clus32, 2U);
        (void)core::store_le16(m_sector_buf, 48U, 1U); // FSInfo at sector 1
        (void)core::store_le16(m_sector_buf, 50U, 6U); // Backup boot at sector 6
        m_sector_buf[66] = 0x29U;
        std::memcpy(m_sector_buf.data() + 71U, "NO NAME    ", 11U);
        std::memcpy(m_sector_buf.data() + 82U, "FAT32   ", 8U);
    }
    m_sector_buf[510] = 0x55U;
    m_sector_buf[511] = 0xAAU;

    const core::error w0 = write_sector(0U, m_sector_buf.data());
    if (w0 != core::error::ok)
    {
        return w0;
    }

    if (use_fat32)
    {
        // Backup boot sector at LBA 6
        if (write_sector(6U, m_sector_buf.data()) != core::error::ok)
        {
            return core::error::io_error;
        }
        // FSInfo sector at LBA 1
        m_sector_buf.fill(0U);
        (void)core::store_le32(m_sector_buf, 0U, 0x41615252U);
        (void)core::store_le32(m_sector_buf, 484U, 0x61417272U);
        (void)core::store_le32(m_sector_buf, 488U, 0xFFFFFFFFU);
        (void)core::store_le32(m_sector_buf, 492U, 3U);
        m_sector_buf[510] = 0x55U;
        m_sector_buf[511] = 0xAAU;
        if (write_sector(1U, m_sector_buf.data()) != core::error::ok)
        {
            return core::error::io_error;
        }
    }

    // Zero FATs + root directory in multi-sector bursts using m_fat_cache_data (volume unmounted)
    m_fat_cache_data.fill(0U);
    const uint32_t clear_end = use_fat32 ? (data_start + spc) : data_start;
    uint32_t max_burst = static_cast<uint32_t>(k_fat_cache_slots);
    if (bi.max_transfer_sectors > 0U && bi.max_transfer_sectors < max_burst)
    {
        max_burst = bi.max_transfer_sectors;
    }
    for (uint32_t s = rsvd; s < clear_end;)
    {
        const uint32_t rem = clear_end - s;
        const uint32_t burst = (rem < max_burst) ? rem : max_burst;
        if (m_dev.write_sectors(s, burst,
                                std::span<const uint8_t>(m_fat_cache_data.data(),
                                                         static_cast<std::size_t>(burst) *
                                                             k_sector_size)) != core::error::ok)
        {
            return core::error::io_error;
        }
        s += burst;
    }

    // Write initial reserved FAT entries (clusters 0, 1, and root cluster 2 for FAT32)
    for (uint8_t f = 0U; f < nfats; ++f)
    {
        m_sector_buf.fill(0U);
        if (!use_fat32)
        {
            (void)core::store_le16(m_sector_buf, 0U, 0xFFF8U);
            (void)core::store_le16(m_sector_buf, 2U, 0xFFFFU);
        }
        else
        {
            (void)core::store_le32(m_sector_buf, 0U, 0x0FFFFFF8U);
            (void)core::store_le32(m_sector_buf, 4U, 0x0FFFFFFFU);
            (void)core::store_le32(m_sector_buf, 8U, 0x0FFFFFFFU); // Root dir cluster 2
        }
        const uint32_t fsec = rsvd + (static_cast<uint32_t>(f) * fat_sz);
        if (write_sector(fsec, m_sector_buf.data()) != core::error::ok)
        {
            return core::error::io_error;
        }
    }

    return m_dev.sync();
}

core::result<fs::space_info> fat_volume::statvfs() noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    uint64_t free_clusters = 0U;
    if (m_fs.free_count_valid)
    {
        free_clusters = m_fs.free_cluster_count;
    }
    else
    {
        const uint32_t entry_size = (m_fs.type == fat_type::fat16) ? 2U : 4U;
        const uint32_t entries_per_sec = k_sector_size / entry_size;
        const uint32_t max_cluster = m_fs.data_clusters + 2U;

        for (uint32_t c = 2U; c < max_cluster;)
        {
            const uint32_t sec_idx = c / entries_per_sec;
            const std::size_t cached = find_fat_cache_slot(sec_idx);
            const uint8_t* sec_data = nullptr;
            if (cached < k_fat_cache_slots)
            {
                sec_data = fat_slot_ptr(cached);
            }
            else
            {
                const core::error rerr =
                    read_sector(m_fs.fat_start_sector + sec_idx, m_sector_buf.data());
                if (rerr != core::error::ok)
                {
                    return rerr;
                }
                sec_data = m_sector_buf.data();
            }
            const uint32_t start_in_sec = c % entries_per_sec;
            for (uint32_t i = start_in_sec; i < entries_per_sec && c < max_cluster; ++i, ++c)
            {
                if (read_fat_entry_at(sec_data, i) == 0U)
                {
                    ++free_clusters;
                }
            }
        }
        m_fs.free_cluster_count = static_cast<uint32_t>(free_clusters);
        m_fs.free_count_valid = true;
    }

    const uint64_t cap =
        static_cast<uint64_t>(m_fs.data_clusters) * static_cast<uint64_t>(m_fs.cluster_size);
    const uint64_t free_b = free_clusters * static_cast<uint64_t>(m_fs.cluster_size);
    return fs::space_info{
        .capacity_bytes = cap,
        .free_bytes = free_b,
        .available_bytes = free_b,
        .block_size = m_fs.cluster_size,
    };
}

core::result<fs::file_status> fat_volume::stat(std::string_view path) noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    uint32_t parent = 0U;
    std::string_view leaf;
    const core::error perr = resolve_path(path, parent, leaf);
    if (perr != core::error::ok)
    {
        return perr;
    }
    if (leaf.empty())
    {
        return fs::file_status{
            .type = fs::file_type::directory,
            .size = 0U,
            .mtime_unix_s = 0U,
            .permissions = 0755U,
        };
    }

    dir_match match{};
    const core::error ferr = find_in_dir_name(parent, leaf, match);
    if (ferr != core::error::ok)
    {
        return ferr;
    }
    const bool is_dir = (match.entry[k_dir_attr] & k_attr_directory) != 0U;
    return fs::file_status{
        .type = is_dir ? fs::file_type::directory : fs::file_type::regular,
        .size = is_dir ? 0U : core::read_le32_unchecked(match.entry + k_dir_file_size),
        .mtime_unix_s = 0U,
        .permissions =
            is_dir ? 0755U : ((match.entry[k_dir_attr] & k_attr_read_only) != 0U ? 0444U : 0644U),
    };
}

core::result<fs::backend_handle> fat_volume::open(std::string_view path,
                                                  fs::open_flags flags) noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    const bool want_write = fs::has_flag(flags, fs::open_flags::write) ||
                            fs::has_flag(flags, fs::open_flags::create) ||
                            fs::has_flag(flags, fs::open_flags::truncate) ||
                            fs::has_flag(flags, fs::open_flags::append);
    if (m_fs.read_only && want_write)
    {
        return core::error::read_only;
    }

    uint32_t slot = UINT32_MAX;
    for (uint32_t i = 0U; i < k_max_open_files; ++i)
    {
        if (!m_fs.files[i].in_use)
        {
            slot = i;
            break;
        }
    }
    if (slot == UINT32_MAX)
    {
        return core::error::handle_exhausted;
    }

    uint32_t parent = 0U;
    std::string_view leaf;
    const core::error perr = resolve_path(path, parent, leaf);
    if (perr != core::error::ok)
    {
        return perr;
    }
    if (leaf.empty())
    {
        return core::error::is_a_directory;
    }

    uint32_t dir_sec = 0U;
    uint32_t dir_off = 0U;
    uint8_t entry[k_dir_entry_size]{};
    dir_match match{};
    const core::error ferr = find_in_dir_name(parent, leaf, match);

    if (ferr == core::error::ok)
    {
        dir_sec = match.sector;
        dir_off = match.offset;
        std::memcpy(entry, match.entry, k_dir_entry_size);
        if (fs::has_flag(flags, fs::open_flags::create) &&
            fs::has_flag(flags, fs::open_flags::exclusive))
        {
            return core::error::already_exists;
        }
        if ((entry[k_dir_attr] & k_attr_directory) != 0U)
        {
            return core::error::is_a_directory;
        }
        if (want_write && (entry[k_dir_attr] & k_attr_read_only) != 0U)
        {
            return core::error::read_only;
        }
    }
    else if (ferr == core::error::not_found && fs::has_flag(flags, fs::open_flags::create))
    {
        const core::error cerr =
            create_dir_entry(parent, leaf, k_attr_archive, 0U, 0U, dir_sec, dir_off, entry);
        if (cerr != core::error::ok)
        {
            return cerr;
        }
    }
    else
    {
        return ferr;
    }

    file_handle& fh = m_fs.files[slot];
    fh = file_handle{};
    fh.in_use = true;
    fh.flags = flags;
    fh.start_cluster = entry_start_cluster(entry, m_fs.type == fat_type::fat32);
    fh.current_cluster = fh.start_cluster;
    fh.size = core::read_le32_unchecked(entry + k_dir_file_size);
    fh.persisted_start_cluster = fh.start_cluster;
    fh.persisted_size = fh.size;
    fh.dir_sector = dir_sec;
    fh.dir_offset = dir_off;

    if (fs::has_flag(flags, fs::open_flags::truncate))
    {
        if (fh.start_cluster != 0U || fh.size != 0U)
        {
            const uint32_t old_start = fh.start_cluster;
            fh.start_cluster = 0U;
            fh.current_cluster = 0U;
            fh.cluster_offset = 0U;
            fh.position = 0U;
            fh.size = 0U;
            fh.dirty = false;
            const core::error uerr = update_dir_entry_size(fh);
            if (uerr != core::error::ok)
            {
                fh.in_use = false;
                return uerr;
            }
            if (old_start != 0U)
            {
                const core::error fr_err = free_chain(old_start);
                if (fr_err != core::error::ok)
                {
                    fh.in_use = false;
                    return fr_err;
                }
            }
        }
        else
        {
            fh.position = 0U;
            fh.cluster_offset = 0U;
            fh.dirty = false;
        }
    }
    else if (fs::has_flag(flags, fs::open_flags::append) && fh.size > 0U)
    {
        const core::error serr =
            follow_chain(fh.start_cluster, fh.size, fh.current_cluster, fh.cluster_offset);
        if (serr != core::error::ok)
        {
            fh.in_use = false;
            return serr;
        }
        fh.position = fh.size;
    }

    return fs::backend_handle{.id = slot};
}

core::error fat_volume::close(fs::backend_handle h) noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    if (h.id >= k_max_open_files || !m_fs.files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    file_handle& fh = m_fs.files[h.id];
    const bool may_have_dirtied = fh.dirty || fs::has_flag(fh.flags, fs::open_flags::write) ||
                                  fs::has_flag(fh.flags, fs::open_flags::truncate) ||
                                  fs::has_flag(fh.flags, fs::open_flags::append);
    // A failed flush or directory update must leave the handle open and dirty so the
    // caller can retry. Clearing the handle here would drop accepted bytes on the floor.
    if (may_have_dirtied && has_dirty_data_cache())
    {
        const core::error derr = flush_data_cache();
        if (derr != core::error::ok)
        {
            return derr;
        }
    }
    if (may_have_dirtied && has_dirty_fat_cache())
    {
        const core::error ferr = flush_fat_cache();
        if (ferr != core::error::ok)
        {
            return ferr;
        }
    }
    if (fh.dirty)
    {
        const core::error uerr = update_dir_entry_size(fh);
        if (uerr != core::error::ok)
        {
            return uerr;
        }
        fh.dirty = false;
    }
    fh.in_use = false;
    return core::error::ok;
}

core::result<std::size_t> fat_volume::read(fs::backend_handle h, std::span<uint8_t> out) noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    if (h.id >= k_max_open_files || !m_fs.files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    file_handle& fh = m_fs.files[h.id];
    if (fh.position >= fh.size || out.empty())
    {
        return std::size_t{0U};
    }

    const uint32_t avail = fh.size - fh.position;
    const uint32_t to_read = (out.size() < avail) ? static_cast<uint32_t>(out.size()) : avail;
    uint32_t done = 0U;

    while (done < to_read)
    {
        if (fh.cluster_offset >= m_fs.cluster_size)
        {
            uint32_t next = 0U;
            const core::error ferr = fat_read(fh.current_cluster, next);
            if (ferr != core::error::ok)
            {
                return ferr;
            }
            if (is_eoc(next))
            {
                break;
            }
            fh.current_cluster = next;
            fh.cluster_offset = 0U;
        }
        const uint32_t sec_in_clus = fh.cluster_offset / k_sector_size;
        const uint32_t off_in_sec = fh.cluster_offset % k_sector_size;
        const uint32_t rem = to_read - done;

        if (off_in_sec == 0U && rem >= k_sector_size)
        {
            uint32_t max_full_secs = rem / k_sector_size;
            if (m_fs.max_transfer_sectors > 0U && max_full_secs > m_fs.max_transfer_sectors)
            {
                max_full_secs = m_fs.max_transfer_sectors;
            }
            const uint32_t start_lba = cluster_to_sector(fh.current_cluster) + sec_in_clus;
            const uint32_t spc = static_cast<uint32_t>(m_fs.sec_per_clus);
            const uint32_t secs_in_cur = spc - sec_in_clus;
            uint32_t contiguous_secs = (max_full_secs < secs_in_cur) ? max_full_secs : secs_in_cur;
            uint32_t last_clus = fh.current_cluster;
            uint32_t end_clus = last_clus;
            uint32_t end_clus_off = fh.cluster_offset + (contiguous_secs * k_sector_size);

            while (contiguous_secs < max_full_secs)
            {
                uint32_t next = 0U;
                const core::error ferr = fat_read(last_clus, next);
                if (ferr != core::error::ok)
                {
                    return ferr;
                }
                if (is_eoc(next) || !is_valid_cluster(next))
                {
                    break;
                }
                if (next != last_clus + 1U)
                {
                    end_clus = next;
                    end_clus_off = 0U;
                    break;
                }
                const uint32_t rem_secs = max_full_secs - contiguous_secs;
                const uint32_t take = (rem_secs < spc) ? rem_secs : spc;
                contiguous_secs += take;
                last_clus = next;
                end_clus = next;
                end_clus_off = take * k_sector_size;
            }

            const core::error flerr = flush_data_cache_range(start_lba, contiguous_secs);
            if (flerr != core::error::ok)
            {
                return flerr;
            }
            const uint32_t bytes = contiguous_secs * k_sector_size;
            const core::error rerr = m_dev.read_sectors(
                start_lba, contiguous_secs, std::span<uint8_t>(out.data() + done, bytes));
            if (rerr != core::error::ok)
            {
                return rerr;
            }
            done += bytes;
            fh.position += bytes;
            fh.current_cluster = end_clus;
            fh.cluster_offset = end_clus_off;
            continue;
        }

        const uint32_t sec = cluster_to_sector(fh.current_cluster) + sec_in_clus;
        const uint32_t chunk_sec = k_sector_size - off_in_sec;
        const uint32_t chunk = (chunk_sec < rem) ? chunk_sec : rem;

        std::size_t cache_idx = 0U;
        const core::error rerr = data_cache_get_for_read(sec, cache_idx);
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        std::memcpy(out.data() + done, data_slot_ptr(cache_idx) + off_in_sec, chunk);
        done += chunk;
        fh.position += chunk;
        fh.cluster_offset += chunk;
    }
    return static_cast<std::size_t>(done);
}

core::result<std::size_t> fat_volume::write(fs::backend_handle h,
                                            std::span<const uint8_t> data) noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    if (h.id >= k_max_open_files || !m_fs.files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    file_handle& fh = m_fs.files[h.id];
    if (m_fs.read_only || (!fs::has_flag(fh.flags, fs::open_flags::write) &&
                           !fs::has_flag(fh.flags, fs::open_flags::append)))
    {
        return core::error::read_only;
    }
    if (data.empty())
    {
        return std::size_t{0U};
    }

    if (fs::has_flag(fh.flags, fs::open_flags::append) && fh.position != fh.size)
    {
        const core::error serr =
            follow_chain(fh.start_cluster, fh.size, fh.current_cluster, fh.cluster_offset);
        if (serr != core::error::ok)
        {
            return serr;
        }
        fh.position = fh.size;
    }

    if (data.size() > static_cast<std::size_t>(UINT32_MAX - fh.position))
    {
        return core::error::out_of_range;
    }

    const uint32_t initial_size = fh.size;
    const uint32_t initial_start = fh.start_cluster;
    const bool initial_dirty = fh.dirty;
    bool allocated_clusters = false;

    auto rollback_unreached_clusters = [&]() noexcept
    {
        if (!allocated_clusters)
        {
            return;
        }
        if (fh.size == 0U)
        {
            if (fh.start_cluster != 0U)
            {
                (void)free_chain(fh.start_cluster);
            }
            fh.start_cluster = initial_start;
            fh.current_cluster = initial_start;
            fh.cluster_offset = 0U;
            fh.dirty = initial_dirty;
            return;
        }
        const uint32_t keep_end = (fh.size > initial_size) ? fh.size : initial_size;
        uint32_t last_c = 0U;
        uint32_t off_c = 0U;
        if (follow_chain(fh.start_cluster, keep_end - 1U, last_c, off_c) == core::error::ok &&
            is_valid_cluster(last_c))
        {
            uint32_t next_c = 0U;
            if (fat_read(last_c, next_c) == core::error::ok && !is_eoc(next_c) &&
                is_valid_cluster(next_c))
            {
                const uint32_t eoc = (m_fs.type == fat_type::fat16) ? k_fat16_eoc : k_fat32_eoc;
                if (fat_write(last_c, eoc) == core::error::ok)
                {
                    (void)free_chain(next_c);
                }
            }
        }
        (void)follow_chain(fh.start_cluster, fh.position, fh.current_cluster, fh.cluster_offset);
    };

    uint32_t done = 0U;
    const uint32_t total = static_cast<uint32_t>(data.size());

    while (done < total)
    {
        if (fh.start_cluster == 0U)
        {
            uint32_t c = 0U;
            const core::error aerr = alloc_cluster(c);
            if (aerr != core::error::ok)
            {
                return done > 0U ? core::result<std::size_t>{done}
                                 : core::result<std::size_t>{aerr};
            }
            allocated_clusters = true;
            fh.start_cluster = c;
            fh.current_cluster = c;
            fh.cluster_offset = 0U;
            fh.dirty = true;
        }
        else if (fh.cluster_offset >= m_fs.cluster_size)
        {
            uint32_t next = 0U;
            const core::error ferr = fat_read(fh.current_cluster, next);
            if (ferr != core::error::ok)
            {
                rollback_unreached_clusters();
                return ferr;
            }
            if (is_eoc(next))
            {
                uint32_t new_c = 0U;
                const core::error aerr = alloc_cluster(new_c);
                if (aerr != core::error::ok)
                {
                    if (done > 0U)
                    {
                        return std::size_t{done};
                    }
                    rollback_unreached_clusters();
                    return aerr;
                }
                allocated_clusters = true;
                const core::error lerr = fat_write(fh.current_cluster, new_c);
                if (lerr != core::error::ok)
                {
                    (void)free_chain(new_c);
                    rollback_unreached_clusters();
                    return lerr;
                }
                next = new_c;
            }
            fh.current_cluster = next;
            fh.cluster_offset = 0U;
        }

        const uint32_t sec_in_clus = fh.cluster_offset / k_sector_size;
        const uint32_t off_in_sec = fh.cluster_offset % k_sector_size;
        const uint32_t rem = total - done;

        if (off_in_sec == 0U && rem >= k_sector_size)
        {
            uint32_t max_full_secs = rem / k_sector_size;
            if (m_fs.max_transfer_sectors > 0U && max_full_secs > m_fs.max_transfer_sectors)
            {
                max_full_secs = m_fs.max_transfer_sectors;
            }
            const uint32_t start_lba = cluster_to_sector(fh.current_cluster) + sec_in_clus;
            const uint32_t spc = static_cast<uint32_t>(m_fs.sec_per_clus);
            const uint32_t secs_in_cur = spc - sec_in_clus;
            uint32_t contiguous_secs = (max_full_secs < secs_in_cur) ? max_full_secs : secs_in_cur;
            uint32_t last_clus = fh.current_cluster;
            uint32_t end_clus = last_clus;
            uint32_t end_clus_off = fh.cluster_offset + (contiguous_secs * k_sector_size);

            while (contiguous_secs < max_full_secs)
            {
                uint32_t next = 0U;
                const core::error ferr = fat_read(last_clus, next);
                if (ferr != core::error::ok)
                {
                    rollback_unreached_clusters();
                    return ferr;
                }
                if (is_eoc(next))
                {
                    uint32_t new_c = 0U;
                    const core::error aerr = alloc_cluster(new_c);
                    if (aerr != core::error::ok)
                    {
                        break;
                    }
                    allocated_clusters = true;
                    const core::error lerr = fat_write(last_clus, new_c);
                    if (lerr != core::error::ok)
                    {
                        (void)free_chain(new_c);
                        rollback_unreached_clusters();
                        return lerr;
                    }
                    next = new_c;
                }
                if (!is_valid_cluster(next))
                {
                    rollback_unreached_clusters();
                    return core::error::corrupt_metadata;
                }
                if (next != last_clus + 1U)
                {
                    end_clus = next;
                    end_clus_off = 0U;
                    break;
                }
                const uint32_t rem_secs = max_full_secs - contiguous_secs;
                const uint32_t take = (rem_secs < spc) ? rem_secs : spc;
                contiguous_secs += take;
                last_clus = next;
                end_clus = next;
                end_clus_off = take * k_sector_size;
            }

            // Full-sector writes bypass the partial-sector cache. Drop a dirty line only
            // after the device accepts the replacement. A rejected write must keep accepted
            // bytes (FAT32 is not transactional: a torn multi-sector write can still commit a
            // prefix, so clean lines in that range are dropped and the tear stays visible).
            const uint32_t bytes = contiguous_secs * k_sector_size;
            const core::error werr = m_dev.write_sectors(
                start_lba, contiguous_secs, std::span<const uint8_t>(data.data() + done, bytes));
            if (werr != core::error::ok)
            {
                const uint64_t lba_end = static_cast<uint64_t>(start_lba) + contiguous_secs;
                for (std::size_t i = 0U; i < k_data_cache_slots; ++i)
                {
                    if (m_data_cache_meta[i].valid && !m_data_cache_meta[i].dirty &&
                        m_data_cache_meta[i].lba >= start_lba &&
                        static_cast<uint64_t>(m_data_cache_meta[i].lba) < lba_end)
                    {
                        m_data_cache_meta[i].valid = false;
                    }
                }
                rollback_unreached_clusters();
                return werr;
            }
            invalidate_data_cache_range(start_lba, contiguous_secs);

            done += bytes;
            fh.position += bytes;
            fh.current_cluster = end_clus;
            fh.cluster_offset = end_clus_off;
            if (fh.position > fh.size)
            {
                fh.size = fh.position;
            }
            fh.dirty = true;
            continue;
        }

        const uint32_t sec = cluster_to_sector(fh.current_cluster) + sec_in_clus;
        const uint32_t chunk_sec = k_sector_size - off_in_sec;
        const uint32_t chunk = (chunk_sec < rem) ? chunk_sec : rem;
        const bool need_read = (off_in_sec != 0U) || (fh.position + chunk < fh.size);

        std::size_t cache_idx = 0U;
        const core::error cerr = data_cache_get_for_write(sec, need_read, cache_idx);
        if (cerr != core::error::ok)
        {
            rollback_unreached_clusters();
            return cerr;
        }
        std::memcpy(data_slot_ptr(cache_idx) + off_in_sec, data.data() + done, chunk);

        done += chunk;
        fh.position += chunk;
        fh.cluster_offset += chunk;
        if (fh.position > fh.size)
        {
            fh.size = fh.position;
        }
        fh.dirty = true;
    }

    return static_cast<std::size_t>(done);
}

core::result<uint64_t> fat_volume::seek(fs::backend_handle h, int64_t offset,
                                        fs::seek_origin origin) noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    if (h.id >= k_max_open_files || !m_fs.files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    file_handle& fh = m_fs.files[h.id];
    int64_t base = 0;
    if (origin == fs::seek_origin::cur)
    {
        base = static_cast<int64_t>(fh.position);
    }
    else if (origin == fs::seek_origin::end)
    {
        base = static_cast<int64_t>(fh.size);
    }
    const int64_t target = base + offset;
    if (target < 0 || target > static_cast<int64_t>(fh.size))
    {
        return core::error::out_of_range;
    }
    const auto new_pos = static_cast<uint32_t>(target);
    if (new_pos == 0U)
    {
        fh.current_cluster = fh.start_cluster;
        fh.cluster_offset = 0U;
    }
    else if (fh.current_cluster != 0U && fh.cluster_offset < m_fs.cluster_size &&
             new_pos >= (fh.position - fh.cluster_offset))
    {
        const uint32_t clus_base_pos = fh.position - fh.cluster_offset;
        const core::error ferr = follow_chain(fh.current_cluster, new_pos - clus_base_pos,
                                              fh.current_cluster, fh.cluster_offset);
        if (ferr != core::error::ok)
        {
            return ferr;
        }
    }
    else
    {
        const core::error ferr =
            follow_chain(fh.start_cluster, new_pos, fh.current_cluster, fh.cluster_offset);
        if (ferr != core::error::ok)
        {
            return ferr;
        }
    }
    fh.position = new_pos;
    return static_cast<uint64_t>(new_pos);
}

core::result<uint64_t> fat_volume::tell(fs::backend_handle h) noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    if (h.id >= k_max_open_files || !m_fs.files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    return static_cast<uint64_t>(m_fs.files[h.id].position);
}

core::error fat_volume::truncate(fs::backend_handle h, uint64_t new_size) noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    if (h.id >= k_max_open_files || !m_fs.files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    if (m_fs.read_only || new_size > 0xFFFFFFFFULL)
    {
        return m_fs.read_only ? core::error::read_only : core::error::out_of_range;
    }
    file_handle& fh = m_fs.files[h.id];
    const auto target = static_cast<uint32_t>(new_size);

    if (target == 0U)
    {
        const file_handle saved_fh = fh;
        const uint32_t old_start = fh.start_cluster;
        fh.start_cluster = 0U;
        fh.current_cluster = 0U;
        fh.cluster_offset = 0U;
        fh.position = 0U;
        fh.size = 0U;
        fh.dirty = false;
        const core::error uerr = update_dir_entry_size(fh);
        if (uerr != core::error::ok)
        {
            fh = saved_fh;
            return uerr;
        }
        if (old_start != 0U)
        {
            const core::error fr = free_chain(old_start);
            if (fr != core::error::ok)
            {
                return fr;
            }
        }
        return core::error::ok;
    }
    else if (target < fh.size)
    {
        const core::error dfl = flush_data_cache();
        if (dfl != core::error::ok)
        {
            return dfl;
        }
        uint32_t last_clus = 0U;
        uint32_t off_in_clus = 0U;
        const core::error fc = follow_chain(fh.start_cluster, target - 1U, last_clus, off_in_clus);
        if (fc != core::error::ok)
        {
            return fc;
        }
        uint32_t next = 0U;
        const core::error rd = fat_read(last_clus, next);
        if (rd != core::error::ok)
        {
            return rd;
        }
        const uint32_t old_size = fh.size;
        const bool old_dirty = fh.dirty;
        fh.size = target;
        const core::error uerr = update_dir_entry_size(fh);
        if (uerr != core::error::ok)
        {
            fh.size = old_size;
            fh.dirty = old_dirty;
            return uerr;
        }
        fh.dirty = false;
        if (fh.position > target)
        {
            fh.position = target;
            (void)follow_chain(fh.start_cluster, fh.position, fh.current_cluster,
                               fh.cluster_offset);
        }
        if (!is_eoc(next) && is_valid_cluster(next))
        {
            const uint32_t eoc = (m_fs.type == fat_type::fat16) ? k_fat16_eoc : k_fat32_eoc;
            const core::error we = fat_write(last_clus, eoc);
            if (we != core::error::ok)
            {
                return we;
            }
            const core::error fr = free_chain(next);
            if (fr != core::error::ok)
            {
                return fr;
            }
        }
        return core::error::ok;
    }
    else if (target > fh.size)
    {
        // Zero-extend file using sector-sized chunks
        const uint32_t saved_pos = fh.position;
        (void)follow_chain(fh.start_cluster, fh.size, fh.current_cluster, fh.cluster_offset);
        fh.position = fh.size;
        std::array<uint8_t, k_sector_size> zeros{};
        while (fh.size < target)
        {
            const uint32_t rem = target - fh.size;
            const uint32_t sec_align = k_sector_size - (fh.position % k_sector_size);
            const uint32_t chunk = (rem < sec_align) ? rem : sec_align;
            auto wres = write(h, std::span<const uint8_t>(zeros.data(), chunk));
            if (!wres.has_value())
            {
                fh.position = saved_pos;
                (void)follow_chain(fh.start_cluster, fh.position, fh.current_cluster,
                                   fh.cluster_offset);
                return wres.err();
            }
        }
        fh.position = saved_pos;
        (void)follow_chain(fh.start_cluster, fh.position, fh.current_cluster, fh.cluster_offset);
    }

    const core::error uerr = update_dir_entry_size(fh);
    if (uerr != core::error::ok)
    {
        fh.dirty = true;
        return uerr;
    }
    fh.dirty = false;
    return core::error::ok;
}

core::error fat_volume::sync_file(fs::backend_handle h) noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    if (h.id >= k_max_open_files || !m_fs.files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    const core::error derr = flush_data_cache();
    if (derr != core::error::ok)
    {
        return derr;
    }
    const core::error ferr = flush_fat_cache();
    if (ferr != core::error::ok)
    {
        return ferr;
    }
    if (m_fs.files[h.id].dirty)
    {
        const core::error uerr = update_dir_entry_size(m_fs.files[h.id]);
        if (uerr != core::error::ok)
        {
            return uerr;
        }
        m_fs.files[h.id].dirty = false;
    }
    return m_dev.sync();
}

core::error fat_volume::sync_volume() noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    const core::error derr = flush_data_cache();
    if (derr != core::error::ok)
    {
        return derr;
    }
    const core::error ferr = flush_fat_cache();
    if (ferr != core::error::ok)
    {
        return ferr;
    }
    for (file_handle& fh : m_fs.files)
    {
        if (fh.in_use && fh.dirty)
        {
            const core::error uerr = update_dir_entry_size(fh);
            if (uerr != core::error::ok)
            {
                return uerr;
            }
            fh.dirty = false;
        }
    }
    return m_dev.sync();
}

core::error fat_volume::mkdir(std::string_view path) noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    if (m_fs.read_only)
    {
        return core::error::read_only;
    }
    uint32_t parent = 0U;
    std::string_view leaf;
    const core::error perr = resolve_path(path, parent, leaf);
    if (perr != core::error::ok)
    {
        return perr;
    }
    if (leaf.empty())
    {
        return core::error::already_exists;
    }
    if (!is_valid_vfat_name(leaf))
    {
        return core::error::invalid_argument;
    }

    dir_match existing{};
    if (find_in_dir_name(parent, leaf, existing) == core::error::ok)
    {
        return core::error::already_exists;
    }

    uint32_t new_clus = 0U;
    const core::error ac = alloc_cluster(new_clus);
    if (ac != core::error::ok)
    {
        return ac;
    }

    // Initialize '.' and '..' entries in the new directory cluster
    m_sector_buf.fill(0U);
    uint8_t* dot = m_sector_buf.data();
    std::memset(dot, ' ', 11U);
    dot[0] = '.';
    dot[k_dir_attr] = k_attr_directory;
    dot[16] = 0x21U;
    dot[18] = 0x21U;
    dot[24] = 0x21U;
    set_entry_cluster(dot, new_clus);

    uint8_t* dotdot = m_sector_buf.data() + k_dir_entry_size;
    std::memset(dotdot, ' ', 11U);
    dotdot[0] = '.';
    dotdot[1] = '.';
    dotdot[k_dir_attr] = k_attr_directory;
    dotdot[16] = 0x21U;
    dotdot[18] = 0x21U;
    dotdot[24] = 0x21U;
    const uint32_t dotdot_clus =
        (m_fs.type == fat_type::fat32 && parent == m_fs.root_cluster) ? 0U : parent;
    set_entry_cluster(dotdot, dotdot_clus);

    const uint32_t base_sec = cluster_to_sector(new_clus);
    const core::error w0 = write_sector(base_sec, m_sector_buf.data());
    if (w0 != core::error::ok)
    {
        (void)free_chain(new_clus);
        return w0;
    }
    m_sector_buf.fill(0U);
    for (uint32_t s = 1U; s < m_fs.sec_per_clus; ++s)
    {
        const core::error ws = write_sector(base_sec + s, m_sector_buf.data());
        if (ws != core::error::ok)
        {
            (void)free_chain(new_clus);
            return ws;
        }
    }

    uint32_t dir_sec = 0U;
    uint32_t dir_off = 0U;
    const core::error cerr =
        create_dir_entry(parent, leaf, k_attr_directory, new_clus, 0U, dir_sec, dir_off, nullptr);
    if (cerr != core::error::ok)
    {
        (void)free_chain(new_clus);
    }
    return cerr;
}

core::error fat_volume::rmdir(std::string_view path) noexcept
{
    return unlink(path);
}

core::error fat_volume::unlink(std::string_view path) noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    if (m_fs.read_only)
    {
        return core::error::read_only;
    }
    uint32_t parent = 0U;
    std::string_view leaf;
    const core::error perr = resolve_path(path, parent, leaf);
    if (perr != core::error::ok)
    {
        return perr;
    }
    if (leaf.empty())
    {
        return core::error::invalid_argument;
    }

    dir_match match{};
    const core::error ferr = find_in_dir_name(parent, leaf, match);
    if (ferr != core::error::ok)
    {
        return ferr;
    }

    const uint32_t clus = entry_start_cluster(match.entry, m_fs.type == fat_type::fat32);
    if ((match.entry[k_dir_attr] & k_attr_directory) != 0U)
    {
        bool empty = false;
        const core::error eerr = is_dir_empty(clus, empty);
        if (eerr != core::error::ok)
        {
            return eerr;
        }
        if (!empty)
        {
            return core::error::directory_not_empty;
        }
    }

    const core::error derr = delete_dir_match(match);
    if (derr != core::error::ok)
    {
        return derr;
    }
    if (clus != 0U)
    {
        const core::error fr = free_chain(clus);
        if (fr != core::error::ok)
        {
            return fr;
        }
    }
    return core::error::ok;
}

core::error fat_volume::rename(std::string_view old_path, std::string_view new_path) noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    if (m_fs.read_only)
    {
        return core::error::read_only;
    }
    uint32_t old_parent = 0U;
    std::string_view old_leaf;
    const core::error e1 = resolve_path(old_path, old_parent, old_leaf);
    if (e1 != core::error::ok || old_leaf.empty())
    {
        return e1 != core::error::ok ? e1 : core::error::invalid_argument;
    }

    uint32_t new_parent = 0U;
    std::string_view new_leaf;
    const core::error e2 = resolve_path(new_path, new_parent, new_leaf);
    if (e2 != core::error::ok || new_leaf.empty())
    {
        return e2 != core::error::ok ? e2 : core::error::invalid_argument;
    }

    if (!is_valid_vfat_name(old_leaf) || !is_valid_vfat_name(new_leaf))
    {
        return core::error::invalid_argument;
    }

    dir_match old_match{};
    const core::error ferr = find_in_dir_name(old_parent, old_leaf, old_match);
    if (ferr != core::error::ok)
    {
        return ferr;
    }

    const uint32_t clus = entry_start_cluster(old_match.entry, m_fs.type == fat_type::fat32);
    const uint32_t fsize = core::read_le32_unchecked(old_match.entry + k_dir_file_size);
    const uint8_t attr = old_match.entry[k_dir_attr];
    const bool is_dir = (attr & k_attr_directory) != 0U;

    // Prevent moving a directory into itself or any of its descendants (cycle / orphan subtree).
    if (is_dir && clus >= 2U && old_parent != new_parent)
    {
        uint32_t walk = new_parent;
        for (uint32_t depth = 0U; depth < 64U && walk >= 2U; ++depth)
        {
            if (walk == clus)
            {
                return core::error::invalid_argument;
            }
            if (m_fs.type == fat_type::fat32 && walk == m_fs.root_cluster)
            {
                break;
            }
            std::array<uint8_t, k_sector_size> sec{};
            if (read_sector(cluster_to_sector(walk), sec.data()) != core::error::ok)
            {
                return core::error::io_error;
            }
            if (sec[32] != '.' || sec[33] != '.')
            {
                break;
            }
            walk = entry_start_cluster(sec.data() + 32U, m_fs.type == fat_type::fat32);
        }
    }

    // If destination exists:
    // - Same entry with identical casing -> no-op.
    // - Same entry with different casing (case-only rename) -> fall through to rewrite casing.
    // - Different entry -> reject file/dir type mismatch, otherwise remove destination first.
    dir_match dst_match{};
    bool case_only_same_entry = false;
    if (find_in_dir_name(new_parent, new_leaf, dst_match) == core::error::ok)
    {
        if (dst_match.sector == old_match.sector && dst_match.offset == old_match.offset)
        {
            if (old_leaf == new_leaf)
            {
                return core::error::ok;
            }
            case_only_same_entry = true;
        }
        else
        {
            const bool dst_is_dir = (dst_match.entry[k_dir_attr] & k_attr_directory) != 0U;
            if (is_dir != dst_is_dir)
            {
                return is_dir ? core::error::not_a_directory : core::error::is_a_directory;
            }
            const core::error uerr = unlink(new_path);
            if (uerr != core::error::ok)
            {
                return uerr;
            }
        }
    }

    uint32_t new_sec = 0U;
    uint32_t new_off = 0U;
    dir_match new_match{};
    const core::error cerr = create_dir_entry(new_parent, new_leaf, attr, clus, fsize, new_sec,
                                              new_off, nullptr, &new_match);
    if (cerr != core::error::ok)
    {
        return cerr;
    }

    // Update ".." parent pointer when moving a directory to a different parent folder.
    bool updated_dotdot = false;
    const uint32_t old_dotdot_clus =
        (m_fs.type == fat_type::fat32 && old_parent == m_fs.root_cluster) ? 0U : old_parent;
    if (is_dir && clus >= 2U && old_parent != new_parent)
    {
        const uint32_t dir_sec_lba = cluster_to_sector(clus);
        const core::error rerr = read_sector(dir_sec_lba, m_sector_buf.data());
        if (rerr != core::error::ok)
        {
            (void)delete_dir_match(new_match);
            return rerr;
        }
        if (m_sector_buf[32] == '.' && m_sector_buf[33] == '.')
        {
            const uint32_t dotdot_clus =
                (m_fs.type == fat_type::fat32 && new_parent == m_fs.root_cluster) ? 0U : new_parent;
            set_entry_cluster(m_sector_buf.data() + 32U, dotdot_clus);
            const core::error werr = write_sector(dir_sec_lba, m_sector_buf.data());
            if (werr != core::error::ok)
            {
                (void)delete_dir_match(new_match);
                return werr;
            }
            updated_dotdot = true;
        }
    }

    const core::error derr = delete_dir_match(old_match);
    if (derr != core::error::ok)
    {
        if (updated_dotdot)
        {
            const uint32_t dir_sec_lba = cluster_to_sector(clus);
            if (read_sector(dir_sec_lba, m_sector_buf.data()) == core::error::ok &&
                m_sector_buf[32] == '.' && m_sector_buf[33] == '.')
            {
                set_entry_cluster(m_sector_buf.data() + 32U, old_dotdot_clus);
                (void)write_sector(dir_sec_lba, m_sector_buf.data());
            }
        }
        (void)delete_dir_match(new_match);
        return derr;
    }

    // Refresh any open file handles that cached old_match's directory entry location.
    for (uint32_t i = 0U; i < k_max_open_files; ++i)
    {
        if (m_fs.files[i].in_use && m_fs.files[i].dir_sector == old_match.sector &&
            m_fs.files[i].dir_offset == old_match.offset)
        {
            m_fs.files[i].dir_sector = new_sec;
            m_fs.files[i].dir_offset = new_off;
        }
    }
    (void)case_only_same_entry;
    return core::error::ok;
}

core::result<fs::backend_handle> fat_volume::opendir(std::string_view path) noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    uint32_t slot = UINT32_MAX;
    for (uint32_t i = 0U; i < k_max_open_dirs; ++i)
    {
        if (!m_fs.dirs[i].in_use)
        {
            slot = i;
            break;
        }
    }
    if (slot == UINT32_MAX)
    {
        return core::error::handle_exhausted;
    }

    uint32_t parent = 0U;
    std::string_view leaf;
    const core::error perr = resolve_path(path, parent, leaf);
    if (perr != core::error::ok)
    {
        return perr;
    }

    dir_handle& dh = m_fs.dirs[slot];
    dh = dir_handle{};

    if (leaf.empty())
    {
        if (m_fs.type == fat_type::fat16)
        {
            dh.is_fat16_root = true;
            dh.current_sector = m_fs.root_dir_start_sector;
            dh.sectors_remaining = m_fs.root_dir_sectors;
        }
        else
        {
            dh.current_cluster = m_fs.root_cluster;
        }
    }
    else
    {
        dir_match match{};
        const core::error ferr = find_in_dir_name(parent, leaf, match);
        if (ferr != core::error::ok)
        {
            return ferr;
        }
        if ((match.entry[k_dir_attr] & k_attr_directory) == 0U)
        {
            return core::error::not_a_directory;
        }
        dh.current_cluster = entry_start_cluster(match.entry, m_fs.type == fat_type::fat32);
    }

    dh.in_use = true;
    return fs::backend_handle{.id = slot};
}

core::result<bool> fat_volume::readdir(fs::backend_handle dir_h, fs::dir_entry& out) noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    if (dir_h.id >= k_max_open_dirs || !m_fs.dirs[dir_h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    dir_handle& dh = m_fs.dirs[dir_h.id];

    while (true)
    {
        uint32_t sec = 0U;
        if (dh.is_fat16_root)
        {
            if (dh.sectors_remaining == 0U)
            {
                return false;
            }
            sec = dh.current_sector;
        }
        else
        {
            if (!is_valid_cluster(dh.current_cluster))
            {
                return false;
            }
            sec = cluster_to_sector(dh.current_cluster) + dh.sector_in_cluster;
        }

        const core::error rerr = read_sector(sec, m_sector_buf.data());
        if (rerr != core::error::ok)
        {
            return rerr;
        }

        while (dh.entry_offset < k_sector_size)
        {
            const uint32_t cur_off = dh.entry_offset;
            const uint8_t* e = m_sector_buf.data() + cur_off;
            dh.entry_offset += k_dir_entry_size;
            if (e[0] == k_dir_end)
            {
                dh.sectors_remaining = 0U;
                dh.current_cluster = 0U;
                dh.lfn.active = false;
                return false;
            }
            if (e[0] == k_dir_free)
            {
                dh.lfn.active = false;
                continue;
            }
            if (e[k_dir_attr] == k_attr_lfn)
            {
                feed_lfn_entry(e, sec, cur_off, dh.lfn.active, dh.lfn.expected_ord, dh.lfn.checksum,
                               dh.lfn.slot_count, dh.lfn.buf, dh.lfn.max_len, nullptr, nullptr);
                continue;
            }
            if ((e[k_dir_attr] & k_attr_volume_id) != 0U)
            {
                dh.lfn.active = false;
                continue;
            }
            if ((e[0] == '.' && e[1] == ' ') || (e[0] == '.' && e[1] == '.' && e[2] == ' '))
            {
                dh.lfn.active = false;
                continue;
            }
            if (dh.lfn.active && dh.lfn.expected_ord == 0U && lfn_checksum(e) == dh.lfn.checksum)
            {
                std::size_t actual_len = 0U;
                while (actual_len < dh.lfn.max_len && dh.lfn.buf[actual_len] != '\0')
                {
                    ++actual_len;
                }
                (void)out.name.assign(std::string_view(dh.lfn.buf.data(), actual_len));
            }
            else
            {
                from_fat_83_name(e, out.name);
            }
            dh.lfn.active = false;
            const bool is_dir = (e[k_dir_attr] & k_attr_directory) != 0U;
            out.type = is_dir ? fs::file_type::directory : fs::file_type::regular;
            out.size = is_dir ? 0U : core::read_le32_unchecked(e + k_dir_file_size);
            return true;
        }

        dh.entry_offset = 0U;
        if (dh.is_fat16_root)
        {
            ++dh.current_sector;
            --dh.sectors_remaining;
        }
        else
        {
            ++dh.sector_in_cluster;
            if (dh.sector_in_cluster >= m_fs.sec_per_clus)
            {
                dh.sector_in_cluster = 0U;
                uint32_t next = 0U;
                const core::error ferr = fat_read(dh.current_cluster, next);
                if (ferr != core::error::ok)
                {
                    return ferr;
                }
                dh.current_cluster = is_eoc(next) ? 0U : next;
            }
        }
    }
}

core::error fat_volume::closedir(fs::backend_handle dir_h) noexcept
{
    if (!m_fs.mounted)
    {
        return core::error::not_mounted;
    }
    if (dir_h.id >= k_max_open_dirs || !m_fs.dirs[dir_h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    m_fs.dirs[dir_h.id].in_use = false;
    return core::error::ok;
}

} // namespace atlas::fat
