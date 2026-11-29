// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file file_system.hpp
/// @brief Volume operations shared by FAT, LittleFS, and HFS+.

// Volume strategy table and backend registry.
//
// Each filesystem backend (FAT, LittleFS) registers a volume_ops table at
// static init. The service looks up a backend by file_system_type -- no vtable,
// no heap, no RTTI.
//
// Thread safety: register_backend is for static constructors only. After
// startScheduler, the table is read-only.

#include "fs/types.hpp"

namespace elysium
{
namespace fs
{
/// @brief FAT, LittleFS, or HFS+.
// ── types ────────────────────────────────────────────────────
enum class file_system_type : std::uint8_t
{
    fat = 0,
    little_fs = 1,
    hfs_plus = 2,
};

/// @brief File system type count.
static constexpr std::uint32_t k_file_system_type_count = 3;

/// @brief Operations a filesystem backend implements.
struct volume_ops
{
    /// @brief Bind the volume to a block device.
    /// @param dev Block device.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*bind)(block_device* dev);
    /// @brief Mount the bound volume.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*mount)();
    /// @brief Unmount the volume.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*unmount)();
    /// @brief Path arguments must be absolute (require_absolute_path). Edge-case error codes and
    /// remove-while-open semantics may differ between FAT and LittleFS; see
    /// docs/design/phase-31-littlefs.md.
    /// @param path Absolute path.
    /// @param flags Open flags.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*open)(const char* path, std::uint32_t flags);
    /// @brief Close a file handle.
    /// @param handle Open handle.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*close)(std::int32_t handle);
    /// @brief Read bytes or sectors.
    /// @param handle Open handle.
    /// @param buf Byte buffer.
    /// @param count Number of bytes or sectors.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*read)(std::int32_t handle, std::uint8_t* buf, std::uint32_t count);
    /// @brief Write bytes or sectors.
    /// @param handle Open handle.
    /// @param buf Byte buffer.
    /// @param count Number of bytes or sectors.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*write)(std::int32_t handle, const std::uint8_t* buf, std::uint32_t count);
    /// @brief Move the file position.
    /// @param handle Open handle.
    /// @param offset Byte offset.
    /// @param whence Seek origin.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*seek)(std::int32_t handle, std::int32_t offset, std::uint32_t whence);
    /// @brief Read file status.
    /// @param path Absolute path.
    /// @param out Result written on success.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*stat)(const char* path, file_stat* out);
    /// @brief Create a directory.
    /// @param path Absolute path.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*mkdir)(const char* path);
    /// @brief Remove a file or an empty directory.
    /// @param path Absolute path.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*remove)(const char* path);
    /// @brief Report free space in bytes.
    /// @param free_bytes Free space in bytes.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*free_space)(std::uint32_t* free_bytes);
    /// @brief Format the volume.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*format)();
    /// @brief Directory enumeration. Handles are non-negative; readdir returns 0 with a filled
    /// dir_ent, 0 with empty name means end-of-dir (or use NotFound). Backends that do not support
    /// listing return k_fs_err_invalid.
    /// @param path Absolute path.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*opendir)(const char* path);
    /// @brief Read the next directory entry.
    /// @param dir_handle Directory handle.
    /// @param out Result written on success.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*readdir)(std::int32_t dir_handle, dir_ent* out);
    /// @brief Close a directory handle.
    /// @param dir_handle Directory handle.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*closedir)(std::int32_t dir_handle);
    /// @brief Extended attributes. Unsupported backends return k_fs_err_invalid.
    /// listxattr and getxattr: buf_size == 0 returns the needed size.
    /// @param path Absolute path.
    /// @param buf Byte buffer.
    /// @param buf_size Buffer size in bytes.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*listxattr)(const char* path, char* buf, std::uint32_t buf_size);
    /// @brief Read one extended attribute.
    /// @param path Absolute path.
    /// @param name Attribute name.
    /// @param buf Byte buffer.
    /// @param buf_size Buffer size in bytes.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*getxattr)(const char* path, const char* name, std::uint8_t* buf,
                             std::uint32_t buf_size);
    /// @brief Write one extended attribute.
    /// @param path Absolute path.
    /// @param name Attribute name.
    /// @param buf Byte buffer.
    /// @param buf_size Buffer size in bytes.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*setxattr)(const char* path, const char* name, const std::uint8_t* buf,
                             std::uint32_t buf_size);
    /// @brief Remove one extended attribute.
    /// @param path Absolute path.
    /// @param name Attribute name.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*removexattr)(const char* path, const char* name);
    /// @brief Symlinks / hard links / BSD mode. Unsupported backends → k_fs_err_invalid.
    /// @param target Symbolic link target.
    /// @param link_path Path of the new link.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*symlink)(const char* target, const char* link_path);
    /// @brief Read a symbolic link target.
    /// @param path Absolute path.
    /// @param buf Byte buffer.
    /// @param buf_size Buffer size in bytes.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*readlink)(const char* path, char* buf, std::uint32_t buf_size);
    /// @brief Create a hard link.
    /// @param existing_path Existing file path.
    /// @param new_path New link path.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*link)(const char* existing_path, const char* new_path);
    /// @brief Set the file mode.
    /// @param path Absolute path.
    /// @param mode Permission bits.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*chmod)(const char* path, std::uint16_t mode);
    /// @brief Set the file owner and group.
    /// @param path Absolute path.
    /// @param uid User id.
    /// @param gid Group id.
    /// @return k_ok on success, or a negative error code.
    std::int32_t (*chown)(const char* path, std::uint32_t uid, std::uint32_t gid);
};

/// @brief Called from backend translation units at static init.
/// @param type Filesystem type.
/// @param ops Volume operations.
// ── registry ─────────────────────────────────────────────────
void register_backend(file_system_type type, const volume_ops* ops);

/// @brief Returns nullptr if that backend was not linked.
/// @param type Filesystem type.
/// @return The filesystem operation table.
const volume_ops* backend(file_system_type type);

/// @brief "fat" or "littlefs". Returns k_fs_err_invalid, and leaves *out
/// unchanged, when the name is null or unknown.
/// @param name Filesystem name.
/// @param out Result written on success.
/// @return k_fs_ok on success, or a negative error code.
[[nodiscard]] std::int32_t parse_file_system_type(const char* name, file_system_type* out);

/// @brief Formats the registered HFS+ or HFSX volume. case_sensitive selects
/// HFSX. volume_ops::format() always formats case-insensitive HFS+.
/// @param case_sensitive True for a case-sensitive HFSX volume.
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t format_hfs_plus(bool case_sensitive = false);

} // namespace fs
} // namespace elysium
