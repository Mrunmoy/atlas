// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file backend.hpp
/// @brief Caller-owned, zero-allocation filesystem backend contract (used by FAT, LittleFS, HFS+, and external backends).

#pragma once

#include "atlas/core/error.hpp"
#include "atlas/core/fixed_string.hpp"
#include "atlas/core/result.hpp"
#include "atlas/partition/mbr.hpp"

#include <cstdint>
#include <span>
#include <string_view>

namespace atlas::fs
{

/// Maximum filename length in directory entries.
inline constexpr std::size_t k_max_name_len = 255U;

/// Maximum canonical path length in Atlas Strict profile.
inline constexpr std::size_t k_max_path_len = 256U;

/// Bitmask of file open flags.
enum class open_flags : uint32_t
{
    none = 0U,
    read = 1U << 0U,
    write = 1U << 1U,
    create = 1U << 2U,
    exclusive = 1U << 3U,
    truncate = 1U << 4U,
    append = 1U << 5U,
};

[[nodiscard]] constexpr open_flags operator|(open_flags a, open_flags b) noexcept
{
    return static_cast<open_flags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

[[nodiscard]] constexpr open_flags operator&(open_flags a, open_flags b) noexcept
{
    return static_cast<open_flags>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}

[[nodiscard]] constexpr bool has_flag(open_flags set, open_flags flag) noexcept
{
    return (static_cast<uint32_t>(set) & static_cast<uint32_t>(flag)) != 0U;
}

/// Seek origin matching POSIX SEEK_SET / SEEK_CUR / SEEK_END.
enum class seek_origin : uint8_t
{
    set = 0U,
    cur = 1U,
    end = 2U,
};

/// File node type.
enum class file_type : uint8_t
{
    none = 0U,
    regular = 1U,
    directory = 2U,
    symlink = 3U,
    other = 4U,
};

/// Concurrency model honestly declared by each filesystem backend.
enum class concurrency_mode : uint8_t
{
    /// Backend internal state requires volume-level mutual exclusion (e.g., LittleFS, FatFs).
    volume_serialized = 0U,
    /// Backend allows concurrent read-only data I/O when no mutation is active.
    concurrent_read_serialized_write = 1U,
    /// Backend supports fine-grained per-file locking internally.
    fine_grained = 2U,
};

/// Durability model honestly declared by each filesystem backend.
enum class durability_model : uint8_t
{
    /// Copy-on-write or journaled metadata atomic across power loss (e.g., LittleFS, journaled HFS+).
    power_loss_atomic = 0U,
    /// Non-journaled filesystem (e.g., FAT16/32): sync() flushes sectors, but mid-mutation power loss can orphan clusters.
    non_journaled = 1U,
};

/// Metadata returned by stat().
struct file_status
{
    file_type type{file_type::none};
    uint64_t size{0U};
    uint64_t mtime_unix_s{0U};
    uint32_t permissions{0644U};
};

/// Directory entry returned by readdir().
struct dir_entry
{
    core::fixed_string<k_max_name_len> name{};
    file_type type{file_type::none};
    uint64_t size{0U};
};

/// Volume capacity and free-space statistics (64-bit).
struct space_info
{
    uint64_t capacity_bytes{0U};
    uint64_t free_bytes{0U};
    uint64_t available_bytes{0U};
    uint32_t block_size{512U};
};

/// Backend capability descriptor.
struct backend_capabilities
{
    std::string_view fs_name{};
    concurrency_mode concurrency{concurrency_mode::volume_serialized};
    durability_model durability{durability_model::non_journaled};
    uint64_t max_file_size{0U};
    uint32_t max_name_len{255U};
    bool supports_rename{true};
    bool supports_truncate{true};
    bool supports_case_sensitive{true};
};

/// Opaque backend-local file/directory slot handle.
struct backend_handle
{
    uint32_t id{UINT32_MAX};

    [[nodiscard]] constexpr bool valid() const noexcept
    {
        return id != UINT32_MAX;
    }
};

/// Abstract caller-owned filesystem backend interface (zero heap, zero hidden globals).
/// All paths passed to a backend are volume-relative canonical paths starting with '/' (e.g., "/dir/file.txt").
class filesystem_backend
{
public:
    [[nodiscard]] virtual backend_capabilities capabilities() const noexcept = 0;

    [[nodiscard]] virtual core::error mount(bool read_only = false) noexcept = 0;
    [[nodiscard]] virtual core::error unmount() noexcept = 0;
    [[nodiscard]] virtual bool is_mounted() const noexcept = 0;

    /// Destructive format; MUST return error::authorization_required unless auth.confirmed is true.
    [[nodiscard]] virtual core::error format(
        partition::destructive_authorization auth) noexcept = 0;

    [[nodiscard]] virtual core::result<space_info> statvfs() noexcept = 0;
    [[nodiscard]] virtual core::result<file_status> stat(std::string_view path) noexcept = 0;

    [[nodiscard]] virtual core::result<backend_handle> open(std::string_view path,
                                                            open_flags flags) noexcept = 0;
    [[nodiscard]] virtual core::error close(backend_handle h) noexcept = 0;
    [[nodiscard]] virtual core::result<std::size_t> read(backend_handle h,
                                                         std::span<uint8_t> out) noexcept = 0;
    [[nodiscard]] virtual core::result<std::size_t> write(backend_handle h,
                                                          std::span<const uint8_t> data) noexcept = 0;
    [[nodiscard]] virtual core::result<uint64_t> seek(backend_handle h,
                                                      int64_t offset,
                                                      seek_origin origin) noexcept = 0;
    [[nodiscard]] virtual core::result<uint64_t> tell(backend_handle h) noexcept = 0;
    [[nodiscard]] virtual core::error truncate(backend_handle h, uint64_t new_size) noexcept = 0;
    [[nodiscard]] virtual core::error sync_file(backend_handle h) noexcept = 0;
    [[nodiscard]] virtual core::error sync_volume() noexcept = 0;

    [[nodiscard]] virtual core::error mkdir(std::string_view path) noexcept = 0;
    [[nodiscard]] virtual core::error rmdir(std::string_view path) noexcept = 0;
    [[nodiscard]] virtual core::error unlink(std::string_view path) noexcept = 0;
    [[nodiscard]] virtual core::error rename(std::string_view old_path,
                                             std::string_view new_path) noexcept = 0;

    [[nodiscard]] virtual core::result<backend_handle> opendir(std::string_view path) noexcept = 0;
    /// Read next directory entry; returns `true` if entry populated, `false` at end-of-directory.
    [[nodiscard]] virtual core::result<bool> readdir(backend_handle dir_h,
                                                     dir_entry& out) noexcept = 0;
    [[nodiscard]] virtual core::error closedir(backend_handle dir_h) noexcept = 0;

protected:
    ~filesystem_backend() = default;
};

} // namespace atlas::fs
