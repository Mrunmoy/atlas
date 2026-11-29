// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file types.hpp
/// @brief Shared file status and block device types.

// Shared filesystem types: flags, errors, stat, and the block-device table.
// Backends (FAT, LittleFS) and adapters (SDIO, mocks) depend on this header
// only -- not on each other.
//
// Thread safety: none. The filesystem service serializes access.

#include <cstdint>

namespace elysium
{
namespace fs
{
/// @brief Max open files.
// ── limits ───────────────────────────────────────────────────
static constexpr std::uint32_t k_max_open_files = 8;
/// @brief Max open dirs.
static constexpr std::uint32_t k_max_open_dirs = 4;
/// @brief Sector size.
static constexpr std::uint32_t k_sector_size = 512;
/// @brief Absolute / relative path buffer for open/mkdir/stat (stack-friendly).
static constexpr std::uint32_t k_max_path_len = 64;
/// @brief HFS+ catalog names: up to 255 UTF-16 units -> <= 765 UTF-8 bytes + NUL. Kept separate
/// from k_max_path_len so readdir can surface Mac-created names.
static constexpr std::uint32_t k_max_dir_ent_name_len = 768;

/// @brief Read fs.
// ── flags ────────────────────────────────────────────────────
static constexpr std::uint32_t k_fs_read = 0x01;
/// @brief Write fs.
static constexpr std::uint32_t k_fs_write = 0x02;
/// @brief Create fs.
static constexpr std::uint32_t k_fs_create = 0x04;
/// @brief Fs append.
static constexpr std::uint32_t k_fs_append = 0x08;
/// @brief Fs trunc.
static constexpr std::uint32_t k_fs_trunc = 0x10;
/// @brief HFS+ resource fork (ignored by backends that have only a data fork).
static constexpr std::uint32_t k_fs_rsrc_fork = 0x20;

/// @brief Seek set.
static constexpr std::uint32_t k_seek_set = 0;
/// @brief Seek cur.
static constexpr std::uint32_t k_seek_cur = 1;
/// @brief Seek end.
static constexpr std::uint32_t k_seek_end = 2;

/// @brief Attr read only.
static constexpr std::uint8_t k_attr_read_only = 0x01;
/// @brief Attr hidden.
static constexpr std::uint8_t k_attr_hidden = 0x02;
/// @brief Attr system.
static constexpr std::uint8_t k_attr_system = 0x04;
/// @brief Attr volume id.
static constexpr std::uint8_t k_attr_volume_id = 0x08;
/// @brief Attr directory.
static constexpr std::uint8_t k_attr_directory = 0x10;
/// @brief Attr archive.
static constexpr std::uint8_t k_attr_archive = 0x20;

/// @brief Fs ok.
// ── status ───────────────────────────────────────────────────
static constexpr std::int32_t k_fs_ok = 0;
/// @brief Fs err io.
static constexpr std::int32_t k_fs_err_io = -1;
/// @brief Fs err no card.
static constexpr std::int32_t k_fs_err_no_card = -2;
/// @brief Fs err not mounted.
static constexpr std::int32_t k_fs_err_not_mounted = -3;
/// @brief Fs err not found.
static constexpr std::int32_t k_fs_err_not_found = -4;
/// @brief Fs err no space.
static constexpr std::int32_t k_fs_err_no_space = -5;
/// @brief Fs err invalid.
static constexpr std::int32_t k_fs_err_invalid = -6;
/// @brief Fs err corrupt.
static constexpr std::int32_t k_fs_err_corrupt = -7;
/// @brief Handle fs err no.
static constexpr std::int32_t k_fs_err_no_handle = -8;
/// @brief Fs err exists.
static constexpr std::int32_t k_fs_err_exists = -9;
/// @brief Fs err not empty.
static constexpr std::int32_t k_fs_err_not_empty = -10;
/// @brief Fs err is dir.
static constexpr std::int32_t k_fs_err_is_dir = -11;
/// @brief Fs err read only.
static constexpr std::int32_t k_fs_err_read_only = -12;
/// @brief Fs err disk full.
static constexpr std::int32_t k_fs_err_disk_full = -13;
/// @brief Fs err busy.
static constexpr std::int32_t k_fs_err_busy = -14;

/// @brief volume_ops paths are absolute: non-null and start with '/'. Relative names are invalid on
/// every backend so IPC does not change meaning when the DTB switches FAT vs LittleFS.
/// @param path Absolute path.
/// @return k_ok on success, or a negative error code.
// ── paths ────────────────────────────────────────────────────
[[nodiscard]] inline std::int32_t require_absolute_path(const char* path)
{
    if (path == nullptr || path[0] != '/')
    {
        return k_fs_err_invalid;
    }
    return k_fs_ok;
}

/// @brief POSIX-ish mode bits (TN1150 HFSPlusBSDInfo.file_mode). Backends without permissions leave
/// mode/uid/gid at zero.
static constexpr std::uint16_t k_s_ifmt = 0170000;
/// @brief S if dir.
static constexpr std::uint16_t k_s_if_dir = 0040000;
/// @brief S if reg.
static constexpr std::uint16_t k_s_if_reg = 0100000;
/// @brief S if lnk.
static constexpr std::uint16_t k_s_if_lnk = 0120000;

/// @brief File size, type, and identifiers.
// ── records ──────────────────────────────────────────────────
struct file_stat
{
    std::uint32_t size;
    std::uint8_t attributes;
    std::uint16_t mode;
    std::uint32_t uid;
    std::uint32_t gid;
};

/// @brief One directory entry from readdir(). name is UTF-8, NUL-terminated.
struct dir_ent
{
    char name[k_max_dir_ent_name_len];
    std::uint8_t attributes;
    std::uint32_t size;
    std::uint32_t cnid;
};

/// @brief Sector read and write operations.
struct block_device
{
    /// @brief Read sectors into a buffer.
    /// @param sector First sector.
    /// @param buf Byte buffer.
    /// @param count Number of bytes or sectors.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*read)(std::uint32_t sector, std::uint8_t* buf, std::uint32_t count);
    /// @brief Write sectors from a buffer.
    /// @param sector First sector.
    /// @param buf Byte buffer.
    /// @param count Number of bytes or sectors.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*write)(std::uint32_t sector, const std::uint8_t* buf, std::uint32_t count);
    /// @brief Return the number of sectors.
    /// @return The sector count.
    std::uint32_t (*sector_count)();
    void* context;
};

} // namespace fs
} // namespace elysium
