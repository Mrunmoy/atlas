// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file fat_volume.hpp
/// @brief Caller-owned, zero-allocation FAT16/FAT32 filesystem backend (FATGEN103).

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/error.hpp"
#include "atlas/fs/backend.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace atlas::fat
{

/// Caller-owned FAT16/FAT32 volume instance (zero heap, zero hidden globals).
class fat_volume final : public fs::filesystem_backend
{
public:
    static constexpr std::size_t k_max_open_files = 8U;
    static constexpr std::size_t k_max_open_dirs = 4U;
    static constexpr uint32_t k_sector_size = 512U;

    explicit fat_volume(block::block_device& dev) noexcept;
    fat_volume(const fat_volume&) = delete;
    fat_volume& operator=(const fat_volume&) = delete;

    ~fat_volume() noexcept;

    [[nodiscard]] fs::backend_capabilities capabilities() const noexcept override;

    [[nodiscard]] core::error mount(bool read_only = false) noexcept override;
    [[nodiscard]] core::error unmount() noexcept override;
    [[nodiscard]] bool is_mounted() const noexcept override;

    [[nodiscard]] core::error format(partition::destructive_authorization auth) noexcept override;

    [[nodiscard]] core::result<fs::space_info> statvfs() noexcept override;
    [[nodiscard]] core::result<fs::file_status> stat(std::string_view path) noexcept override;

    [[nodiscard]] core::result<fs::backend_handle> open(std::string_view path,
                                                        fs::open_flags flags) noexcept override;
    [[nodiscard]] core::error close(fs::backend_handle h) noexcept override;
    [[nodiscard]] core::result<std::size_t> read(fs::backend_handle h,
                                                 std::span<uint8_t> out) noexcept override;
    [[nodiscard]] core::result<std::size_t> write(fs::backend_handle h,
                                                  std::span<const uint8_t> data) noexcept override;
    [[nodiscard]] core::result<uint64_t> seek(fs::backend_handle h, int64_t offset,
                                              fs::seek_origin origin) noexcept override;
    [[nodiscard]] core::result<uint64_t> tell(fs::backend_handle h) noexcept override;
    [[nodiscard]] core::error truncate(fs::backend_handle h, uint64_t new_size) noexcept override;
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

private:
    enum class fat_type : uint8_t
    {
        unknown = 0U,
        fat16 = 1U,
        fat32 = 2U,
    };

    struct file_handle
    {
        bool in_use{false};
        fs::open_flags flags{fs::open_flags::none};
        uint32_t start_cluster{0U};
        uint32_t current_cluster{0U};
        uint32_t cluster_offset{0U};
        uint32_t position{0U};
        uint32_t size{0U};
        uint32_t persisted_start_cluster{0U};
        uint32_t persisted_size{0U};
        uint32_t dir_sector{0U};
        uint32_t dir_offset{0U};
        bool dirty{false};
        bool is_dir{false};
    };

    struct lfn_state
    {
        bool active{false};
        uint8_t expected_ord{0U};
        uint8_t checksum{0U};
        uint8_t slot_count{0U};
        std::array<char, fs::k_max_name_len + 1U> buf{};
        std::size_t max_len{0U};
    };

    struct dir_slot_loc
    {
        uint32_t sector{0U};
        uint32_t offset{0U};
    };

    struct dir_match
    {
        uint32_t sector{0U};
        uint32_t offset{0U};
        uint8_t entry[32]{};
        uint8_t lfn_count{0U};
        std::array<dir_slot_loc, 20U> lfn_slots{};
    };

    struct dir_handle
    {
        bool in_use{false};
        bool is_fat16_root{false};
        uint32_t current_sector{0U};
        uint32_t sectors_remaining{0U};
        uint32_t current_cluster{0U};
        uint32_t sector_in_cluster{0U};
        uint32_t entry_offset{0U};
        lfn_state lfn{};
    };

    struct state
    {
        bool mounted{false};
        bool read_only{false};
        fat_type type{fat_type::unknown};

        uint16_t bytes_per_sec{0U};
        uint8_t sec_per_clus{0U};
        uint16_t resvd_sec_cnt{0U};
        uint8_t num_fats{0U};
        uint16_t root_ent_cnt{0U};
        uint32_t total_sectors{0U};
        uint32_t fat_size{0U};
        uint32_t root_cluster{0U};

        uint32_t fat_start_sector{0U};
        uint32_t root_dir_start_sector{0U};
        uint32_t root_dir_sectors{0U};
        uint32_t data_start_sector{0U};
        uint32_t data_clusters{0U};
        uint32_t cluster_size{0U};
        uint32_t next_free_cluster{2U};
        uint32_t max_transfer_sectors{0U};
        uint32_t free_cluster_count{0U};
        uint32_t fat_cache_seq{0U};
        uint32_t data_cache_seq{0U};
        uint16_t fsinfo_sector{0U};
        bool free_count_valid{false};
        bool fsinfo_free_unknown{true};

        std::array<file_handle, k_max_open_files> files{};
        std::array<dir_handle, k_max_open_dirs> dirs{};
    };

    static constexpr std::size_t k_fat_cache_slots = 10U;
    static constexpr std::size_t k_data_cache_slots = 2U;

    struct fat_cache_meta
    {
        uint32_t sec_offset{0U};
        uint32_t last_use{0U};
        bool valid{false};
        bool dirty{false};
    };

    struct data_cache_meta
    {
        uint32_t lba{0U};
        uint32_t last_use{0U};
        bool valid{false};
        bool dirty{false};
    };

    // Internal FAT helpers (instance methods — zero globals)
    [[nodiscard]] bool is_valid_cluster(uint32_t cluster) const noexcept;
    [[nodiscard]] uint32_t cluster_to_sector(uint32_t cluster) const noexcept;
    [[nodiscard]] bool is_eoc(uint32_t value) const noexcept;
    [[nodiscard]] bool is_free_cluster(uint32_t value) const noexcept;
    [[nodiscard]] uint32_t read_fat_entry_at(const uint8_t* sec_buf,
                                             uint32_t idx_in_sec) const noexcept;
    void write_fat_entry_at(uint8_t* sec_buf, uint32_t idx_in_sec, uint32_t value) const noexcept;
    [[nodiscard]] core::error read_sector(uint32_t sector, uint8_t* buf) noexcept;
    [[nodiscard]] core::error write_sector(uint32_t sector, const uint8_t* buf) noexcept;

    [[nodiscard]] uint8_t* fat_slot_ptr(std::size_t idx) noexcept;
    [[nodiscard]] const uint8_t* fat_slot_ptr(std::size_t idx) const noexcept;
    [[nodiscard]] std::size_t find_fat_cache_slot(uint32_t sec_offset) const noexcept;
    [[nodiscard]] core::error flush_fat_slot(std::size_t idx) noexcept;
    [[nodiscard]] core::error fat_cache_get(uint32_t sec_offset, std::size_t& out_idx) noexcept;
    [[nodiscard]] core::error flush_fat_cache() noexcept;
    [[nodiscard]] bool has_dirty_fat_cache() const noexcept;
    [[nodiscard]] core::error invalidate_fsinfo_free_count() noexcept;

    [[nodiscard]] uint8_t* data_slot_ptr(std::size_t idx) noexcept;
    [[nodiscard]] std::size_t find_data_cache_slot(uint32_t lba) const noexcept;
    [[nodiscard]] core::error flush_data_slot(std::size_t idx) noexcept;
    [[nodiscard]] core::error flush_data_cache() noexcept;
    [[nodiscard]] core::error flush_data_cache_range(uint32_t lba_start, uint32_t count) noexcept;
    void invalidate_data_cache_range(uint32_t lba_start, uint32_t count) noexcept;
    [[nodiscard]] core::error data_cache_get_for_read(uint32_t lba, std::size_t& out_idx) noexcept;
    [[nodiscard]] core::error data_cache_get_for_write(uint32_t lba, bool need_read,
                                                       std::size_t& out_idx) noexcept;
    [[nodiscard]] bool has_dirty_data_cache() const noexcept;
    void invalidate_caches() noexcept;

    [[nodiscard]] core::error fat_read(uint32_t cluster, uint32_t& value) noexcept;
    [[nodiscard]] core::error fat_write(uint32_t cluster, uint32_t value) noexcept;
    [[nodiscard]] core::error alloc_cluster(uint32_t& out_cluster) noexcept;
    [[nodiscard]] core::error free_chain(uint32_t cluster) noexcept;
    [[nodiscard]] core::error find_in_dir(uint32_t cluster, const uint8_t* fat_name,
                                          uint32_t& out_sector, uint32_t& out_offset,
                                          uint8_t* out_entry) noexcept;
    [[nodiscard]] core::error find_in_dir_name(uint32_t cluster, std::string_view name,
                                               dir_match& out) noexcept;
    [[nodiscard]] core::error find_free_slots(uint32_t cluster, uint32_t count,
                                              std::span<dir_slot_loc> out_slots) noexcept;
    [[nodiscard]] core::error generate_short_alias(uint32_t cluster, std::string_view name,
                                                   uint8_t out_short[11]) noexcept;
    [[nodiscard]] core::error create_dir_entry(uint32_t cluster, std::string_view name,
                                               uint8_t attr, uint32_t first_cluster,
                                               uint32_t file_size, uint32_t& out_sector,
                                               uint32_t& out_offset,
                                               uint8_t* out_short_entry = nullptr) noexcept;
    [[nodiscard]] core::error delete_dir_match(const dir_match& match) noexcept;
    [[nodiscard]] core::error find_free_entry(uint32_t cluster, uint32_t& out_sector,
                                              uint32_t& out_offset) noexcept;
    [[nodiscard]] core::error write_dir_entry(uint32_t sector, uint32_t offset,
                                              const uint8_t* entry) noexcept;
    [[nodiscard]] core::error resolve_path(std::string_view path, uint32_t& parent_cluster,
                                           std::string_view& leaf_name) noexcept;
    [[nodiscard]] core::error update_dir_entry_size(file_handle& fh) noexcept;
    [[nodiscard]] core::error follow_chain(uint32_t start_cluster, uint32_t target_offset,
                                           uint32_t& out_cluster,
                                           uint32_t& out_cluster_offset) noexcept;
    [[nodiscard]] core::error is_dir_empty(uint32_t cluster, bool& empty) noexcept;

    block::block_device& m_dev;
    state m_fs{};
    alignas(8) std::array<uint8_t, k_sector_size> m_sector_buf{};
    alignas(8) std::array<uint8_t, k_fat_cache_slots * k_sector_size> m_fat_cache_data{};
    std::array<fat_cache_meta, k_fat_cache_slots> m_fat_cache_meta{};
    alignas(8) std::array<uint8_t, k_data_cache_slots * k_sector_size> m_data_cache_data{};
    std::array<data_cache_meta, k_data_cache_slots> m_data_cache_meta{};
};

} // namespace atlas::fat
