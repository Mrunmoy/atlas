// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// Shared filesystem types: flags, errors, stat, and the block-device table.
// Backends (FAT, LittleFS) and adapters (SDIO, mocks) depend on this header
// only -- not on each other.
//
// Thread safety: none. The filesystem service serializes access.

#include <cstdint>

namespace fs
{
static constexpr std::uint32_t k_max_open_files = 8;
static constexpr std::uint32_t k_max_open_dirs = 4;
static constexpr std::uint32_t k_sector_size = 512;
// Absolute / relative path buffer for open/mkdir/stat (stack-friendly).
static constexpr std::uint32_t k_max_path_len = 64;
// HFS+ catalog names: up to 255 UTF-16 units -> <= 765 UTF-8 bytes + NUL.
// Kept separate from kMaxPathLen so readdir can surface Mac-created names.
static constexpr std::uint32_t k_max_dir_ent_name_len = 768;

static constexpr std::uint32_t k_fs_read = 0x01;
static constexpr std::uint32_t k_fs_write = 0x02;
static constexpr std::uint32_t k_fs_create = 0x04;
static constexpr std::uint32_t k_fs_append = 0x08;
static constexpr std::uint32_t k_fs_trunc = 0x10;
// HFS+ resource fork (ignored by backends that have only a data fork).
static constexpr std::uint32_t k_fs_rsrc_fork = 0x20;

static constexpr std::uint32_t k_seek_set = 0;
static constexpr std::uint32_t k_seek_cur = 1;
static constexpr std::uint32_t k_seek_end = 2;

static constexpr std::uint8_t k_attr_read_only = 0x01;
static constexpr std::uint8_t k_attr_hidden = 0x02;
static constexpr std::uint8_t k_attr_system = 0x04;
static constexpr std::uint8_t k_attr_volume_id = 0x08;
static constexpr std::uint8_t k_attr_directory = 0x10;
static constexpr std::uint8_t k_attr_archive = 0x20;

static constexpr std::int32_t k_fs_ok = 0;
static constexpr std::int32_t k_fs_err_io = -1;
static constexpr std::int32_t k_fs_err_no_card = -2;
static constexpr std::int32_t k_fs_err_not_mounted = -3;
static constexpr std::int32_t k_fs_err_not_found = -4;
static constexpr std::int32_t k_fs_err_no_space = -5;
static constexpr std::int32_t k_fs_err_invalid = -6;
static constexpr std::int32_t k_fs_err_corrupt = -7;
static constexpr std::int32_t k_fs_err_no_handle = -8;
static constexpr std::int32_t k_fs_err_exists = -9;
static constexpr std::int32_t k_fs_err_not_empty = -10;
static constexpr std::int32_t k_fs_err_is_dir = -11;
static constexpr std::int32_t k_fs_err_read_only = -12;
static constexpr std::int32_t k_fs_err_disk_full = -13;
static constexpr std::int32_t k_fs_err_busy = -14;

// VolumeOps paths are absolute: non-null and start with '/'. Relative
// names are invalid on every backend so IPC does not change meaning
// when the DTB switches FAT vs LittleFS.
inline std::int32_t require_absolute_path(const char* path)
{
    if (path == nullptr || path[0] != '/')
    {
        return k_fs_err_invalid;
    }
    return k_fs_ok;
}

// POSIX-ish mode bits (TN1150 HFSPlusBSDInfo.fileMode). Backends without
// permissions leave mode/uid/gid at zero.
static constexpr std::uint16_t k_s_ifmt = 0170000;
static constexpr std::uint16_t k_s_if_dir = 0040000;
static constexpr std::uint16_t k_s_if_reg = 0100000;
static constexpr std::uint16_t k_s_if_lnk = 0120000;

struct file_stat
{
    std::uint32_t size;
    std::uint8_t attributes;
    std::uint16_t mode;
    std::uint32_t uid;
    std::uint32_t gid;
};

// One directory entry from readdir(). name is UTF-8, NUL-terminated.
struct dir_ent
{
    char name[k_max_dir_ent_name_len];
    std::uint8_t attributes;
    std::uint32_t size;
    std::uint32_t cnid;
};

struct block_device
{
    std::int32_t (*read)(std::uint32_t sector, std::uint8_t* buf, std::uint32_t count);
    std::int32_t (*write)(std::uint32_t sector, const std::uint8_t* buf, std::uint32_t count);
    std::uint32_t (*sector_count)();
    void* context;
};

} // namespace fs
