// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file hfsplus_backend.hpp
/// @brief Caller-owned atlas::fs::filesystem_backend adapter over HFS+/HFSX (TN1150).

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/fs/backend.hpp"
#include "atlas/hfsplus/fs_ccm_scratch.hpp"
#include "atlas/hfsplus/hfs_plus_volume.hpp"

#include <cstdint>

namespace atlas::hfsplus
{

/// Caller-owned HFS+/HFSX filesystem_backend (zero heap, zero hidden globals).
class hfsplus_backend final : public fs::filesystem_backend
{
public:
    /// Construct using a caller-supplied arena (e.g., placed in CCM/DTCM on STM32).
    hfsplus_backend(block::block_device& dev,
                    hfsplus_arena& arena,
                    bool case_sensitive_hfsx = false) noexcept;

    hfsplus_backend(const hfsplus_backend&) = delete;
    hfsplus_backend& operator=(const hfsplus_backend&) = delete;

    ~hfsplus_backend() noexcept;

    [[nodiscard]] hfs_plus_volume& raw_volume() noexcept { return m_vol; }
    [[nodiscard]] const hfs_plus_volume& raw_volume() const noexcept { return m_vol; }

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
    [[nodiscard]] core::result<uint64_t> file_id(fs::backend_handle h) noexcept override;

private:
    [[nodiscard]] static core::error map_hfs_error(std::int32_t rc) noexcept;

    block::block_device& m_dev;
    hfsplus_arena& m_arena;
    hfs_plus_volume m_vol{};
    bool m_case_sensitive{false};
    bool m_read_only{false};
};

} // namespace atlas::hfsplus
