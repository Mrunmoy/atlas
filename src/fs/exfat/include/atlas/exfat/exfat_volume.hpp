// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file exfat_volume.hpp
/// @brief Caller-owned, zero-allocation native exFAT filesystem backend.

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/error.hpp"
#include "atlas/core/result.hpp"
#include "atlas/exfat/exfat_types.hpp"
#include "atlas/fs/backend.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace atlas::exfat
{

/// Optional formatting parameters for exfat_volume::format().
struct format_options
{
    /// Sectors per cluster (0 = auto-select based on volume size; must be power of two if non-zero).
    uint32_t sectors_per_cluster{0U};
    /// 32-bit volume serial number written to Main/Backup Boot Sectors.
    uint32_t volume_serial{0x41544C53U};
    /// Volume label (up to 11 UTF-16 code units; empty omits 0x83 Volume Label entry).
    std::string_view volume_label{"ATLAS_EXFAT"};
    /// Partition start LBA written to Boot Sector PartitionOffset field.
    uint64_t partition_offset{0U};
};

/// Single non-identity Unicode BMP uppercase mapping (cp -> upper).
struct upcase_mapping
{
    uint16_t from{0U};
    uint16_t to{0U};
};

/// Logical cluster chain descriptor (used for directories and files).
struct chain_desc
{
    uint32_t first_cluster{0U};
    uint64_t data_length{0U};
    bool no_fat_chain{false};
    bool is_root{false};
};

/// Open file slot stored inside caller-owned exfat_arena.
struct file_slot
{
    bool in_use{false};
    fs::open_flags flags{fs::open_flags::none};

    uint32_t first_cluster{0U};
    uint64_t data_length{0U};
    uint64_t valid_data_length{0U};
    uint32_t allocated_clusters{0U};
    bool no_fat_chain{true};

    uint64_t position{0U};
    uint32_t cached_cluster{0U};
    uint32_t cached_cluster_index{0U};

    // Location of this file's 0x85/0xC0/0xC1 entry set in its parent directory
    chain_desc parent_dir{};
    uint64_t entry_slot_idx{0U};
    uint8_t secondary_count{0U};

    bool dirty{false};
};

/// Open directory iteration slot stored inside caller-owned exfat_arena.
struct dir_slot
{
    bool in_use{false};
    chain_desc dir{};
    uint64_t next_slot_idx{0U};
};

/// Caller-owned, zero-allocation working memory arena for a single exfat_volume.
/// All sector buffers, FAT/bitmap sector caches, decoded Up-Case mappings, and handle
/// tables reside inline in this struct — zero heap allocation, zero hidden globals.
struct exfat_arena
{
    static constexpr uint32_t k_max_sector_size = 4096U;
    static constexpr std::size_t k_max_open_files = 8U;
    static constexpr std::size_t k_max_open_dirs = 4U;
    static constexpr std::size_t k_max_upcase_mappings = 2048U;

    alignas(8) std::array<uint8_t, k_max_sector_size> sector_buf{};
    alignas(8) std::array<uint8_t, k_max_sector_size> fat_buf{};
    alignas(8) std::array<uint8_t, k_max_sector_size> bitmap_buf{};
    alignas(8) std::array<uint8_t, k_max_sector_size> aux_buf{};

    // O(1) Up-Case lookup for U+0000..U+00FF
    std::array<uint16_t, 256U> upcase_latin1{};
    // Sorted non-identity Up-Case mappings for U+0100..U+FFFF (binary-searched)
    std::array<upcase_mapping, k_max_upcase_mappings> upcase_extra{};
    std::size_t upcase_extra_count{0U};
    bool upcase_loaded{false};

    std::array<file_slot, k_max_open_files> files{};
    std::array<dir_slot, k_max_open_dirs> dirs{};

    void reset() noexcept
    {
        for (uint16_t i = 0U; i < 256U; ++i)
        {
            upcase_latin1[i] = i;
        }
        upcase_extra_count = 0U;
        upcase_loaded = false;
        for (auto& f : files)
        {
            f = file_slot{};
        }
        for (auto& d : dirs)
        {
            d = dir_slot{};
        }
    }
};

/// Caller-owned native exFAT filesystem backend (Microsoft exFAT Specification).
class exfat_volume final : public fs::filesystem_backend
{
public:
    exfat_volume(block::block_device& dev, exfat_arena& arena) noexcept;
    exfat_volume(const exfat_volume&) = delete;
    exfat_volume& operator=(const exfat_volume&) = delete;
    exfat_volume(exfat_volume&&) = delete;
    exfat_volume& operator=(exfat_volume&&) = delete;

    ~exfat_volume() noexcept;

    [[nodiscard]] fs::backend_capabilities capabilities() const noexcept override;

    [[nodiscard]] core::error mount(bool read_only = false) noexcept override;
    [[nodiscard]] core::error unmount() noexcept override;
    [[nodiscard]] bool is_mounted() const noexcept override;

    [[nodiscard]] core::error format(partition::destructive_authorization auth) noexcept override;
    [[nodiscard]] core::error format(partition::destructive_authorization auth,
                                     const format_options& opts) noexcept;

    [[nodiscard]] core::result<fs::space_info> statvfs() noexcept override;
    [[nodiscard]] core::result<fs::file_status> stat(std::string_view path) noexcept override;

    [[nodiscard]] core::result<fs::backend_handle> open(std::string_view path,
                                                        fs::open_flags flags) noexcept override;
    [[nodiscard]] core::error close(fs::backend_handle h) noexcept override;
    [[nodiscard]] core::result<std::size_t> read(fs::backend_handle h,
                                                 std::span<uint8_t> out) noexcept override;
    [[nodiscard]] core::result<std::size_t> write(fs::backend_handle h,
                                                  std::span<const uint8_t> data) noexcept override;
    [[nodiscard]] core::result<uint64_t> seek(fs::backend_handle h,
                                              int64_t offset,
                                              fs::seek_origin origin) noexcept override;
    [[nodiscard]] core::result<uint64_t> tell(fs::backend_handle h) noexcept override;
    [[nodiscard]] core::error truncate(fs::backend_handle h, uint64_t new_size) noexcept override;
    [[nodiscard]] core::error preallocate(fs::backend_handle h,
                                          uint64_t new_size) noexcept override;
    [[nodiscard]] core::error sync_file(fs::backend_handle h) noexcept override;
    [[nodiscard]] core::error sync_volume() noexcept override;

    [[nodiscard]] core::error mkdir(std::string_view path) noexcept override;
    [[nodiscard]] core::error rmdir(std::string_view path) noexcept override;
    [[nodiscard]] core::error unlink(std::string_view path) noexcept override;
    [[nodiscard]] core::error rename(std::string_view old_path,
                                     std::string_view new_path) noexcept override;

    [[nodiscard]] core::result<fs::backend_handle> opendir(std::string_view path) noexcept override;
    [[nodiscard]] core::result<bool> readdir(fs::backend_handle dir_h,
                                             fs::dir_entry& out) noexcept override;
    [[nodiscard]] core::error closedir(fs::backend_handle dir_h) noexcept override;

    // ── Diagnostic / inspection accessors ────────────────────────────────────

    [[nodiscard]] const boot_sector& boot() const noexcept { return m_boot; }
    [[nodiscard]] bool is_read_only() const noexcept { return m_read_only; }
    [[nodiscard]] bool was_dirty_on_mount() const noexcept { return m_was_dirty_on_mount; }
    [[nodiscard]] bool used_backup_boot() const noexcept { return m_used_backup_boot; }
    [[nodiscard]] uint32_t upcase_checksum() const noexcept { return m_upcase.checksum; }

    /// Up-case a single UTF-16 BMP code unit using the mounted volume's Up-Case Table.
    [[nodiscard]] uint16_t upcase_char(uint16_t cp) const noexcept;

private:
    struct dir_match
    {
        chain_desc parent_dir{};
        uint64_t slot_idx{0U};
        file_entry_info info{};
        std::array<uint16_t, k_max_name_chars> utf16_name{};
    };

    struct resolved_dir
    {
        chain_desc dir{};
        bool has_parent{false};
        chain_desc parent_dir{};
        uint64_t parent_slot_idx{0U};
        uint8_t parent_secondary_count{0U};
    };

    // Boot region helpers
    [[nodiscard]] core::error load_boot_region(uint64_t base_sector,
                                               boot_sector& out) noexcept;
    [[nodiscard]] core::error set_volume_dirty(bool dirty) noexcept;

    // Geometry & cluster helpers
    [[nodiscard]] bool is_valid_cluster(uint32_t cluster) const noexcept;
    [[nodiscard]] uint64_t cluster_to_sector(uint32_t cluster) const noexcept;
    [[nodiscard]] uint32_t active_fat_offset() const noexcept;

    // Raw sector I/O
    [[nodiscard]] core::error read_sector_raw(uint64_t lba, uint8_t* dst) noexcept;
    [[nodiscard]] core::error write_sector_raw(uint64_t lba, const uint8_t* src) noexcept;
    [[nodiscard]] core::error zero_cluster(uint32_t cluster) noexcept;

    // FAT cache & chain operations
    [[nodiscard]] core::error fat_load_sector(uint64_t sector_lba) noexcept;
    [[nodiscard]] core::error fat_flush() noexcept;
    [[nodiscard]] core::error fat_read(uint32_t cluster, uint32_t& out_next) noexcept;
    [[nodiscard]] core::error fat_write(uint32_t cluster, uint32_t value) noexcept;
    [[nodiscard]] core::error chain_next_cluster(const chain_desc& chain,
                                                 uint32_t current_cluster,
                                                 uint32_t& out_next) noexcept;
    [[nodiscard]] core::error chain_cluster_at(const chain_desc& chain,
                                               uint32_t cluster_index,
                                               uint32_t& out_cluster) noexcept;
    [[nodiscard]] core::error chain_count_clusters(const chain_desc& chain,
                                                   uint32_t& out_count) noexcept;

    // Allocation Bitmap cache & allocation operations
    [[nodiscard]] core::error bitmap_sector_for_byte(uint64_t byte_offset,
                                                     uint64_t& out_lba) noexcept;
    [[nodiscard]] core::error bitmap_load_sector(uint64_t lba) noexcept;
    [[nodiscard]] core::error bitmap_flush() noexcept;
    [[nodiscard]] core::error bitmap_get(uint32_t cluster, bool& out_allocated) noexcept;
    [[nodiscard]] core::error bitmap_set(uint32_t cluster, bool allocated) noexcept;
    [[nodiscard]] core::error count_free_clusters() noexcept;
    [[nodiscard]] core::error alloc_cluster(uint32_t hint, uint32_t& out_cluster) noexcept;
    [[nodiscard]] core::error alloc_contiguous_run(uint32_t count,
                                                   uint32_t& out_first) noexcept;
    [[nodiscard]] core::error materialize_fat_chain(uint32_t first_cluster,
                                                    uint32_t count) noexcept;
    [[nodiscard]] core::error free_clusters(uint32_t first_cluster,
                                            uint32_t count_if_no_fat_chain,
                                            bool no_fat_chain) noexcept;

    // Up-Case Table loading & comparison
    [[nodiscard]] core::error load_upcase_table() noexcept;
    [[nodiscard]] bool names_equal_ci(std::span<const uint16_t> a,
                                      std::span<const uint16_t> b) const noexcept;
    [[nodiscard]] uint16_t hash_utf16_name(std::span<const uint16_t> name) const noexcept;

    // Directory entry I/O (logical 32-byte slot addressing across sectors/clusters)
    [[nodiscard]] core::error dir_slot_location(const chain_desc& dir,
                                                uint64_t slot_idx,
                                                uint64_t& out_lba,
                                                uint32_t& out_offset) noexcept;
    [[nodiscard]] core::error dir_read_slot(const chain_desc& dir,
                                            uint64_t slot_idx,
                                            uint8_t out[k_dir_entry_size]) noexcept;
    [[nodiscard]] core::error dir_write_slot(const chain_desc& dir,
                                             uint64_t slot_idx,
                                             const uint8_t in[k_dir_entry_size]) noexcept;
    [[nodiscard]] core::error dir_read_entry_set(const chain_desc& dir,
                                                 uint64_t slot_idx,
                                                 file_entry_info& out_info,
                                                 std::array<uint16_t, k_max_name_chars>& out_name,
                                                 uint64_t& out_slots_consumed) noexcept;
    [[nodiscard]] core::error dir_find(const chain_desc& dir,
                                       std::span<const uint16_t> target_name,
                                       dir_match& out) noexcept;
    [[nodiscard]] core::error dir_grow(resolved_dir& rdir) noexcept;
    [[nodiscard]] core::error dir_find_free_slots(resolved_dir& rdir,
                                                  uint32_t needed,
                                                  uint64_t& out_start_slot) noexcept;
    [[nodiscard]] core::error dir_create_entry_set(resolved_dir& rdir,
                                                   std::span<const uint16_t> utf16_name,
                                                   const file_entry_info& info,
                                                   uint64_t& out_slot_idx,
                                                   uint8_t& out_secondary_count) noexcept;
    [[nodiscard]] core::error dir_update_entry_set_meta(const chain_desc& parent_dir,
                                                        uint64_t slot_idx,
                                                        uint8_t secondary_count,
                                                        uint32_t first_cluster,
                                                        uint64_t data_length,
                                                        uint64_t valid_data_length,
                                                        uint8_t general_secondary_flags) noexcept;
    [[nodiscard]] core::error dir_delete_entry_set(const chain_desc& parent_dir,
                                                   uint64_t slot_idx,
                                                   uint8_t secondary_count) noexcept;
    [[nodiscard]] core::error dir_is_empty(const chain_desc& dir, bool& out_empty) noexcept;

    // Path resolution
    [[nodiscard]] core::error resolve_parent_dir(std::string_view path,
                                                 resolved_dir& out_parent,
                                                 std::string_view& out_leaf) noexcept;
    [[nodiscard]] core::error resolve_directory(std::string_view path,
                                                resolved_dir& out_dir) noexcept;

    // Open file helpers
    [[nodiscard]] core::error flush_file_metadata(file_slot& fh) noexcept;
    [[nodiscard]] core::error ensure_file_clusters(file_slot& fh,
                                                   uint32_t target_clusters,
                                                   bool allow_no_fat_chain) noexcept;
    [[nodiscard]] core::error zero_fill_file_range(file_slot& fh,
                                                   uint64_t start_off,
                                                   uint64_t end_off) noexcept;
    [[nodiscard]] bool is_file_open(const chain_desc& parent_dir,
                                    uint64_t slot_idx) const noexcept;
    [[nodiscard]] chain_desc root_chain() const noexcept;

    block::block_device& m_dev;
    exfat_arena& m_arena;

    bool m_mounted{false};
    bool m_read_only{false};
    bool m_was_dirty_on_mount{false};
    bool m_used_backup_boot{false};

    boot_sector m_boot{};
    uint32_t m_bytes_per_sector{512U};
    uint32_t m_sectors_per_cluster{1U};
    uint32_t m_bytes_per_cluster{512U};

    alloc_bitmap_entry m_bitmap{};
    upcase_table_entry m_upcase{};

    uint32_t m_next_alloc_cluster{k_first_data_cluster};
    uint64_t m_free_clusters{0U};

    // Single-sector FAT cache state
    uint64_t m_fat_buf_lba{UINT64_MAX};
    bool m_fat_buf_dirty{false};

    // Single-sector Allocation Bitmap cache state
    uint64_t m_bitmap_buf_lba{UINT64_MAX};
    bool m_bitmap_buf_dirty{false};
};

} // namespace atlas::exfat
