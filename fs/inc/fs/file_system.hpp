// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// Volume strategy table and backend registry.
//
// Each filesystem backend (FAT, LittleFS) registers a VolumeOps table at
// static init. The service looks up a backend by FileSystemType -- no vtable,
// no heap, no RTTI.
//
// Thread safety: registerBackend is for static constructors only. After
// startScheduler, the table is read-only.

#include "fs/types.hpp"

namespace fs
{
enum class file_system_type : std::uint8_t
{
    fat = 0,
    little_fs = 1,
    hfs_plus = 2,
};

static constexpr std::uint32_t k_file_system_type_count = 3;

struct volume_ops
{
    std::int32_t (*bind)(block_device* dev);
    std::int32_t (*mount)();
    std::int32_t (*unmount)();
    // Path arguments must be absolute (requireAbsolutePath).
    // Edge-case error codes and remove-while-open semantics may differ
    // between FAT and LittleFS; see docs/design/phase-31-littlefs.md.
    std::int32_t (*open)(const char* path, std::uint32_t flags);
    std::int32_t (*close)(std::int32_t handle);
    std::int32_t (*read)(std::int32_t handle, std::uint8_t* buf, std::uint32_t count);
    std::int32_t (*write)(std::int32_t handle, const std::uint8_t* buf, std::uint32_t count);
    std::int32_t (*seek)(std::int32_t handle, std::int32_t offset, std::uint32_t whence);
    std::int32_t (*stat)(const char* path, file_stat* out);
    std::int32_t (*mkdir)(const char* path);
    std::int32_t (*remove)(const char* path);
    std::int32_t (*free_space)(std::uint32_t* free_bytes);
    std::int32_t (*format)();
    // Directory enumeration. Handles are non-negative; readdir returns 0 with
    // a filled DirEnt, 0 with empty name means end-of-dir (or use NotFound).
    // Backends that do not support listing return kFsErrInvalid.
    std::int32_t (*opendir)(const char* path);
    std::int32_t (*readdir)(std::int32_t dir_handle, dir_ent* out);
    std::int32_t (*closedir)(std::int32_t dir_handle);
    // Extended attributes. Unsupported backends return kFsErrInvalid.
    // listxattr/getxattr: bufSize==0 returns needed size; else bytes written.
    std::int32_t (*listxattr)(const char* path, char* buf, std::uint32_t buf_size);
    std::int32_t (*getxattr)(const char* path, const char* name, std::uint8_t* buf,
                             std::uint32_t buf_size);
    std::int32_t (*setxattr)(const char* path, const char* name, const std::uint8_t* buf,
                             std::uint32_t buf_size);
    std::int32_t (*removexattr)(const char* path, const char* name);
    // Symlinks / hard links / BSD mode. Unsupported backends → kFsErrInvalid.
    std::int32_t (*symlink)(const char* target, const char* link_path);
    std::int32_t (*readlink)(const char* path, char* buf, std::uint32_t buf_size);
    std::int32_t (*link)(const char* existing_path, const char* new_path);
    std::int32_t (*chmod)(const char* path, std::uint16_t mode);
    std::int32_t (*chown)(const char* path, std::uint32_t uid, std::uint32_t gid);
};

// Called from backend translation units at static init.
void register_backend(file_system_type type, const volume_ops* ops);

// Returns nullptr if that backend was not linked.
const volume_ops* backend(file_system_type type);

// "fat" / "littlefs". Returns kFsErrInvalid and leaves *out unchanged
// on a null or unknown name.
std::int32_t parse_file_system_type(const char* name, file_system_type* out);

// Formats the registered HFS+/HFSX volume. caseSensitive selects HFSX.
// VolumeOps::format() always formats case-insensitive HFS+.
std::int32_t format_hfs_plus(bool case_sensitive = false);

} // namespace fs
