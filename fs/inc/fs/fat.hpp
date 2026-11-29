// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file fat.hpp
/// @brief FAT volume mount and file access.

// Minimal FAT16/32 filesystem driver.
//
// Provides mount, open, close, read, write, seek, stat, mkdir, remove.
// Designed for embedded use: no heap, no exceptions. All buffers are
// caller-provided or statically allocated.
//
// Thread safety: none. Caller must serialize access (e.g. via IPC service).

#include "fs/types.hpp"

namespace elysium
{
namespace fs
{
/// @brief Initialize the filesystem module with a block device. Must be called before mount.
/// @param dev Block device.
// ── volume ───────────────────────────────────────────────────
void init(block_device* dev);

/// @brief Mount the FAT filesystem on the block device.
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t mount();

/// @brief Unmount the filesystem (closes all open files, flushes).
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t unmount();

/// @brief Open a file. path uses '/' separators, 8.3 names only. Returns file handle (>= 0) on
/// success, negative error code on failure.
/// @param path Absolute path.
/// @param flags Open flags.
// ── files ────────────────────────────────────────────────────
[[nodiscard]] std::int32_t open(const char* path, std::uint32_t flags);

/// @brief Close a file handle.
/// @param handle Open handle.
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t close(std::int32_t handle);

/// @brief Read up to 'count' bytes from an open file. Returns bytes read (>= 0) on success,
/// negative error code on failure.
/// @param handle Open handle.
/// @param buf Byte buffer.
/// @param count Number of items.
/// @return The number of bytes read, or a negative error code.
[[nodiscard]] std::int32_t read(std::int32_t handle, std::uint8_t* buf, std::uint32_t count);

/// @brief Write up to 'count' bytes to an open file. Returns bytes written (>= 0) on success,
/// negative error code on failure.
/// @param handle Open handle.
/// @param buf Byte buffer.
/// @param count Number of items.
/// @return The number of bytes written, or a negative error code.
[[nodiscard]] std::int32_t write(std::int32_t handle, const std::uint8_t* buf, std::uint32_t count);

/// @brief Seek within a file. Returns new position on success, negative on error. This signed
/// 32-bit API supports positions up to INT32_MAX.
/// @param handle Open handle.
/// @param offset Byte offset.
/// @param whence Seek origin.
/// @return The new file position, or a negative error code.
[[nodiscard]] std::int32_t seek(std::int32_t handle, std::int32_t offset, std::uint32_t whence);

/// @brief Get file information by path.
/// @param path Absolute path.
/// @param out Result written on success.
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t stat(const char* path, file_stat* out);

/// @brief Create a directory.
/// @param path Absolute path.
/// @return k_ok on success, or a negative error code.
// ── directories ──────────────────────────────────────────────
[[nodiscard]] std::int32_t mkdir(const char* path);

/// @brief Remove a file or empty directory.
/// @param path Absolute path.
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t remove(const char* path);

/// @brief Get free space in bytes. Returns negative on error.
/// @param free_bytes Free space in bytes.
/// @return k_fs_ok on success, or a negative error code.
[[nodiscard]] std::int32_t free_space(std::uint32_t* free_bytes);

/// @brief Format the volume as FAT16 or FAT32 (based on size).
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t format();

} // namespace fs
} // namespace elysium
