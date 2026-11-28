// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// Minimal FAT16/32 filesystem driver.
//
// Provides mount, open, close, read, write, seek, stat, mkdir, remove.
// Designed for embedded use: no heap, no exceptions. All buffers are
// caller-provided or statically allocated.
//
// Thread safety: none. Caller must serialize access (e.g. via IPC service).

#include "fs/types.hpp"

namespace fs
{
// Initialize the filesystem module with a block device.
// Must be called before mount.
void init(block_device* dev);

// Mount the FAT filesystem on the block device.
std::int32_t mount();

// Unmount the filesystem (closes all open files, flushes).
std::int32_t unmount();

// Open a file. path uses '/' separators, 8.3 names only.
// Returns file handle (>= 0) on success, negative error code on failure.
std::int32_t open(const char* path, std::uint32_t flags);

// Close a file handle.
std::int32_t close(std::int32_t handle);

// Read up to 'count' bytes from an open file.
// Returns bytes read (>= 0) on success, negative error code on failure.
std::int32_t read(std::int32_t handle, std::uint8_t* buf, std::uint32_t count);

// Write up to 'count' bytes to an open file.
// Returns bytes written (>= 0) on success, negative error code on failure.
std::int32_t write(std::int32_t handle, const std::uint8_t* buf, std::uint32_t count);

// Seek within a file. Returns new position on success, negative on error.
// This signed 32-bit API supports positions up to INT32_MAX.
std::int32_t seek(std::int32_t handle, std::int32_t offset, std::uint32_t whence);

// Get file information by path.
std::int32_t stat(const char* path, file_stat* out);

// Create a directory.
std::int32_t mkdir(const char* path);

// Remove a file or empty directory.
std::int32_t remove(const char* path);

// Get free space in bytes. Returns negative on error.
std::int32_t free_space(std::uint32_t* free_bytes);

// Format the volume as FAT16 or FAT32 (based on size).
std::int32_t format();

} // namespace fs
