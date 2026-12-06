// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file littlefs_volume.hpp
/// @brief Caller-owned, zero-allocation LittleFS v2.11.2 volume over block_device or raw_flash_device.

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/block/raw_flash_device.hpp"
#include "atlas/core/error.hpp"
#include "atlas/fs/backend.hpp"

#include "lfs.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace atlas::littlefs
{

/// Configuration for a caller-owned LittleFS volume instance.
struct volume_config
{
    uint32_t block_size{512U};
    uint32_t cache_size{512U};
    uint32_t lookahead_size{64U};
    int32_t block_cycles{500};
};

/// Caller-owned LittleFS v2.11.2 filesystem backend (LFS_NO_MALLOC, zero globals).
class littlefs_volume final : public fs::filesystem_backend
{
public:
    static constexpr std::size_t k_max_open_files = 8U;
    static constexpr std::size_t k_max_open_dirs = 4U;
    static constexpr std::size_t k_max_cache_size = 512U;
    static constexpr std::size_t k_max_lookahead_size = 64U;

    explicit littlefs_volume(block::block_device& dev,
                             volume_config cfg = {}) noexcept;

    explicit littlefs_volume(block::raw_flash_device& flash,
                             volume_config cfg = {}) noexcept;

    littlefs_volume(const littlefs_volume&) = delete;
    littlefs_volume& operator=(const littlefs_volume&) = delete;

    ~littlefs_volume() noexcept;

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
    [[nodiscard]] core::result<uint64_t> seek(fs::backend_handle h,
                                              int64_t offset,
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
    static int bd_read(const lfs_config* c, lfs_block_t block, lfs_off_t off, void* buffer,
                       lfs_size_t size) noexcept;
    static int bd_prog(const lfs_config* c, lfs_block_t block, lfs_off_t off, const void* buffer,
                       lfs_size_t size) noexcept;
    static int bd_erase(const lfs_config* c, lfs_block_t block) noexcept;
    static int bd_sync(const lfs_config* c) noexcept;

    [[nodiscard]] core::error configure_lfs() noexcept;
    [[nodiscard]] static core::error map_lfs_error(int err) noexcept;

    struct file_slot
    {
        lfs_file_t file{};
        lfs_file_config cfg{};
        std::array<uint8_t, k_max_cache_size> cache{};
        bool active{false};
        bool writable{false};
    };

    struct dir_slot
    {
        lfs_dir_t dir{};
        bool active{false};
    };

    block::block_device* m_block_dev{nullptr};
    block::raw_flash_device* m_flash_dev{nullptr};
    volume_config m_user_cfg{};
    lfs_t m_lfs{};
    lfs_config m_lfs_cfg{};
    std::array<uint8_t, k_max_cache_size> m_read_buf{};
    std::array<uint8_t, k_max_cache_size> m_prog_buf{};
    std::array<uint8_t, k_max_lookahead_size> m_lookahead_buf{};
    std::array<uint8_t, 512U> m_sector_scratch{};
    std::array<file_slot, k_max_open_files> m_files{};
    std::array<dir_slot, k_max_open_dirs> m_dirs{};
    bool m_mounted{false};
    bool m_read_only{false};
};

} // namespace atlas::littlefs
