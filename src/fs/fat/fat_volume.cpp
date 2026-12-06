// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
// Salvaged and refactored from Elysium fs/src/fat.cpp into caller-owned atlas::fat::fat_volume.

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
    std::string_view ext = (dot == std::string_view::npos) ? std::string_view{} : name.substr(dot + 1U);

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
        .max_name_len = 12U,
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

core::error fat_volume::read_sector(uint32_t sector, uint8_t* buf) noexcept
{
    return m_dev.read_sectors(sector, 1U, std::span<uint8_t>(buf, k_sector_size));
}

core::error fat_volume::write_sector(uint32_t sector, const uint8_t* buf) noexcept
{
    return m_dev.write_sectors(sector, 1U, std::span<const uint8_t>(buf, k_sector_size));
}

core::error fat_volume::fat_read(uint32_t cluster, uint32_t& value) noexcept
{
    if (!is_valid_cluster(cluster))
    {
        return core::error::corrupt_metadata;
    }
    const uint32_t entry_size = (m_fs.type == fat_type::fat16) ? 2U : 4U;
    const uint32_t byte_off = cluster * entry_size;
    const uint32_t fat_sec = m_fs.fat_start_sector + (byte_off / k_sector_size);
    const uint32_t off_in_sec = byte_off % k_sector_size;

    const core::error err = read_sector(fat_sec, m_sector_buf.data());
    if (err != core::error::ok)
    {
        return err;
    }
    if (m_fs.type == fat_type::fat16)
    {
        value = core::read_le16_unchecked(m_sector_buf.data() + off_in_sec);
    }
    else
    {
        value = core::read_le32_unchecked(m_sector_buf.data() + off_in_sec) & k_fat32_mask;
    }
    return core::error::ok;
}

core::error fat_volume::fat_write(uint32_t cluster, uint32_t value) noexcept
{
    if (!is_valid_cluster(cluster))
    {
        return core::error::corrupt_metadata;
    }
    const uint32_t entry_size = (m_fs.type == fat_type::fat16) ? 2U : 4U;
    const uint32_t byte_off = cluster * entry_size;
    const uint32_t sec_off = byte_off / k_sector_size;
    const uint32_t off_in_sec = byte_off % k_sector_size;

    for (uint8_t f = 0U; f < m_fs.num_fats; ++f)
    {
        const uint32_t fat_sec =
            m_fs.fat_start_sector + (static_cast<uint32_t>(f) * m_fs.fat_size) + sec_off;
        const core::error rerr = read_sector(fat_sec, m_sector_buf.data());
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        if (m_fs.type == fat_type::fat16)
        {
            m_sector_buf[off_in_sec] = static_cast<uint8_t>(value & 0xFFU);
            m_sector_buf[off_in_sec + 1U] = static_cast<uint8_t>((value >> 8U) & 0xFFU);
        }
        else
        {
            // Preserve upper 4 reserved bits of FAT32 entry (FATGEN103 §4)
            const uint32_t existing = core::read_le32_unchecked(m_sector_buf.data() + off_in_sec);
            const uint32_t merged = (existing & 0xF0000000U) | (value & k_fat32_mask);
            m_sector_buf[off_in_sec] = static_cast<uint8_t>(merged & 0xFFU);
            m_sector_buf[off_in_sec + 1U] = static_cast<uint8_t>((merged >> 8U) & 0xFFU);
            m_sector_buf[off_in_sec + 2U] = static_cast<uint8_t>((merged >> 16U) & 0xFFU);
            m_sector_buf[off_in_sec + 3U] = static_cast<uint8_t>((merged >> 24U) & 0xFFU);
        }
        const core::error werr = write_sector(fat_sec, m_sector_buf.data());
        if (werr != core::error::ok)
        {
            return werr;
        }
    }
    return core::error::ok;
}

core::error fat_volume::alloc_cluster(uint32_t& out_cluster) noexcept
{
    const uint32_t entry_size = (m_fs.type == fat_type::fat16) ? 2U : 4U;
    const uint32_t entries_per_sec = k_sector_size / entry_size;
    const uint32_t max_cluster = m_fs.data_clusters + 2U;

    for (uint32_t c = 2U; c < max_cluster; )
    {
        const uint32_t sec_idx = c / entries_per_sec;
        const core::error rerr = read_sector(m_fs.fat_start_sector + sec_idx, m_sector_buf.data());
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        const uint32_t start_in_sec = c % entries_per_sec;
        for (uint32_t i = start_in_sec; i < entries_per_sec && c < max_cluster; ++i, ++c)
        {
            const uint32_t val =
                (m_fs.type == fat_type::fat16)
                    ? static_cast<uint32_t>(core::read_le16_unchecked(m_sector_buf.data() + (i * 2U)))
                    : (core::read_le32_unchecked(m_sector_buf.data() + (i * 4U)) & k_fat32_mask);
            if (val == 0U)
            {
                const uint32_t eoc = (m_fs.type == fat_type::fat16) ? k_fat16_eoc : k_fat32_eoc;
                const core::error werr = fat_write(c, eoc);
                if (werr != core::error::ok)
                {
                    return werr;
                }
                out_cluster = c;
                return core::error::ok;
            }
        }
    }
    return core::error::no_space;
}

core::error fat_volume::free_chain(uint32_t cluster) noexcept
{
    uint32_t cur = cluster;
    uint32_t steps = 0U;
    while (is_valid_cluster(cur))
    {
        if (++steps > m_fs.data_clusters)
        {
            return core::error::corrupt_metadata;
        }
        uint32_t next = 0U;
        const core::error rerr = fat_read(cur, next);
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        const core::error werr = fat_write(cur, 0U);
        if (werr != core::error::ok)
        {
            return werr;
        }
        if (is_eoc(next) || is_free_cluster(next))
        {
            break;
        }
        cur = next;
    }
    return core::error::ok;
}

core::error fat_volume::find_in_dir(uint32_t cluster,
                                    const uint8_t* fat_name,
                                    uint32_t& out_sector,
                                    uint32_t& out_offset,
                                    uint8_t* out_entry) noexcept
{
    auto scan_sector = [&](uint32_t sec, bool& end_reached) -> core::error {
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

core::error fat_volume::find_free_entry(uint32_t cluster,
                                        uint32_t& out_sector,
                                        uint32_t& out_offset) noexcept
{
    auto scan_sector = [&](uint32_t sec) -> core::error {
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
            return werr;
        }
    }
    const core::error lerr = fat_write(prev, new_clus);
    if (lerr != core::error::ok)
    {
        return lerr;
    }
    out_sector = base_sec;
    out_offset = 0U;
    return core::error::ok;
}

core::error fat_volume::write_dir_entry(uint32_t sector,
                                        uint32_t offset,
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

core::error fat_volume::resolve_path(std::string_view path,
                                     uint32_t& parent_cluster,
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
        uint8_t fat_name[11];
        if (!to_fat_83_name(comp, fat_name))
        {
            return core::error::invalid_argument;
        }
        uint32_t sec = 0U;
        uint32_t off = 0U;
        uint8_t entry[k_dir_entry_size];
        const core::error ferr = find_in_dir(cur_dir, fat_name, sec, off, entry);
        if (ferr != core::error::ok)
        {
            return ferr;
        }
        if ((entry[k_dir_attr] & k_attr_directory) == 0U)
        {
            return core::error::not_a_directory;
        }
        cur_dir = entry_start_cluster(entry, m_fs.type == fat_type::fat32);
        pos = slash + 1U;
    }
}

core::error fat_volume::update_dir_entry_size(const file_handle& fh) noexcept
{
    const core::error rerr = read_sector(fh.dir_sector, m_sector_buf.data());
    if (rerr != core::error::ok)
    {
        return rerr;
    }
    uint8_t* e = m_sector_buf.data() + fh.dir_offset;
    set_entry_cluster(e, fh.start_cluster);
    set_entry_size(e, fh.size);
    return write_sector(fh.dir_sector, m_sector_buf.data());
}

core::error fat_volume::follow_chain(uint32_t start_cluster,
                                     uint32_t target_offset,
                                     uint32_t& out_cluster,
                                     uint32_t& out_cluster_offset) noexcept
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

    m_fs = state{};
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
    }
    else
    {
        m_fs.type = fat_type::fat32;
        m_fs.root_cluster = core::read_le32_unchecked(m_sector_buf.data() + k_bpb_root_clus32);
        if (!is_valid_cluster(m_fs.root_cluster))
        {
            return core::error::corrupt_metadata;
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
    for (file_handle& fh : m_fs.files)
    {
        if (fh.in_use && fh.dirty)
        {
            (void)update_dir_entry_size(fh);
            fh.dirty = false;
        }
        fh.in_use = false;
    }
    for (dir_handle& dh : m_fs.dirs)
    {
        dh.in_use = false;
    }
    if (m_fs.type == fat_type::fat32 && !m_fs.read_only && m_fs.resvd_sec_cnt > 1U)
    {
        // FATGEN103 §5: Set FSInfo FSI_Free_Count & FSI_Nxt_Free to 0xFFFFFFFF (unknown)
        if (read_sector(1U, m_sector_buf.data()) == core::error::ok &&
            core::read_le32_unchecked(m_sector_buf.data()) == 0x41615252U &&
            core::read_le32_unchecked(m_sector_buf.data() + 484U) == 0x61417272U)
        {
            (void)core::store_le32(m_sector_buf, 488U, 0xFFFFFFFFU);
            (void)core::store_le32(m_sector_buf, 492U, 0xFFFFFFFFU);
            (void)write_sector(1U, m_sector_buf.data());
        }
    }
    const core::error serr = m_dev.sync();
    m_fs.mounted = false;
    return serr;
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

    const uint32_t total_sec =
        (bi.sector_count > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : static_cast<uint32_t>(bi.sector_count);

    // Choose FAT16 for <= 64 MiB (131072 sectors), FAT32 above (FATGEN103)
    const bool use_fat32 = (total_sec >= 131072U);
    const uint8_t spc = use_fat32 ? 8U : ((total_sec >= 32768U) ? 4U : 1U);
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
    m_sector_buf[21] = 0xF8U; // media descriptor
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
        (void)core::store_le32(m_sector_buf, 492U, 0xFFFFFFFFU);
        m_sector_buf[510] = 0x55U;
        m_sector_buf[511] = 0xAAU;
        if (write_sector(1U, m_sector_buf.data()) != core::error::ok)
        {
            return core::error::io_error;
        }
    }

    // Zero FATs + root directory
    m_sector_buf.fill(0U);
    const uint32_t data_start = rsvd + (static_cast<uint32_t>(nfats) * fat_sz) + root_secs;
    const uint32_t clear_end = use_fat32 ? (data_start + spc) : data_start;
    for (uint32_t s = rsvd; s < clear_end; ++s)
    {
        if (write_sector(s, m_sector_buf.data()) != core::error::ok)
        {
            return core::error::io_error;
        }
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
    const uint32_t entry_size = (m_fs.type == fat_type::fat16) ? 2U : 4U;
    const uint32_t entries_per_sec = k_sector_size / entry_size;
    const uint32_t max_cluster = m_fs.data_clusters + 2U;
    uint64_t free_clusters = 0U;

    for (uint32_t c = 2U; c < max_cluster; )
    {
        const uint32_t sec_idx = c / entries_per_sec;
        const core::error rerr = read_sector(m_fs.fat_start_sector + sec_idx, m_sector_buf.data());
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        const uint32_t start_in_sec = c % entries_per_sec;
        for (uint32_t i = start_in_sec; i < entries_per_sec && c < max_cluster; ++i, ++c)
        {
            const uint32_t val =
                (m_fs.type == fat_type::fat16)
                    ? static_cast<uint32_t>(core::read_le16_unchecked(m_sector_buf.data() + (i * 2U)))
                    : (core::read_le32_unchecked(m_sector_buf.data() + (i * 4U)) & k_fat32_mask);
            if (val == 0U)
            {
                ++free_clusters;
            }
        }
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

    uint8_t fat_name[11];
    if (!to_fat_83_name(leaf, fat_name))
    {
        return core::error::invalid_argument;
    }
    uint32_t sec = 0U;
    uint32_t off = 0U;
    uint8_t entry[k_dir_entry_size];
    const core::error ferr = find_in_dir(parent, fat_name, sec, off, entry);
    if (ferr != core::error::ok)
    {
        return ferr;
    }
    const bool is_dir = (entry[k_dir_attr] & k_attr_directory) != 0U;
    return fs::file_status{
        .type = is_dir ? fs::file_type::directory : fs::file_type::regular,
        .size = is_dir ? 0U : core::read_le32_unchecked(entry + k_dir_file_size),
        .mtime_unix_s = 0U,
        .permissions = is_dir ? 0755U : ((entry[k_dir_attr] & k_attr_read_only) != 0U ? 0444U : 0644U),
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

    uint8_t fat_name[11];
    if (!to_fat_83_name(leaf, fat_name))
    {
        return core::error::invalid_argument;
    }

    uint32_t dir_sec = 0U;
    uint32_t dir_off = 0U;
    uint8_t entry[k_dir_entry_size]{};
    const core::error ferr = find_in_dir(parent, fat_name, dir_sec, dir_off, entry);

    if (ferr == core::error::ok)
    {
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
        const core::error ff_err = find_free_entry(parent, dir_sec, dir_off);
        if (ff_err != core::error::ok)
        {
            return ff_err;
        }
        std::memset(entry, 0, sizeof(entry));
        std::memcpy(entry, fat_name, 11U);
        entry[k_dir_attr] = k_attr_archive;
        entry[16] = 0x21U; // DIR_CrtDate = 1980-01-01
        entry[18] = 0x21U; // DIR_LstAccDate
        entry[24] = 0x21U; // DIR_WrtDate
        const core::error werr = write_dir_entry(dir_sec, dir_off, entry);
        if (werr != core::error::ok)
        {
            return werr;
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
    fh.dir_sector = dir_sec;
    fh.dir_offset = dir_off;

    if (fs::has_flag(flags, fs::open_flags::truncate))
    {
        if (fh.start_cluster != 0U)
        {
            const core::error fr_err = free_chain(fh.start_cluster);
            if (fr_err != core::error::ok)
            {
                fh.in_use = false;
                return fr_err;
            }
        }
        fh.start_cluster = 0U;
        fh.current_cluster = 0U;
        fh.cluster_offset = 0U;
        fh.position = 0U;
        fh.size = 0U;
        fh.dirty = true;
        const core::error uerr = update_dir_entry_size(fh);
        if (uerr != core::error::ok)
        {
            fh.in_use = false;
            return uerr;
        }
        fh.dirty = false;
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
    core::error err = core::error::ok;
    if (fh.dirty)
    {
        err = update_dir_entry_size(fh);
        fh.dirty = false;
    }
    fh.in_use = false;
    return err;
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
    const uint32_t to_read =
        (out.size() < avail) ? static_cast<uint32_t>(out.size()) : avail;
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
        const uint32_t sec = cluster_to_sector(fh.current_cluster) + sec_in_clus;
        const uint32_t chunk_sec = k_sector_size - off_in_sec;
        const uint32_t rem = to_read - done;
        const uint32_t chunk = (chunk_sec < rem) ? chunk_sec : rem;

        const core::error rerr = read_sector(sec, m_sector_buf.data());
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        std::memcpy(out.data() + done, m_sector_buf.data() + off_in_sec, chunk);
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
                return done > 0U ? core::result<std::size_t>{done} : core::result<std::size_t>{aerr};
            }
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
                return ferr;
            }
            if (is_eoc(next))
            {
                uint32_t new_c = 0U;
                const core::error aerr = alloc_cluster(new_c);
                if (aerr != core::error::ok)
                {
                    return done > 0U ? core::result<std::size_t>{done}
                                     : core::result<std::size_t>{aerr};
                }
                const core::error lerr = fat_write(fh.current_cluster, new_c);
                if (lerr != core::error::ok)
                {
                    return lerr;
                }
                next = new_c;
            }
            fh.current_cluster = next;
            fh.cluster_offset = 0U;
        }

        const uint32_t sec_in_clus = fh.cluster_offset / k_sector_size;
        const uint32_t off_in_sec = fh.cluster_offset % k_sector_size;
        const uint32_t sec = cluster_to_sector(fh.current_cluster) + sec_in_clus;
        const uint32_t chunk_sec = k_sector_size - off_in_sec;
        const uint32_t rem = total - done;
        const uint32_t chunk = (chunk_sec < rem) ? chunk_sec : rem;

        if (off_in_sec != 0U || chunk < k_sector_size)
        {
            const core::error rerr = read_sector(sec, m_sector_buf.data());
            if (rerr != core::error::ok)
            {
                return rerr;
            }
        }
        std::memcpy(m_sector_buf.data() + off_in_sec, data.data() + done, chunk);
        const core::error werr = write_sector(sec, m_sector_buf.data());
        if (werr != core::error::ok)
        {
            return werr;
        }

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

core::result<uint64_t> fat_volume::seek(fs::backend_handle h,
                                        int64_t offset,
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
    const core::error ferr =
        follow_chain(fh.start_cluster, new_pos, fh.current_cluster, fh.cluster_offset);
    if (ferr != core::error::ok)
    {
        return ferr;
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
        if (fh.start_cluster != 0U)
        {
            const core::error fr = free_chain(fh.start_cluster);
            if (fr != core::error::ok)
            {
                return fr;
            }
        }
        fh.start_cluster = 0U;
        fh.current_cluster = 0U;
        fh.cluster_offset = 0U;
        fh.position = 0U;
        fh.size = 0U;
    }
    else if (target < fh.size)
    {
        uint32_t last_clus = 0U;
        uint32_t off_in_clus = 0U;
        const core::error fc =
            follow_chain(fh.start_cluster, target - 1U, last_clus, off_in_clus);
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
        fh.size = target;
        if (fh.position > target)
        {
            fh.position = target;
            (void)follow_chain(fh.start_cluster, fh.position, fh.current_cluster, fh.cluster_offset);
        }
    }
    else if (target > fh.size)
    {
        // Zero-extend file
        const uint32_t saved_pos = fh.position;
        (void)follow_chain(fh.start_cluster, fh.size, fh.current_cluster, fh.cluster_offset);
        fh.position = fh.size;
        std::array<uint8_t, 64U> zeros{};
        while (fh.size < target)
        {
            const uint32_t rem = target - fh.size;
            const uint32_t chunk = (rem < zeros.size()) ? rem : static_cast<uint32_t>(zeros.size());
            auto wres = write(h, std::span<const uint8_t>(zeros.data(), chunk));
            if (!wres.has_value())
            {
                return wres.err();
            }
        }
        fh.position = saved_pos;
        (void)follow_chain(fh.start_cluster, fh.position, fh.current_cluster, fh.cluster_offset);
    }

    fh.dirty = false;
    return update_dir_entry_size(fh);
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
    uint8_t fat_name[11];
    if (!to_fat_83_name(leaf, fat_name))
    {
        return core::error::invalid_argument;
    }

    uint32_t dummy_sec = 0U;
    uint32_t dummy_off = 0U;
    if (find_in_dir(parent, fat_name, dummy_sec, dummy_off, nullptr) == core::error::ok)
    {
        return core::error::already_exists;
    }

    uint32_t dir_sec = 0U;
    uint32_t dir_off = 0U;
    const core::error ff = find_free_entry(parent, dir_sec, dir_off);
    if (ff != core::error::ok)
    {
        return ff;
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
    set_entry_cluster(dot, new_clus);

    uint8_t* dotdot = m_sector_buf.data() + k_dir_entry_size;
    std::memset(dotdot, ' ', 11U);
    dotdot[0] = '.';
    dotdot[1] = '.';
    dotdot[k_dir_attr] = k_attr_directory;
    const uint32_t dotdot_clus =
        (m_fs.type == fat_type::fat32 && parent == m_fs.root_cluster) ? 0U : parent;
    set_entry_cluster(dotdot, dotdot_clus);

    const uint32_t base_sec = cluster_to_sector(new_clus);
    const core::error w0 = write_sector(base_sec, m_sector_buf.data());
    if (w0 != core::error::ok)
    {
        return w0;
    }
    m_sector_buf.fill(0U);
    for (uint32_t s = 1U; s < m_fs.sec_per_clus; ++s)
    {
        const core::error ws = write_sector(base_sec + s, m_sector_buf.data());
        if (ws != core::error::ok)
        {
            return ws;
        }
    }

    uint8_t entry[k_dir_entry_size]{};
    std::memcpy(entry, fat_name, 11U);
    entry[k_dir_attr] = k_attr_directory;
    set_entry_cluster(entry, new_clus);
    return write_dir_entry(dir_sec, dir_off, entry);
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
    uint8_t fat_name[11];
    if (!to_fat_83_name(leaf, fat_name))
    {
        return core::error::invalid_argument;
    }

    uint32_t sec = 0U;
    uint32_t off = 0U;
    uint8_t entry[k_dir_entry_size];
    const core::error ferr = find_in_dir(parent, fat_name, sec, off, entry);
    if (ferr != core::error::ok)
    {
        return ferr;
    }

    const uint32_t clus = entry_start_cluster(entry, m_fs.type == fat_type::fat32);
    if ((entry[k_dir_attr] & k_attr_directory) != 0U)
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

    if (clus != 0U)
    {
        const core::error fr = free_chain(clus);
        if (fr != core::error::ok)
        {
            return fr;
        }
    }
    entry[0] = k_dir_free;
    return write_dir_entry(sec, off, entry);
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

    uint8_t old_name[11];
    uint8_t new_name[11];
    if (!to_fat_83_name(old_leaf, old_name) || !to_fat_83_name(new_leaf, new_name))
    {
        return core::error::invalid_argument;
    }

    uint32_t old_sec = 0U;
    uint32_t old_off = 0U;
    uint8_t entry[k_dir_entry_size];
    const core::error ferr = find_in_dir(old_parent, old_name, old_sec, old_off, entry);
    if (ferr != core::error::ok)
    {
        return ferr;
    }

    // If destination exists, remove it first if it's a file (POSIX rename semantics)
    uint32_t dst_sec = 0U;
    uint32_t dst_off = 0U;
    uint8_t dst_entry[k_dir_entry_size];
    if (find_in_dir(new_parent, new_name, dst_sec, dst_off, dst_entry) == core::error::ok)
    {
        if (dst_sec == old_sec && dst_off == old_off)
        {
            return core::error::ok;
        }
        const core::error uerr = unlink(new_path);
        if (uerr != core::error::ok)
        {
            return uerr;
        }
    }

    uint32_t free_sec = 0U;
    uint32_t free_off = 0U;
    const core::error ff = find_free_entry(new_parent, free_sec, free_off);
    if (ff != core::error::ok)
    {
        return ff;
    }

    uint8_t new_entry[k_dir_entry_size];
    std::memcpy(new_entry, entry, k_dir_entry_size);
    std::memcpy(new_entry, new_name, 11U);
    const core::error wnew = write_dir_entry(free_sec, free_off, new_entry);
    if (wnew != core::error::ok)
    {
        return wnew;
    }

    entry[0] = k_dir_free;
    return write_dir_entry(old_sec, old_off, entry);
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
        uint8_t fat_name[11];
        if (!to_fat_83_name(leaf, fat_name))
        {
            return core::error::invalid_argument;
        }
        uint32_t sec = 0U;
        uint32_t off = 0U;
        uint8_t entry[k_dir_entry_size];
        const core::error ferr = find_in_dir(parent, fat_name, sec, off, entry);
        if (ferr != core::error::ok)
        {
            return ferr;
        }
        if ((entry[k_dir_attr] & k_attr_directory) == 0U)
        {
            return core::error::not_a_directory;
        }
        dh.current_cluster = entry_start_cluster(entry, m_fs.type == fat_type::fat32);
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
            const uint8_t* e = m_sector_buf.data() + dh.entry_offset;
            dh.entry_offset += k_dir_entry_size;
            if (e[0] == k_dir_end)
            {
                dh.sectors_remaining = 0U;
                dh.current_cluster = 0U;
                return false;
            }
            if (e[0] == k_dir_free || e[k_dir_attr] == k_attr_lfn ||
                (e[k_dir_attr] & k_attr_volume_id) != 0U)
            {
                continue;
            }
            if ((e[0] == '.' && e[1] == ' ') || (e[0] == '.' && e[1] == '.' && e[2] == ' '))
            {
                continue;
            }
            from_fat_83_name(e, out.name);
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
