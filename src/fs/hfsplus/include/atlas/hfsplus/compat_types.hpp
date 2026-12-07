// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file compat_types.hpp
/// @brief Internal HFS+ status codes, open flags, and Atlas block_device alias.

#pragma once

#include "atlas/block/block_device.hpp"

#include <cstdint>

namespace atlas::hfsplus
{

using block_device = atlas::block::block_device;

static constexpr std::uint32_t k_max_open_files = 8U;
static constexpr std::uint32_t k_max_open_dirs = 4U;
static constexpr std::uint32_t k_sector_size = 512U;
static constexpr std::uint32_t k_max_path_len = 256U;
static constexpr std::uint32_t k_max_dir_ent_name_len = 768U;

static constexpr std::uint32_t k_fs_read = 0x01U;
static constexpr std::uint32_t k_fs_write = 0x02U;
static constexpr std::uint32_t k_fs_create = 0x04U;
static constexpr std::uint32_t k_fs_append = 0x08U;
static constexpr std::uint32_t k_fs_trunc = 0x10U;
static constexpr std::uint32_t k_fs_rsrc_fork = 0x20U;

static constexpr std::uint32_t k_seek_set = 0U;
static constexpr std::uint32_t k_seek_cur = 1U;
static constexpr std::uint32_t k_seek_end = 2U;

static constexpr std::uint8_t k_attr_read_only = 0x01U;
static constexpr std::uint8_t k_attr_hidden = 0x02U;
static constexpr std::uint8_t k_attr_system = 0x04U;
static constexpr std::uint8_t k_attr_volume_id = 0x08U;
static constexpr std::uint8_t k_attr_directory = 0x10U;
static constexpr std::uint8_t k_attr_archive = 0x20U;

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

static constexpr std::uint16_t k_s_ifmt = 0170000U;
static constexpr std::uint16_t k_s_if_reg = 0100000U;
static constexpr std::uint16_t k_s_if_dir = 0040000U;
static constexpr std::uint16_t k_s_if_lnk = 0120000U;

[[nodiscard]] inline std::int32_t require_absolute_path(const char* path) noexcept
{
    if (path == nullptr || path[0] != '/')
    {
        return k_fs_err_invalid;
    }
    return k_fs_ok;
}

struct file_stat
{
    std::uint32_t size{0U};
    std::uint8_t attributes{0U};
    std::uint16_t mode{0U};
    std::uint32_t uid{0U};
    std::uint32_t gid{0U};
    std::uint32_t cnid{0U};
};

struct dir_ent
{
    char name[k_max_dir_ent_name_len]{};
    std::uint32_t size{0U};
    std::uint8_t attributes{0U};
    std::uint32_t cnid{0U};
};

} // namespace atlas::hfsplus
