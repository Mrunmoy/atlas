// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

// Minimal FAT16/32 filesystem driver.
//
// Reads/writes FAT boot sector, FAT table, directory entries, and data
// clusters. Supports FAT16 and FAT32 with 512-byte sectors.
//
// No heap allocation. All state is in static structures sized by k_max_open_files.
// No exceptions, no RTTI. Suitable for kernel-mode use.

#include "fs/fat.hpp"

#include <cstring>

namespace elysium
{
namespace fs
{
// ── file-local ───────────────────────────────────────────────
namespace
{
// FAT boot sector (BPB) layout -- offsets into the first 512-byte sector
constexpr std::uint32_t k_bpb_bytes_per_sec = 11;
constexpr std::uint32_t k_bpb_sec_per_clus = 13;
constexpr std::uint32_t k_bpb_resvd_sec_cnt = 14;
constexpr std::uint32_t k_bpb_num_fats = 16;
constexpr std::uint32_t k_bpb_root_ent_cnt = 17;
constexpr std::uint32_t k_bpb_tot_sec16 = 19;
constexpr std::uint32_t k_bpb_fat_sz16 = 22;
constexpr std::uint32_t k_bpb_tot_sec32 = 32;
constexpr std::uint32_t k_bpb_fat_sz32 = 36;
constexpr std::uint32_t k_bpb_root_clus32 = 44;
constexpr std::uint32_t k_bpb_sig510 = 510;

// FAT directory entry layout -- 32 bytes per entry
constexpr std::uint32_t k_dir_entry_size = 32;
constexpr std::uint32_t k_dir_name = 0;
constexpr std::uint32_t k_dir_attr = 11;
constexpr std::uint32_t k_dir_fst_clus_hi = 20;
constexpr std::uint32_t k_dir_fst_clus_lo = 26;
constexpr std::uint32_t k_dir_file_size = 28;

// FAT special values
constexpr std::uint32_t k_fat16_eoc_min = 0xFFF8;
constexpr std::uint32_t k_fat32_eoc_min = 0x0FFFFFF8;
constexpr std::uint32_t k_fat32_mask = 0x0FFFFFFF;
constexpr std::uint32_t k_fat16_free = 0x0000;
constexpr std::uint32_t k_fat32_free = 0x00000000;
constexpr std::uint32_t k_fat16_eoc = 0xFFFF;
constexpr std::uint32_t k_fat32_eoc = 0x0FFFFFFF;

// Directory entry markers
constexpr std::uint8_t k_dir_free = 0xE5;
constexpr std::uint8_t k_dir_end = 0x00;

enum class fat_type : std::uint8_t
{
    unknown = 0,
    fat16 = 1,
    fat32 = 2,
};

struct file_handle
{
    bool in_use;
    std::uint32_t flags;
    std::uint32_t start_cluster;   // First cluster of the file
    std::uint32_t current_cluster; // Current cluster being read/written
    std::uint32_t cluster_offset;  // Byte offset within current cluster
    std::uint32_t position;        // Absolute byte position in file
    std::uint32_t size;            // File size in bytes
    std::uint32_t dir_sector;      // Sector containing the directory entry
    std::uint32_t dir_offset;      // Byte offset of dir entry within sector
    bool dirty;                    // Data was written, needs flush
    bool is_dir;                   // Is this a directory?
};

struct fat_state
{
    block_device* dev;
    bool mounted;
    fat_type type;

    // BPB fields
    std::uint16_t bytes_per_sec;
    std::uint8_t sec_per_clus;
    std::uint16_t resvd_sec_cnt;
    std::uint8_t num_fats;
    std::uint16_t root_ent_cnt; // FAT16 only
    std::uint32_t total_sectors;
    std::uint32_t fat_size;     // Sectors per FAT
    std::uint32_t root_cluster; // FAT32 root dir cluster

    // Derived
    std::uint32_t fat_start_sector;
    std::uint32_t root_dir_start_sector; // FAT16 only
    std::uint32_t root_dir_sectors;      // FAT16 only
    std::uint32_t data_start_sector;
    std::uint32_t data_clusters;
    std::uint32_t cluster_size; // bytes per cluster

    // Open files
    file_handle files[k_max_open_files];
};

fat_state g_fs;

// Scratch sector buffer (statically allocated)
alignas(4) std::uint8_t g_sector_buf[k_sector_size];

bool is_power_of_two(std::uint32_t value)
{
    return value != 0 && (value & (value - 1)) == 0;
}

bool is_valid_cluster(std::uint32_t cluster)
{
    return cluster >= 2 && cluster < g_fs.data_clusters + 2;
}

bool is_legal_fat83_char(char c)
{
    const unsigned char uc = static_cast<unsigned char>(c);
    if (uc < 0x20)
    {
        return false;
    }

    switch (c)
    {
        case '+':
        case '=':
        case '[':
        case ']':
        case '|':
        case ';':
        case ':':
        case '"':
        case '<':
        case '>':
        case ',':
        case '*':
        case '?': return false;
        default: return true;
    }
}

// Helper: read a uint16 from buffer (little-endian)
std::uint16_t read_u16(const std::uint8_t* buf, std::uint32_t offset)
{
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(buf[offset]) |
                                      (static_cast<std::uint16_t>(buf[offset + 1]) << 8));
}

// Helper: read a uint32 from buffer (little-endian)
std::uint32_t read_u32(const std::uint8_t* buf, std::uint32_t offset)
{
    return static_cast<std::uint32_t>(buf[offset]) |
           (static_cast<std::uint32_t>(buf[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(buf[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(buf[offset + 3]) << 24);
}

// Helper: write uint16 to buffer (little-endian)
void write_u16(std::uint8_t* buf, std::uint32_t offset, std::uint16_t val)
{
    buf[offset] = static_cast<std::uint8_t>(val & 0xFF);
    buf[offset + 1] = static_cast<std::uint8_t>((val >> 8) & 0xFF);
}

// Helper: write uint32 to buffer (little-endian)
void write_u32(std::uint8_t* buf, std::uint32_t offset, std::uint32_t val)
{
    buf[offset] = static_cast<std::uint8_t>(val & 0xFF);
    buf[offset + 1] = static_cast<std::uint8_t>((val >> 8) & 0xFF);
    buf[offset + 2] = static_cast<std::uint8_t>((val >> 16) & 0xFF);
    buf[offset + 3] = static_cast<std::uint8_t>((val >> 24) & 0xFF);
}

// Read one sector via block device
std::int32_t read_sector(std::uint32_t sector, std::uint8_t* buf)
{
    if (g_fs.dev == nullptr || g_fs.dev->read == nullptr)
    {
        return k_fs_err_io;
    }
    return g_fs.dev->read(sector, buf, 1);
}

// Write one sector via block device
std::int32_t write_sector(std::uint32_t sector, const std::uint8_t* buf)
{
    if (g_fs.dev == nullptr || g_fs.dev->write == nullptr)
    {
        return k_fs_err_io;
    }
    return g_fs.dev->write(sector, buf, 1);
}

// Convert cluster number to first sector number
std::uint32_t cluster_to_sector(std::uint32_t cluster)
{
    return g_fs.data_start_sector + (cluster - 2) * g_fs.sec_per_clus;
}

// Read a FAT entry for the given cluster
std::int32_t fat_read(std::uint32_t cluster, std::uint32_t* value)
{
    std::uint32_t fat_offset;
    std::uint32_t fat_sector;
    std::uint32_t ent_offset;

    if (g_fs.type == fat_type::fat16)
    {
        fat_offset = cluster * 2;
        fat_sector = g_fs.fat_start_sector + (fat_offset / k_sector_size);
        ent_offset = fat_offset % k_sector_size;

        std::int32_t rc = read_sector(fat_sector, g_sector_buf);
        if (rc != 0)
        {
            return k_fs_err_io;
        }

        *value = read_u16(g_sector_buf, ent_offset);
    }
    else
    {
        fat_offset = cluster * 4;
        fat_sector = g_fs.fat_start_sector + (fat_offset / k_sector_size);
        ent_offset = fat_offset % k_sector_size;

        std::int32_t rc = read_sector(fat_sector, g_sector_buf);
        if (rc != 0)
        {
            return k_fs_err_io;
        }

        *value = read_u32(g_sector_buf, ent_offset) & k_fat32_mask;
    }

    return k_fs_ok;
}

// Write a FAT entry for the given cluster (updates all copies)
std::int32_t fat_write(std::uint32_t cluster, std::uint32_t value)
{
    for (std::uint8_t fat = 0; fat < g_fs.num_fats; ++fat)
    {
        std::uint32_t fat_base = g_fs.fat_start_sector + fat * g_fs.fat_size;
        std::uint32_t fat_offset;
        std::uint32_t fat_sector;
        std::uint32_t ent_offset;

        if (g_fs.type == fat_type::fat16)
        {
            fat_offset = cluster * 2;
            fat_sector = fat_base + (fat_offset / k_sector_size);
            ent_offset = fat_offset % k_sector_size;

            std::int32_t rc = read_sector(fat_sector, g_sector_buf);
            if (rc != 0)
            {
                return k_fs_err_io;
            }

            write_u16(g_sector_buf, ent_offset, static_cast<std::uint16_t>(value));

            rc = write_sector(fat_sector, g_sector_buf);
            if (rc != 0)
            {
                return k_fs_err_io;
            }
        }
        else
        {
            fat_offset = cluster * 4;
            fat_sector = fat_base + (fat_offset / k_sector_size);
            ent_offset = fat_offset % k_sector_size;

            std::int32_t rc = read_sector(fat_sector, g_sector_buf);
            if (rc != 0)
            {
                return k_fs_err_io;
            }

            // Preserve upper 4 bits
            std::uint32_t existing = read_u32(g_sector_buf, ent_offset);
            existing = (existing & 0xF0000000) | (value & k_fat32_mask);
            write_u32(g_sector_buf, ent_offset, existing);

            rc = write_sector(fat_sector, g_sector_buf);
            if (rc != 0)
            {
                return k_fs_err_io;
            }
        }
    }

    return k_fs_ok;
}

// Check if a FAT value is end-of-chain
bool is_eoc(std::uint32_t value)
{
    if (g_fs.type == fat_type::fat16)
    {
        return value >= k_fat16_eoc_min;
    }
    return (value & k_fat32_mask) >= k_fat32_eoc_min;
}

// Check if a FAT value is free
bool is_free(std::uint32_t value)
{
    if (g_fs.type == fat_type::fat16)
    {
        return value == k_fat16_free;
    }
    return (value & k_fat32_mask) == k_fat32_free;
}

// Allocate a free cluster. Returns cluster number or 0 on failure.
std::uint32_t allocate_cluster()
{
    // Start searching from cluster 2
    for (std::uint32_t c = 2; c < g_fs.data_clusters + 2; ++c)
    {
        std::uint32_t val = 0;
        if (fat_read(c, &val) != k_fs_ok)
        {
            return 0;
        }
        if (is_free(val))
        {
            // Mark as end of chain
            std::uint32_t eoc = (g_fs.type == fat_type::fat16) ? k_fat16_eoc : k_fat32_eoc;
            if (fat_write(c, eoc) != k_fs_ok)
            {
                return 0;
            }

            // Zero the cluster data using the static sector buffer; avoid
            // a 512-byte local in service-thread call paths.
            std::memset(g_sector_buf, 0, k_sector_size);
            std::uint32_t start_sec = cluster_to_sector(c);
            for (std::uint32_t s = 0; s < g_fs.sec_per_clus; ++s)
            {
                if (write_sector(start_sec + s, g_sector_buf) != 0)
                {
                    return 0;
                }
            }

            return c;
        }
    }
    return 0; // Disk full
}

// Extend a cluster chain by one cluster. Returns new cluster or 0.
std::uint32_t extend_chain(std::uint32_t last_cluster)
{
    std::uint32_t new_clus = allocate_cluster();
    if (new_clus == 0)
    {
        return 0;
    }

    // Link last_cluster -> new_clus
    if (fat_write(last_cluster, new_clus) != k_fs_ok)
    {
        return 0;
    }

    return new_clus;
}

// Free a cluster chain starting at 'cluster'
std::int32_t free_chain(std::uint32_t cluster)
{
    std::uint32_t hops = 0;
    while (cluster >= 2 && !is_eoc(cluster))
    {
        if (!is_valid_cluster(cluster) || ++hops > g_fs.data_clusters)
        {
            return k_fs_err_corrupt;
        }

        std::uint32_t next = 0;
        std::int32_t rc = fat_read(cluster, &next);
        if (rc != k_fs_ok)
        {
            return rc;
        }

        std::uint32_t free_val = (g_fs.type == fat_type::fat16) ? k_fat16_free : k_fat32_free;
        rc = fat_write(cluster, free_val);
        if (rc != k_fs_ok)
        {
            return rc;
        }

        if (!is_eoc(next) && !is_valid_cluster(next))
        {
            return k_fs_err_corrupt;
        }

        cluster = next;
    }
    return k_fs_ok;
}

// Convert a filename component to 8.3 format (space-padded, uppercase)
// Returns false if the name is invalid
bool name_to_fat83(const char* name, std::uint32_t name_len, std::uint8_t* out)
{
    for (std::uint32_t i = 0; i < 11; ++i)
    {
        out[i] = static_cast<std::uint8_t>(' ');
    }

    // Find the dot
    std::uint32_t dot_pos = name_len;
    for (std::uint32_t i = 0; i < name_len; ++i)
    {
        if (name[i] == '.')
        {
            dot_pos = i;
            break;
        }
    }

    // Base name (must be 1..8 chars)
    if (dot_pos == 0 || dot_pos > 8)
    {
        return false;
    }
    std::uint32_t base_len = dot_pos;

    for (std::uint32_t i = 0; i < base_len; ++i)
    {
        char c = name[i];
        if (c >= 'a' && c <= 'z')
        {
            c = static_cast<char>(c - 32); // toupper
        }
        if (!is_legal_fat83_char(c))
        {
            return false;
        }
        out[i] = static_cast<std::uint8_t>(c);
    }

    // Extension (up to 3 chars)
    if (dot_pos < name_len)
    {
        std::uint32_t ext_start = dot_pos + 1;
        std::uint32_t ext_len = name_len - ext_start;
        if (ext_len > 3)
        {
            return false;
        }
        for (std::uint32_t i = 0; i < ext_len; ++i)
        {
            char c = name[ext_start + i];
            if (c >= 'a' && c <= 'z')
            {
                c = static_cast<char>(c - 32);
            }
            if (!is_legal_fat83_char(c))
            {
                return false;
            }
            out[8 + i] = static_cast<std::uint8_t>(c);
        }
    }

    return true;
}

// Compare an 11-byte FAT name with a directory entry
bool name_match(const std::uint8_t* fat_name, const std::uint8_t* dir_entry)
{
    return std::memcmp(fat_name, dir_entry + k_dir_name, 11) == 0;
}

// Search a directory (cluster chain) for an entry matching fat_name.
// Returns k_fs_ok and fills output parameters if found.
// For FAT16 root dir, 'cluster' should be 0 (uses root_dir_start_sector).
//
// All output parameters are nullable -- pass nullptr to skip any value.
// fat_name must be a valid 11-byte FAT 8.3 name (non-null).
std::int32_t find_in_dir(std::uint32_t cluster, const std::uint8_t* fat_name,
                         std::uint32_t* out_sector, std::uint32_t* out_offset,
                         std::uint8_t* out_attr, std::uint32_t* out_start_clus,
                         std::uint32_t* out_file_size)
{
    // FAT16 root directory: fixed location, fixed size
    if (g_fs.type == fat_type::fat16 && cluster == 0)
    {
        for (std::uint32_t s = 0; s < g_fs.root_dir_sectors; ++s)
        {
            std::int32_t rc = read_sector(g_fs.root_dir_start_sector + s, g_sector_buf);
            if (rc != 0)
            {
                return k_fs_err_io;
            }

            for (std::uint32_t off = 0; off < k_sector_size; off += k_dir_entry_size)
            {
                if (g_sector_buf[off] == k_dir_end)
                {
                    return k_fs_err_not_found;
                }
                if (g_sector_buf[off] == k_dir_free)
                {
                    continue;
                }
                // Skip LFN and volume label entries
                std::uint8_t attr = g_sector_buf[off + k_dir_attr];
                if (attr == 0x0F || (attr & k_attr_volume_id))
                {
                    continue;
                }

                if (name_match(fat_name, &g_sector_buf[off]))
                {
                    if (out_sector != nullptr)
                        *out_sector = g_fs.root_dir_start_sector + s;
                    if (out_offset != nullptr)
                        *out_offset = off;
                    if (out_attr != nullptr)
                        *out_attr = attr;
                    if (out_start_clus != nullptr)
                    {
                        *out_start_clus = static_cast<std::uint32_t>(
                                              read_u16(g_sector_buf, off + k_dir_fst_clus_hi))
                                              << 16 |
                                          read_u16(g_sector_buf, off + k_dir_fst_clus_lo);
                    }
                    if (out_file_size != nullptr)
                    {
                        *out_file_size = read_u32(g_sector_buf, off + k_dir_file_size);
                    }
                    return k_fs_ok;
                }
            }
        }
        return k_fs_err_not_found;
    }

    // Cluster-chain directory (FAT32 root or any subdirectory)
    std::uint32_t cur_clus = cluster;
    while (cur_clus >= 2 && !is_eoc(cur_clus))
    {
        std::uint32_t start_sec = cluster_to_sector(cur_clus);
        for (std::uint32_t s = 0; s < g_fs.sec_per_clus; ++s)
        {
            std::int32_t rc = read_sector(start_sec + s, g_sector_buf);
            if (rc != 0)
            {
                return k_fs_err_io;
            }

            for (std::uint32_t off = 0; off < k_sector_size; off += k_dir_entry_size)
            {
                if (g_sector_buf[off] == k_dir_end)
                {
                    return k_fs_err_not_found;
                }
                if (g_sector_buf[off] == k_dir_free)
                {
                    continue;
                }
                std::uint8_t attr = g_sector_buf[off + k_dir_attr];
                if (attr == 0x0F || (attr & k_attr_volume_id))
                {
                    continue;
                }

                if (name_match(fat_name, &g_sector_buf[off]))
                {
                    if (out_sector != nullptr)
                        *out_sector = start_sec + s;
                    if (out_offset != nullptr)
                        *out_offset = off;
                    if (out_attr != nullptr)
                        *out_attr = attr;
                    if (out_start_clus != nullptr)
                    {
                        *out_start_clus = static_cast<std::uint32_t>(
                                              read_u16(g_sector_buf, off + k_dir_fst_clus_hi))
                                              << 16 |
                                          read_u16(g_sector_buf, off + k_dir_fst_clus_lo);
                    }
                    if (out_file_size != nullptr)
                    {
                        *out_file_size = read_u32(g_sector_buf, off + k_dir_file_size);
                    }
                    return k_fs_ok;
                }
            }
        }

        // Follow chain
        std::uint32_t next = 0;
        if (fat_read(cur_clus, &next) != k_fs_ok)
        {
            return k_fs_err_io;
        }
        cur_clus = next;
    }

    return k_fs_err_not_found;
}

// Find a free directory entry slot in the given directory.
// Returns k_fs_ok and sets out_sector/out_offset.
std::int32_t find_free_entry(std::uint32_t cluster, std::uint32_t* out_sector,
                             std::uint32_t* out_offset)
{
    // FAT16 root directory
    if (g_fs.type == fat_type::fat16 && cluster == 0)
    {
        for (std::uint32_t s = 0; s < g_fs.root_dir_sectors; ++s)
        {
            std::int32_t rc = read_sector(g_fs.root_dir_start_sector + s, g_sector_buf);
            if (rc != 0)
            {
                return k_fs_err_io;
            }

            for (std::uint32_t off = 0; off < k_sector_size; off += k_dir_entry_size)
            {
                if (g_sector_buf[off] == k_dir_end || g_sector_buf[off] == k_dir_free)
                {
                    *out_sector = g_fs.root_dir_start_sector + s;
                    *out_offset = off;
                    return k_fs_ok;
                }
            }
        }
        return k_fs_err_no_space;
    }

    // Cluster-chain directory
    std::uint32_t cur_clus = cluster;
    std::uint32_t prev_clus = cluster;
    while (cur_clus >= 2 && !is_eoc(cur_clus))
    {
        std::uint32_t start_sec = cluster_to_sector(cur_clus);
        for (std::uint32_t s = 0; s < g_fs.sec_per_clus; ++s)
        {
            std::int32_t rc = read_sector(start_sec + s, g_sector_buf);
            if (rc != 0)
            {
                return k_fs_err_io;
            }

            for (std::uint32_t off = 0; off < k_sector_size; off += k_dir_entry_size)
            {
                if (g_sector_buf[off] == k_dir_end || g_sector_buf[off] == k_dir_free)
                {
                    *out_sector = start_sec + s;
                    *out_offset = off;
                    return k_fs_ok;
                }
            }
        }

        prev_clus = cur_clus;
        std::uint32_t next = 0;
        if (fat_read(cur_clus, &next) != k_fs_ok)
        {
            return k_fs_err_io;
        }
        cur_clus = next;
    }

    // Need to extend the directory by one cluster
    std::uint32_t new_clus = extend_chain(prev_clus);
    if (new_clus == 0)
    {
        return k_fs_err_disk_full;
    }

    *out_sector = cluster_to_sector(new_clus);
    *out_offset = 0;
    return k_fs_ok;
}

// Write a directory entry at sector/offset
std::int32_t write_dir_entry(std::uint32_t sector, std::uint32_t offset,
                             const std::uint8_t* fat_name, std::uint8_t attr,
                             std::uint32_t start_cluster, std::uint32_t file_size)
{
    if (offset > k_sector_size - k_dir_entry_size)
    {
        return k_fs_err_invalid;
    }

    std::int32_t rc = read_sector(sector, g_sector_buf);
    if (rc != 0)
    {
        return k_fs_err_io;
    }

    std::memcpy(&g_sector_buf[offset + k_dir_name], fat_name, 11);
    g_sector_buf[offset + k_dir_attr] = attr;
    // Zero reserved bytes (NTRes, CrtTimeTenth, etc.)
    std::memset(&g_sector_buf[offset + 12], 0, 8);
    write_u16(g_sector_buf, offset + k_dir_fst_clus_hi,
              static_cast<std::uint16_t>((start_cluster >> 16) & 0xFFFF));
    // Zero time/date fields
    std::memset(&g_sector_buf[offset + 22], 0, 4);
    write_u16(g_sector_buf, offset + k_dir_fst_clus_lo,
              static_cast<std::uint16_t>(start_cluster & 0xFFFF));
    write_u32(g_sector_buf, offset + k_dir_file_size, file_size);

    return write_sector(sector, g_sector_buf);
}

// Resolve a path to its parent directory cluster and the final component name.
// Returns k_fs_ok on success. Sets parent_cluster to the directory cluster
// (0 for FAT16 root) and name_start/name_len to the last path component.
std::int32_t resolve_path(const char* path, std::uint32_t* parent_cluster, const char** name_start,
                          std::uint32_t* name_len)
{
    if (require_absolute_path(path) != k_fs_ok)
    {
        return k_fs_err_invalid;
    }

    // Start from root
    std::uint32_t dir_clus;
    if (g_fs.type == fat_type::fat16)
    {
        dir_clus = 0; // Special marker for FAT16 root
    }
    else
    {
        dir_clus = g_fs.root_cluster;
    }

    const char* p = path + 1; // Skip leading '/'

    // Handle root directory itself
    if (*p == '\0')
    {
        *parent_cluster = dir_clus;
        *name_start = nullptr;
        *name_len = 0;
        return k_fs_ok;
    }

    while (true)
    {
        // Find next component
        const char* comp_start = p;
        std::uint32_t comp_len = 0;
        while (*p != '\0' && *p != '/')
        {
            ++p;
            ++comp_len;
        }

        if (comp_len == 0)
        {
            return k_fs_err_invalid;
        }

        // Is this the last component?
        if (*p == '\0')
        {
            *parent_cluster = dir_clus;
            *name_start = comp_start;
            *name_len = comp_len;
            return k_fs_ok;
        }

        // Intermediate component -- must be a directory
        ++p; // Skip '/'

        std::uint8_t fat_name[11];
        if (!name_to_fat83(comp_start, comp_len, fat_name))
        {
            return k_fs_err_invalid;
        }

        std::uint8_t attr = 0;
        std::uint32_t clus = 0;
        std::int32_t rc = find_in_dir(dir_clus, fat_name, nullptr, nullptr, &attr, &clus, nullptr);
        if (rc != k_fs_ok)
        {
            return k_fs_err_not_found;
        }

        if (!(attr & k_attr_directory))
        {
            return k_fs_err_not_found; // Not a directory
        }

        dir_clus = clus;
    }
}

// Find a free file handle slot
std::int32_t alloc_handle()
{
    for (std::uint32_t i = 0; i < k_max_open_files; ++i)
    {
        if (!g_fs.files[i].in_use)
        {
            return static_cast<std::int32_t>(i);
        }
    }
    return k_fs_err_no_handle;
}

// Update the directory entry size for a file handle
std::int32_t update_dir_entry_size(const file_handle& fh)
{
    std::int32_t rc = read_sector(fh.dir_sector, g_sector_buf);
    if (rc != 0)
    {
        return k_fs_err_io;
    }
    write_u32(g_sector_buf, fh.dir_offset + k_dir_file_size, fh.size);
    return write_sector(fh.dir_sector, g_sector_buf);
}

// Follow the cluster chain to find the cluster at a given byte position
// Returns the cluster number and sets clusterIndex to its index in the chain
std::int32_t follow_chain(std::uint32_t start_cluster, std::uint32_t target_offset,
                          std::uint32_t* out_cluster, std::uint32_t* out_cluster_index)
{
    std::uint32_t clus = start_cluster;
    std::uint32_t idx = 0;
    std::uint32_t target_idx = target_offset / g_fs.cluster_size;

    while (idx < target_idx)
    {
        if (clus < 2 || is_eoc(clus))
        {
            return k_fs_err_corrupt;
        }

        std::uint32_t next = 0;
        std::int32_t rc = fat_read(clus, &next);
        if (rc != k_fs_ok)
        {
            return rc;
        }

        // Validate the next cluster value
        if (!is_eoc(next) && !is_valid_cluster(next))
        {
            return k_fs_err_corrupt;
        }

        clus = next;
        ++idx;
    }

    *out_cluster = clus;
    if (out_cluster_index != nullptr)
    {
        *out_cluster_index = idx;
    }
    return k_fs_ok;
}

// Check if a directory is empty (only . and .. entries)
std::int32_t is_dir_empty(std::uint32_t cluster, bool* empty)
{
    *empty = true;

    std::uint32_t cur_clus = cluster;
    while (cur_clus >= 2 && !is_eoc(cur_clus))
    {
        std::uint32_t start_sec = cluster_to_sector(cur_clus);
        for (std::uint32_t s = 0; s < g_fs.sec_per_clus; ++s)
        {
            std::int32_t rc = read_sector(start_sec + s, g_sector_buf);
            if (rc != 0)
            {
                return k_fs_err_io;
            }

            for (std::uint32_t off = 0; off < k_sector_size; off += k_dir_entry_size)
            {
                if (g_sector_buf[off] == k_dir_end)
                {
                    return k_fs_ok;
                }
                if (g_sector_buf[off] == k_dir_free)
                {
                    continue;
                }

                // Skip . and ..
                if (g_sector_buf[off] == '.' &&
                    (g_sector_buf[off + 1] == ' ' || g_sector_buf[off + 1] == '.'))
                {
                    continue;
                }

                // Skip LFN/volume entries
                std::uint8_t attr = g_sector_buf[off + k_dir_attr];
                if (attr == 0x0F || (attr & k_attr_volume_id))
                {
                    continue;
                }

                *empty = false;
                return k_fs_ok;
            }
        }

        std::uint32_t next = 0;
        if (fat_read(cur_clus, &next) != k_fs_ok)
        {
            return k_fs_err_io;
        }
        cur_clus = next;
    }

    return k_fs_ok;
}

} // anonymous namespace

// ── volume ───────────────────────────────────────────────────
void init(block_device* dev)
{
    std::memset(&g_fs, 0, sizeof(g_fs));
    g_fs.dev = dev;
}

std::int32_t mount()
{
    if (g_fs.dev == nullptr)
    {
        return k_fs_err_io;
    }

    // Read boot sector (sector 0)
    std::int32_t rc = read_sector(0, g_sector_buf);
    if (rc != 0)
    {
        return k_fs_err_io;
    }

    // Check signature
    if (g_sector_buf[k_bpb_sig510] != 0x55 || g_sector_buf[k_bpb_sig510 + 1] != 0xAA)
    {
        return k_fs_err_corrupt;
    }

    // Parse BPB
    g_fs.bytes_per_sec = read_u16(g_sector_buf, k_bpb_bytes_per_sec);
    g_fs.sec_per_clus = g_sector_buf[k_bpb_sec_per_clus];
    g_fs.resvd_sec_cnt = read_u16(g_sector_buf, k_bpb_resvd_sec_cnt);
    g_fs.num_fats = g_sector_buf[k_bpb_num_fats];
    g_fs.root_ent_cnt = read_u16(g_sector_buf, k_bpb_root_ent_cnt);

    std::uint16_t tot_sec16 = read_u16(g_sector_buf, k_bpb_tot_sec16);
    std::uint32_t tot_sec32 = read_u32(g_sector_buf, k_bpb_tot_sec32);
    g_fs.total_sectors = (tot_sec16 != 0) ? tot_sec16 : tot_sec32;
    if (g_fs.dev->sector_count == nullptr)
    {
        return k_fs_err_io;
    }
    std::uint32_t device_sectors = g_fs.dev->sector_count();
    if (device_sectors == 0)
    {
        return k_fs_err_io;
    }
    if (g_fs.total_sectors == 0 || g_fs.total_sectors > device_sectors)
    {
        return k_fs_err_corrupt;
    }

    std::uint16_t fat_sz16 = read_u16(g_sector_buf, k_bpb_fat_sz16);
    std::uint32_t fat_sz32 = read_u32(g_sector_buf, k_bpb_fat_sz32);
    g_fs.fat_size = (fat_sz16 != 0) ? fat_sz16 : fat_sz32;

    // Validate basics
    if (g_fs.bytes_per_sec != k_sector_size || g_fs.sec_per_clus == 0 || g_fs.num_fats == 0 ||
        g_fs.fat_size == 0)
    {
        return k_fs_err_corrupt;
    }

    if (!is_power_of_two(g_fs.sec_per_clus))
    {
        return k_fs_err_corrupt;
    }

    // Derived values
    g_fs.fat_start_sector = g_fs.resvd_sec_cnt;
    g_fs.root_dir_sectors = ((g_fs.root_ent_cnt * 32) + (k_sector_size - 1)) / k_sector_size;
    g_fs.root_dir_start_sector = g_fs.fat_start_sector + g_fs.num_fats * g_fs.fat_size;
    g_fs.data_start_sector = g_fs.root_dir_start_sector + g_fs.root_dir_sectors;

    // Validate that derived sector offsets don't exceed total_sectors.
    // A corrupt BPB with huge reserved/FAT/root sizes would otherwise underflow
    // the data_sectors calculation below, yielding a massive data_clusters value.
    if (g_fs.data_start_sector >= g_fs.total_sectors)
    {
        return k_fs_err_corrupt;
    }

    std::uint32_t data_sectors = g_fs.total_sectors - g_fs.data_start_sector;
    g_fs.data_clusters = data_sectors / g_fs.sec_per_clus;
    g_fs.cluster_size = static_cast<std::uint32_t>(g_fs.sec_per_clus) * k_sector_size;

    // Determine FAT type by cluster count (FAT specification)
    if (g_fs.data_clusters < 4085)
    {
        return k_fs_err_corrupt; // FAT12 not supported
    }
    else if (g_fs.data_clusters < 65525)
    {
        g_fs.type = fat_type::fat16;
        g_fs.root_cluster = 0;
    }
    else
    {
        g_fs.type = fat_type::fat32;
        g_fs.root_cluster = read_u32(g_sector_buf, k_bpb_root_clus32);
        if (g_fs.root_cluster < 2)
        {
            return k_fs_err_corrupt;
        }
    }

    // Clear all open file handles
    for (auto& fh : g_fs.files)
    {
        fh.in_use = false;
    }

    g_fs.mounted = true;
    return k_fs_ok;
}

std::int32_t unmount()
{
    if (!g_fs.mounted)
    {
        return k_fs_err_not_mounted;
    }

    // Close all open files (flush pending writes). Preserve the first close
    // error so callers do not treat a failed flush as a clean unmount.
    std::int32_t close_status = k_fs_ok;
    for (std::uint32_t i = 0; i < k_max_open_files; ++i)
    {
        if (g_fs.files[i].in_use)
        {
            const std::int32_t close_rc = close(static_cast<std::int32_t>(i));
            if (close_rc != k_fs_ok && close_status == k_fs_ok)
            {
                close_status = close_rc;
            }
        }
    }

    g_fs.mounted = false;
    return close_status;
}

// ── files ────────────────────────────────────────────────────
std::int32_t open(const char* path, std::uint32_t flags)
{
    if (!g_fs.mounted)
    {
        return k_fs_err_not_mounted;
    }

    if ((flags & (k_fs_read | k_fs_write)) == 0)
    {
        return k_fs_err_invalid;
    }

    std::uint32_t parent_clus = 0;
    const char* name_start = nullptr;
    std::uint32_t name_len = 0;
    std::int32_t rc = resolve_path(path, &parent_clus, &name_start, &name_len);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    if (name_start == nullptr || name_len == 0)
    {
        return k_fs_err_invalid; // Cannot open root dir as file
    }

    std::uint8_t fat_name[11];
    if (!name_to_fat83(name_start, name_len, fat_name))
    {
        return k_fs_err_invalid;
    }

    std::uint32_t entry_sector = 0;
    std::uint32_t entry_offset = 0;
    std::uint8_t attr = 0;
    std::uint32_t start_clus = 0;
    std::uint32_t file_size = 0;

    rc = find_in_dir(parent_clus, fat_name, &entry_sector, &entry_offset, &attr, &start_clus,
                     &file_size);

    if (rc == k_fs_err_not_found)
    {
        if (!(flags & k_fs_create))
        {
            return k_fs_err_not_found;
        }

        // Create new file
        rc = find_free_entry(parent_clus, &entry_sector, &entry_offset);
        if (rc != k_fs_ok)
        {
            return rc;
        }

        // Write directory entry with no cluster chain yet
        rc = write_dir_entry(entry_sector, entry_offset, fat_name, k_attr_archive, 0, 0);
        if (rc != k_fs_ok)
        {
            return rc;
        }

        start_clus = 0;
        file_size = 0;
        attr = k_attr_archive;
    }
    else if (rc != k_fs_ok)
    {
        return rc;
    }

    // Cannot open directories with regular open
    if (attr & k_attr_directory)
    {
        return k_fs_err_is_dir;
    }

    // Allocate handle
    std::int32_t h = alloc_handle();
    if (h < 0)
    {
        return h;
    }

    file_handle& fh = g_fs.files[h];
    fh.in_use = true;
    fh.flags = flags;
    fh.start_cluster = start_clus;
    fh.current_cluster = start_clus;
    fh.cluster_offset = 0;
    fh.size = file_size;
    fh.dir_sector = entry_sector;
    fh.dir_offset = entry_offset;
    fh.dirty = false;
    fh.is_dir = false;

    // Truncate if requested
    if ((flags & k_fs_trunc) && (flags & k_fs_write) && file_size > 0)
    {
        if (start_clus >= 2)
        {
            rc = free_chain(start_clus);
            if (rc != k_fs_ok)
            {
                fh.in_use = false;
                return rc;
            }
        }
        fh.start_cluster = 0;
        fh.current_cluster = 0;
        fh.size = 0;
        fh.dirty = false;

        // Update dir entry
        rc = read_sector(entry_sector, g_sector_buf);
        if (rc != 0)
        {
            fh.in_use = false;
            return k_fs_err_io;
        }
        write_u16(g_sector_buf, entry_offset + k_dir_fst_clus_hi, 0);
        write_u16(g_sector_buf, entry_offset + k_dir_fst_clus_lo, 0);
        write_u32(g_sector_buf, entry_offset + k_dir_file_size, 0);
        rc = write_sector(entry_sector, g_sector_buf);
        if (rc != 0)
        {
            fh.in_use = false;
            return k_fs_err_io;
        }
    }

    // Append: seek to end
    if (flags & k_fs_append)
    {
        fh.position = fh.size;
        if (fh.size > 0 && fh.start_cluster >= 2)
        {
            // If size is an exact multiple of cluster_size, the "end" is at the
            // start of a new (unallocated) cluster. Force repositioning on the
            // first write by setting current_cluster = 0; the write path will
            // call follow_chain(position=size) which returns the last existing
            // cluster, then detect cluster_offset == cluster_size and extend the
            // chain. To keep that path simple, we set cluster_offset = cluster_size
            // so the write loop's "need new cluster" branch triggers immediately.
            if ((fh.size % g_fs.cluster_size) == 0)
            {
                rc = follow_chain(fh.start_cluster, fh.size - 1, &fh.current_cluster, nullptr);
                if (rc != k_fs_ok)
                {
                    fh.in_use = false;
                    return rc;
                }
                fh.cluster_offset = g_fs.cluster_size; // forces chain extension
            }
            else
            {
                rc = follow_chain(fh.start_cluster, fh.size - 1, &fh.current_cluster, nullptr);
                if (rc != k_fs_ok)
                {
                    fh.in_use = false;
                    return rc;
                }
                fh.cluster_offset = (fh.size % g_fs.cluster_size);
            }
        }
    }
    else
    {
        fh.position = 0;
    }

    return h;
}

std::int32_t close(std::int32_t handle)
{
    if (handle < 0 || handle >= static_cast<std::int32_t>(k_max_open_files))
    {
        return k_fs_err_invalid;
    }

    file_handle& fh = g_fs.files[handle];
    if (!fh.in_use)
    {
        return k_fs_err_invalid;
    }

    // Flush size if dirty
    std::int32_t flush_rc = k_fs_ok;
    if (fh.dirty)
    {
        flush_rc = update_dir_entry_size(fh);
        if (flush_rc != k_fs_ok)
        {
            return flush_rc;
        }
    }

    fh.in_use = false;
    return k_fs_ok;
}

std::int32_t read(std::int32_t handle, std::uint8_t* buf, std::uint32_t count)
{
    if (handle < 0 || handle >= static_cast<std::int32_t>(k_max_open_files))
    {
        return k_fs_err_invalid;
    }

    file_handle& fh = g_fs.files[handle];
    if (!fh.in_use || !(fh.flags & k_fs_read))
    {
        return k_fs_err_invalid;
    }

    if (buf == nullptr && count > 0)
    {
        return k_fs_err_invalid;
    }

    if (fh.position >= fh.size)
    {
        return 0; // EOF
    }

    // Clamp to remaining bytes
    std::uint32_t remaining = fh.size - fh.position;
    if (count > remaining)
    {
        count = remaining;
    }

    if (count == 0 || fh.start_cluster < 2)
    {
        return 0;
    }

    std::uint32_t bytes_read = 0;

    // Position the cluster pointer if needed
    if (fh.current_cluster < 2)
    {
        std::uint32_t target_offset = fh.position;
        if (target_offset == fh.size && fh.size > 0)
        {
            target_offset = fh.size - 1;
        }

        std::int32_t rc =
            follow_chain(fh.start_cluster, target_offset, &fh.current_cluster, nullptr);
        if (rc != k_fs_ok)
        {
            return rc;
        }
        fh.cluster_offset = fh.position - (target_offset / g_fs.cluster_size) * g_fs.cluster_size;
    }

    while (bytes_read < count)
    {
        if (fh.current_cluster < 2 || is_eoc(fh.current_cluster))
        {
            break;
        }

        // Guard against corrupt cluster offset
        if (fh.cluster_offset >= g_fs.cluster_size)
        {
            return (bytes_read > 0) ? static_cast<std::int32_t>(bytes_read) : k_fs_err_corrupt;
        }

        // Calculate which sector within the current cluster
        std::uint32_t sector_in_cluster = fh.cluster_offset / k_sector_size;
        std::uint32_t offset_in_sector = fh.cluster_offset % k_sector_size;
        std::uint32_t sector = cluster_to_sector(fh.current_cluster) + sector_in_cluster;

        std::int32_t rc = read_sector(sector, g_sector_buf);
        if (rc != 0)
        {
            return (bytes_read > 0) ? static_cast<std::int32_t>(bytes_read) : k_fs_err_io;
        }

        // Copy from sector buffer
        std::uint32_t can_read = k_sector_size - offset_in_sector;
        std::uint32_t to_read = count - bytes_read;
        if (to_read > can_read)
        {
            to_read = can_read;
        }

        std::memcpy(buf + bytes_read, g_sector_buf + offset_in_sector, to_read);
        bytes_read += to_read;
        fh.position += to_read;
        fh.cluster_offset += to_read;

        // Move to next cluster if needed
        if (fh.cluster_offset >= g_fs.cluster_size)
        {
            std::uint32_t next = 0;
            rc = fat_read(fh.current_cluster, &next);
            if (rc != k_fs_ok)
            {
                return (bytes_read > 0) ? static_cast<std::int32_t>(bytes_read) : rc;
            }
            fh.current_cluster = next;
            fh.cluster_offset = 0;
        }
    }

    return static_cast<std::int32_t>(bytes_read);
}

std::int32_t write(std::int32_t handle, const std::uint8_t* buf, std::uint32_t count)
{
    if (handle < 0 || handle >= static_cast<std::int32_t>(k_max_open_files))
    {
        return k_fs_err_invalid;
    }

    file_handle& fh = g_fs.files[handle];
    if (!fh.in_use || !(fh.flags & k_fs_write))
    {
        return k_fs_err_invalid;
    }

    if (buf == nullptr && count > 0)
    {
        return k_fs_err_invalid;
    }

    if (count == 0)
    {
        return 0;
    }

    // Allocate first cluster if file is empty
    if (fh.start_cluster < 2)
    {
        std::uint32_t new_clus = allocate_cluster();
        if (new_clus == 0)
        {
            return k_fs_err_disk_full;
        }
        fh.start_cluster = new_clus;
        fh.current_cluster = new_clus;
        fh.cluster_offset = 0;

        // Update directory entry with start cluster
        std::int32_t rc = read_sector(fh.dir_sector, g_sector_buf);
        if (rc != 0)
        {
            return k_fs_err_io;
        }
        write_u16(g_sector_buf, fh.dir_offset + k_dir_fst_clus_hi,
                  static_cast<std::uint16_t>((new_clus >> 16) & 0xFFFF));
        write_u16(g_sector_buf, fh.dir_offset + k_dir_fst_clus_lo,
                  static_cast<std::uint16_t>(new_clus & 0xFFFF));
        rc = write_sector(fh.dir_sector, g_sector_buf);
        if (rc != 0)
        {
            return k_fs_err_io;
        }
    }

    // Position the cluster pointer if needed. Seeking exactly to EOF should
    // return the last real cluster with cluster_offset == cluster_size so the
    // write loop extends the chain instead of treating EOC as a data cluster.
    if (fh.current_cluster < 2 || is_eoc(fh.current_cluster))
    {
        std::uint32_t target_offset = fh.position;
        if (target_offset == fh.size && fh.size > 0)
        {
            target_offset = fh.size - 1;
        }

        std::int32_t rc =
            follow_chain(fh.start_cluster, target_offset, &fh.current_cluster, nullptr);
        if (rc != k_fs_ok)
        {
            return rc;
        }
        fh.cluster_offset = fh.position - (target_offset / g_fs.cluster_size) * g_fs.cluster_size;
    }

    std::uint32_t bytes_written = 0;
    std::int32_t last_error = k_fs_ok;

    while (bytes_written < count)
    {
        // Need new cluster?
        if (fh.cluster_offset >= g_fs.cluster_size)
        {
            std::uint32_t next = 0;
            std::int32_t rc = fat_read(fh.current_cluster, &next);
            if (rc != k_fs_ok)
            {
                last_error = rc;
                break;
            }

            if (is_eoc(next) || next < 2)
            {
                // Extend chain
                next = extend_chain(fh.current_cluster);
                if (next == 0)
                {
                    last_error = k_fs_err_disk_full;
                    break;
                }
            }

            fh.current_cluster = next;
            fh.cluster_offset = 0;
        }

        // Calculate sector position
        std::uint32_t sector_in_cluster = fh.cluster_offset / k_sector_size;
        std::uint32_t offset_in_sector = fh.cluster_offset % k_sector_size;
        std::uint32_t sector = cluster_to_sector(fh.current_cluster) + sector_in_cluster;

        // If partial sector write, read-modify-write
        std::uint32_t can_write = k_sector_size - offset_in_sector;
        std::uint32_t to_write = count - bytes_written;
        if (to_write > can_write)
        {
            to_write = can_write;
        }

        if (offset_in_sector != 0 || to_write < k_sector_size)
        {
            std::int32_t rc = read_sector(sector, g_sector_buf);
            if (rc != 0)
            {
                last_error = k_fs_err_io;
                break;
            }
        }

        std::memcpy(g_sector_buf + offset_in_sector, buf + bytes_written, to_write);

        std::int32_t rc = write_sector(sector, g_sector_buf);
        if (rc != 0)
        {
            last_error = k_fs_err_io;
            break;
        }

        bytes_written += to_write;
        fh.position += to_write;
        fh.cluster_offset += to_write;

        // Update file size
        if (fh.position > fh.size)
        {
            fh.size = fh.position;
            fh.dirty = true;
        }
    }

    // Flush size to directory entry
    if (fh.dirty)
    {
        std::int32_t rc = update_dir_entry_size(fh);
        if (rc == k_fs_ok)
        {
            fh.dirty = false;
        }
        else
        {
            // Metadata write failed. If no data was written, propagate an I/O error;
            // otherwise, leave fh.dirty set so the size update can be retried.
            if (bytes_written == 0)
            {
                return k_fs_err_io;
            }
        }
    }

    // If an error occurred before any bytes were written, return the error code
    // rather than 0 (which would be indistinguishable from success).
    if (bytes_written == 0 && last_error != k_fs_ok)
    {
        return last_error;
    }

    return static_cast<std::int32_t>(bytes_written);
}

std::int32_t seek(std::int32_t handle, std::int32_t offset, std::uint32_t whence)
{
    if (handle < 0 || handle >= static_cast<std::int32_t>(k_max_open_files))
    {
        return k_fs_err_invalid;
    }

    file_handle& fh = g_fs.files[handle];
    if (!fh.in_use)
    {
        return k_fs_err_invalid;
    }

    std::int64_t new_pos;
    switch (whence)
    {
        case k_seek_set: new_pos = offset; break;
        case k_seek_cur: new_pos = static_cast<std::int64_t>(fh.position) + offset; break;
        case k_seek_end: new_pos = static_cast<std::int64_t>(fh.size) + offset; break;
        default: return k_fs_err_invalid;
    }

    if (new_pos < 0 || new_pos > 0x7FFFFFFF)
    {
        return k_fs_err_invalid;
    }

    fh.position = static_cast<std::uint32_t>(new_pos);

    // Reposition cluster pointer
    if (fh.start_cluster >= 2 && fh.position < fh.size)
    {
        std::int32_t rc = follow_chain(fh.start_cluster, fh.position, &fh.current_cluster, nullptr);
        if (rc != k_fs_ok)
        {
            return rc;
        }
        fh.cluster_offset = fh.position % g_fs.cluster_size;
    }
    else if (fh.position >= fh.size)
    {
        // Past EOF -- will need repositioning on next read/write
        fh.current_cluster = 0;
        fh.cluster_offset = 0;
    }

    return static_cast<std::int32_t>(new_pos);
}

std::int32_t stat(const char* path, file_stat* out)
{
    if (out == nullptr)
    {
        return k_fs_err_invalid;
    }
    if (!g_fs.mounted)
    {
        return k_fs_err_not_mounted;
    }

    std::uint32_t parent_clus = 0;
    const char* name_start = nullptr;
    std::uint32_t name_len = 0;
    std::int32_t rc = resolve_path(path, &parent_clus, &name_start, &name_len);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    // Root directory
    if (name_start == nullptr || name_len == 0)
    {
        out->size = 0;
        out->attributes = k_attr_directory;
        out->mode = 0;
        out->uid = 0;
        out->gid = 0;
        return k_fs_ok;
    }

    std::uint8_t fat_name[11];
    if (!name_to_fat83(name_start, name_len, fat_name))
    {
        return k_fs_err_invalid;
    }

    std::uint8_t attr = 0;
    std::uint32_t file_size = 0;
    rc = find_in_dir(parent_clus, fat_name, nullptr, nullptr, &attr, nullptr, &file_size);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    out->size = file_size;
    out->attributes = attr;
    out->mode = 0;
    out->uid = 0;
    out->gid = 0;
    return k_fs_ok;
}

// ── directories ──────────────────────────────────────────────
std::int32_t mkdir(const char* path)
{
    if (!g_fs.mounted)
    {
        return k_fs_err_not_mounted;
    }

    std::uint32_t parent_clus = 0;
    const char* name_start = nullptr;
    std::uint32_t name_len = 0;
    std::int32_t rc = resolve_path(path, &parent_clus, &name_start, &name_len);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    if (name_start == nullptr || name_len == 0)
    {
        return k_fs_err_invalid;
    }

    std::uint8_t fat_name[11];
    if (!name_to_fat83(name_start, name_len, fat_name))
    {
        return k_fs_err_invalid;
    }

    // Check if already exists
    rc = find_in_dir(parent_clus, fat_name, nullptr, nullptr, nullptr, nullptr, nullptr);
    if (rc == k_fs_ok)
    {
        return k_fs_err_exists;
    }

    // Allocate a cluster for the directory
    std::uint32_t dir_clus = allocate_cluster();
    if (dir_clus == 0)
    {
        return k_fs_err_disk_full;
    }

    // Create . and .. entries
    std::uint8_t dot_name[11];
    std::memset(dot_name, ' ', 11);
    dot_name[0] = '.';

    std::uint8_t dotdot_name[11];
    std::memset(dotdot_name, ' ', 11);
    dotdot_name[0] = '.';
    dotdot_name[1] = '.';

    std::uint32_t dot_sector = cluster_to_sector(dir_clus);

    // Write . entry
    rc = write_dir_entry(dot_sector, 0, dot_name, k_attr_directory, dir_clus, 0);
    if (rc != k_fs_ok)
    {
        free_chain(dir_clus);
        return rc;
    }

    // Write .. entry (parent_clus 0 maps to cluster 0 for FAT16 root)
    rc = write_dir_entry(dot_sector, k_dir_entry_size, dotdot_name, k_attr_directory, parent_clus,
                         0);
    if (rc != k_fs_ok)
    {
        free_chain(dir_clus);
        return rc;
    }

    // Create entry in parent directory
    std::uint32_t entry_sector = 0;
    std::uint32_t entry_offset = 0;
    rc = find_free_entry(parent_clus, &entry_sector, &entry_offset);
    if (rc != k_fs_ok)
    {
        free_chain(dir_clus);
        return rc;
    }

    rc = write_dir_entry(entry_sector, entry_offset, fat_name, k_attr_directory, dir_clus, 0);
    if (rc != k_fs_ok)
    {
        free_chain(dir_clus);
        return rc;
    }

    return k_fs_ok;
}

std::int32_t remove(const char* path)
{
    if (!g_fs.mounted)
    {
        return k_fs_err_not_mounted;
    }

    std::uint32_t parent_clus = 0;
    const char* name_start = nullptr;
    std::uint32_t name_len = 0;
    std::int32_t rc = resolve_path(path, &parent_clus, &name_start, &name_len);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    if (name_start == nullptr || name_len == 0)
    {
        return k_fs_err_invalid; // Cannot remove root
    }

    std::uint8_t fat_name[11];
    if (!name_to_fat83(name_start, name_len, fat_name))
    {
        return k_fs_err_invalid;
    }

    std::uint32_t entry_sector = 0;
    std::uint32_t entry_offset = 0;
    std::uint8_t attr = 0;
    std::uint32_t start_clus = 0;
    rc = find_in_dir(parent_clus, fat_name, &entry_sector, &entry_offset, &attr, &start_clus,
                     nullptr);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    for (const auto& fh : g_fs.files)
    {
        if (fh.in_use && fh.dir_sector == entry_sector && fh.dir_offset == entry_offset)
        {
            return k_fs_err_invalid;
        }
    }

    // If directory, check if empty
    if (attr & k_attr_directory)
    {
        if (start_clus < 2)
        {
            return k_fs_err_corrupt;
        }

        bool empty = false;
        rc = is_dir_empty(start_clus, &empty);
        if (rc != k_fs_ok)
        {
            return rc;
        }
        if (!empty)
        {
            return k_fs_err_not_empty;
        }
    }

    // Free cluster chain
    if (start_clus >= 2)
    {
        rc = free_chain(start_clus);
        if (rc != k_fs_ok)
        {
            return rc;
        }
    }

    // Mark directory entry as deleted
    rc = read_sector(entry_sector, g_sector_buf);
    if (rc != 0)
    {
        return k_fs_err_io;
    }
    g_sector_buf[entry_offset] = k_dir_free;
    rc = write_sector(entry_sector, g_sector_buf);
    if (rc != 0)
    {
        return k_fs_err_io;
    }

    return k_fs_ok;
}

std::int32_t free_space(std::uint32_t* free_bytes)
{
    if (free_bytes == nullptr)
    {
        return k_fs_err_invalid;
    }

    if (!g_fs.mounted)
    {
        return k_fs_err_not_mounted;
    }

    std::uint32_t free_clusters = 0;
    for (std::uint32_t c = 2; c < g_fs.data_clusters + 2; ++c)
    {
        std::uint32_t val = 0;
        std::int32_t rc = fat_read(c, &val);
        if (rc != k_fs_ok)
        {
            return rc;
        }
        if (is_free(val))
        {
            ++free_clusters;
        }
    }

    *free_bytes = free_clusters * g_fs.cluster_size;
    return k_fs_ok;
}

std::int32_t format()
{
    if (g_fs.dev == nullptr || g_fs.dev->sector_count == nullptr)
    {
        return k_fs_err_io;
    }

    std::uint32_t total_sectors = g_fs.dev->sector_count();
    if (total_sectors == 0)
    {
        return k_fs_err_io;
    }

    // Select FAT type and sectors-per-cluster by computing the resulting data
    // cluster count.  FAT16 requires 4085..65524 data clusters; FAT32 requires
    // >= 65525.  Try each candidate and pick the first valid combination.
    static constexpr std::uint8_t k_candidates[] = {1, 4, 8, 64};
    bool use_fat32 = false;
    std::uint8_t sec_per_clus = 8; // default fallback
    bool found = false;

    for (std::uint32_t ci = 0; ci < sizeof(k_candidates) / sizeof(k_candidates[0]) && !found; ++ci)
    {
        std::uint8_t candidate = k_candidates[ci];

        // Try FAT16 layout
        {
            std::uint16_t resvd = 1;
            std::uint32_t root_dir = (512u * 32 + k_sector_size - 1) / k_sector_size;
            if (total_sectors > resvd + root_dir + 2u)
            {
                std::uint32_t data_area = total_sectors - resvd - root_dir;
                std::uint32_t approx_clusters = data_area / candidate;
                std::uint32_t fat_sz = (approx_clusters + 2 + 255) / 256;
                if (data_area > 2 * fat_sz)
                {
                    std::uint32_t data_clusters = (data_area - 2 * fat_sz) / candidate;
                    if (data_clusters >= 4085 && data_clusters < 65525)
                    {
                        sec_per_clus = candidate;
                        use_fat32 = false;
                        found = true;
                    }
                }
            }
        }

        if (found)
        {
            break;
        }

        // Try FAT32 layout
        {
            std::uint16_t resvd = 32;
            if (total_sectors > resvd + 2u)
            {
                std::uint32_t data_area = total_sectors - resvd;
                std::uint32_t approx_clusters = data_area / candidate;
                std::uint32_t fat_sz =
                    ((approx_clusters + 2) * 4 + k_sector_size - 1) / k_sector_size;
                if (data_area > 2 * fat_sz)
                {
                    std::uint32_t data_clusters = (data_area - 2 * fat_sz) / candidate;
                    if (data_clusters >= 65525)
                    {
                        sec_per_clus = candidate;
                        use_fat32 = true;
                        found = true;
                    }
                }
            }
        }
    }

    if (!found)
    {
        return k_fs_err_invalid;
    }

    std::memset(g_sector_buf, 0, k_sector_size);

    // Jump boot code
    g_sector_buf[0] = 0xEB;
    g_sector_buf[1] = 0x3C;
    g_sector_buf[2] = 0x90;

    // OEM name (byte stores: destination is odd offset 3; UNALIGN_TRP faults on
    // word memcpy to unaligned addresses in some builds).
    static constexpr char k_oem_name[8] = {'M', 'S', 'O', 'S', 'F', 'S', ' ', ' '};
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        g_sector_buf[3 + i] = static_cast<std::uint8_t>(k_oem_name[i]);
    }

    // Bytes per sector
    write_u16(g_sector_buf, k_bpb_bytes_per_sec, k_sector_size);

    // Sectors per cluster
    g_sector_buf[k_bpb_sec_per_clus] = sec_per_clus;

    // Number of FATs
    g_sector_buf[k_bpb_num_fats] = 2;

    std::uint16_t resvd_sec;
    std::uint32_t root_dir_sec;
    std::uint32_t fat_size_sec;

    if (!use_fat32)
    {
        // FAT16
        resvd_sec = 1;
        std::uint16_t root_entries = 512;

        g_sector_buf[k_bpb_root_ent_cnt] = static_cast<std::uint8_t>(root_entries & 0xFF);
        g_sector_buf[k_bpb_root_ent_cnt + 1] =
            static_cast<std::uint8_t>((root_entries >> 8) & 0xFF);

        root_dir_sec = (root_entries * 32 + k_sector_size - 1) / k_sector_size;

        // Calculate FAT size
        std::uint32_t data_area = total_sectors - resvd_sec - root_dir_sec;
        // FAT16: each FAT entry is 2 bytes, 256 entries per sector
        // fat_size = ceil((data_clusters + 2) * 2 / 512)
        // Approximate: iterate
        fat_size_sec = 1;
        while (true)
        {
            std::uint32_t data_sec = data_area - 2 * fat_size_sec;
            std::uint32_t clusters = data_sec / sec_per_clus;
            std::uint32_t needed = (clusters + 2 + 255) / 256;
            if (needed <= fat_size_sec)
            {
                break;
            }
            fat_size_sec = needed;
            if (fat_size_sec > total_sectors)
            {
                return k_fs_err_invalid;
            }
        }

        write_u16(g_sector_buf, k_bpb_resvd_sec_cnt, resvd_sec);

        if (total_sectors < 65536)
        {
            write_u16(g_sector_buf, k_bpb_tot_sec16, static_cast<std::uint16_t>(total_sectors));
        }
        else
        {
            write_u32(g_sector_buf, k_bpb_tot_sec32, total_sectors);
        }

        write_u16(g_sector_buf, k_bpb_fat_sz16, static_cast<std::uint16_t>(fat_size_sec));
    }
    else
    {
        // FAT32
        resvd_sec = 32;
        root_dir_sec = 0; // FAT32 root dir is in clusters

        // No root entries in BPB for FAT32
        write_u16(g_sector_buf, k_bpb_root_ent_cnt, 0);
        write_u16(g_sector_buf, k_bpb_resvd_sec_cnt, resvd_sec);
        write_u32(g_sector_buf, k_bpb_tot_sec32, total_sectors);

        // Calculate FAT size
        std::uint32_t data_area = total_sectors - resvd_sec;
        fat_size_sec = 1;
        while (true)
        {
            std::uint32_t data_sec = data_area - 2 * fat_size_sec;
            std::uint32_t clusters = data_sec / sec_per_clus;
            std::uint32_t needed = ((clusters + 2) * 4 + k_sector_size - 1) / k_sector_size;
            if (needed <= fat_size_sec)
            {
                break;
            }
            fat_size_sec = needed;
            if (fat_size_sec > total_sectors)
            {
                return k_fs_err_invalid;
            }
        }

        write_u16(g_sector_buf, k_bpb_fat_sz16, 0);
        write_u32(g_sector_buf, k_bpb_fat_sz32, fat_size_sec);
        write_u32(g_sector_buf, k_bpb_root_clus32, 2); // Root dir at cluster 2
    }

    // Media type
    g_sector_buf[21] = 0xF8;

    // Signature
    g_sector_buf[k_bpb_sig510] = 0x55;
    g_sector_buf[k_bpb_sig510 + 1] = 0xAA;

    // Write boot sector
    std::int32_t rc = write_sector(0, g_sector_buf);
    if (rc != 0)
    {
        return k_fs_err_io;
    }

    // Zero FAT tables
    std::uint8_t zero_buf[k_sector_size];
    std::memset(zero_buf, 0, k_sector_size);

    for (std::uint8_t fat = 0; fat < 2; ++fat)
    {
        std::uint32_t fat_base = resvd_sec + fat * fat_size_sec;
        for (std::uint32_t s = 0; s < fat_size_sec; ++s)
        {
            rc = write_sector(fat_base + s, zero_buf);
            if (rc != 0)
            {
                return k_fs_err_io;
            }
        }
    }

    // Write initial FAT entries (cluster 0 and 1 are reserved)
    for (std::uint8_t fat = 0; fat < 2; ++fat)
    {
        std::uint32_t fat_base = resvd_sec + fat * fat_size_sec;
        rc = read_sector(fat_base, g_sector_buf);
        if (rc != 0)
        {
            return k_fs_err_io;
        }

        if (!use_fat32)
        {
            // FAT16: entry 0 = 0xFFF8, entry 1 = 0xFFFF
            write_u16(g_sector_buf, 0, 0xFFF8);
            write_u16(g_sector_buf, 2, 0xFFFF);
        }
        else
        {
            // FAT32: entry 0 = 0x0FFFFFF8, entry 1 = 0x0FFFFFFF, entry 2 = EOC (root dir)
            write_u32(g_sector_buf, 0, 0x0FFFFFF8);
            write_u32(g_sector_buf, 4, 0x0FFFFFFF);
            write_u32(g_sector_buf, 8, 0x0FFFFFFF); // Root dir cluster 2 = EOC
        }

        rc = write_sector(fat_base, g_sector_buf);
        if (rc != 0)
        {
            return k_fs_err_io;
        }
    }

    // Zero root directory area
    if (!use_fat32)
    {
        std::uint32_t root_start = resvd_sec + 2 * fat_size_sec;
        for (std::uint32_t s = 0; s < root_dir_sec; ++s)
        {
            rc = write_sector(root_start + s, zero_buf);
            if (rc != 0)
            {
                return k_fs_err_io;
            }
        }
    }
    else
    {
        // Zero root dir cluster (cluster 2)
        std::uint32_t data_start = resvd_sec + 2 * fat_size_sec;
        for (std::uint32_t s = 0; s < static_cast<std::uint32_t>(sec_per_clus); ++s)
        {
            rc = write_sector(data_start + s, zero_buf);
            if (rc != 0)
            {
                return k_fs_err_io;
            }
        }
    }

    return k_fs_ok;
}

} // namespace fs
} // namespace elysium
