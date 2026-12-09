// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file fuse_mount.hpp
/// @brief Linux FUSE3 adapter mounting any Atlas VFS instance so standard `std::filesystem`,
///        `std::fstream`, and libc stdio operate directly on Atlas-managed storage.

#pragma once

#include "atlas/compat/newlib_syscalls.hpp"
#include "atlas/core/error.hpp"

#include <atomic>
#include <string>
#include <string_view>
#include <thread>

struct fuse;
struct fuse_operations;

namespace atlas::adapters
{

/// Returns the FUSE3 operations table backed by `compat::vfs_bridge` (stored in
/// `fuse_get_context()->private_data`).
[[nodiscard]] const fuse_operations& atlas_fuse_operations() noexcept;

/// RAII Linux FUSE3 mount session exposing an Atlas VFS instance at a host mountpoint.
/// Supports Hybrid access: standard C++ (`std::filesystem`, `std::fstream`, `fopen`) through
/// the mountpoint and native `atlas::filesystem` through the same `vfs_instance` concurrently
/// (provided the VFS instance is configured with thread-safe `posix_mutex` locks).
class fuse_mount_session
{
public:
    fuse_mount_session() noexcept = default;
    ~fuse_mount_session() noexcept;

    fuse_mount_session(const fuse_mount_session&) = delete;
    fuse_mount_session& operator=(const fuse_mount_session&) = delete;

    /// Mount `bridge` at existing directory `mountpoint` and start the FUSE3 worker thread.
    [[nodiscard]] core::error start(const compat::vfs_bridge& bridge,
                                    std::string_view mountpoint) noexcept;

    /// Gracefully unmount and join the FUSE3 worker thread.
    void stop() noexcept;

    [[nodiscard]] bool running() const noexcept
    {
        return m_running.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::string_view mountpoint() const noexcept
    {
        return m_mountpoint;
    }

private:
    compat::vfs_bridge m_bridge{};
    std::string m_mountpoint{};
    struct fuse* m_fuse{nullptr};
    std::thread m_worker{};
    std::atomic<bool> m_running{false};
};

} // namespace atlas::adapters
