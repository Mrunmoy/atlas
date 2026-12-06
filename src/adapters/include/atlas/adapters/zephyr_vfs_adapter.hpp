// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file zephyr_vfs_adapter.hpp
/// @brief Native Zephyr RTOS VFS (`fs_file_system_t`) integration adapter routing Zephyr
///        `fs_open`/`fs_read`/`fs_write`/`fs_stat`/`fs_mkdir`/`fs_unlink`/`fs_rename`/`fs_readdir`
///        calls directly to an `atlas::compat::vfs_bridge`.

#pragma once

#include "atlas/compat/newlib_syscalls.hpp"
#include "atlas/core/error.hpp"

#include <cerrno>
#include <cstdint>
#include <cstring>

#if defined(__ZEPHYR__)
#include <zephyr/fs/fs.h>
#include <zephyr/fs/fs_sys.h>
#endif

namespace atlas::adapters
{

/// Zephyr-compatible VFS dispatch adapter over `atlas::compat::vfs_bridge`.
/// On Zephyr targets (`__ZEPHYR__`), call `make_zephyr_fs_driver()` and register with
/// `fs_register(FS_TYPE_EXTERNAL_BASE, &drv)` to expose any Atlas VFS volume natively to
/// Zephyr's `fs_*` APIs and shell commands.
class zephyr_vfs_driver
{
public:
    explicit zephyr_vfs_driver(const compat::vfs_bridge& bridge) noexcept
        : m_bridge(bridge)
    {
    }

    [[nodiscard]] static int to_zephyr_errno(core::error e) noexcept
    {
        switch (e)
        {
            case core::error::ok: return 0;
            case core::error::not_found: return -ENOENT;
            case core::error::already_exists: return -EEXIST;
            case core::error::not_a_directory: return -ENOTDIR;
            case core::error::is_a_directory: return -EISDIR;
            case core::error::directory_not_empty: return -ENOTEMPTY;
            case core::error::no_space: return -ENOSPC;
            case core::error::read_only: return -EROFS;
            case core::error::invalid_argument: return -EINVAL;
            case core::error::handle_exhausted: return -EMFILE;
            case core::error::busy:
            case core::error::sharing_violation: return -EBUSY;
            case core::error::unsupported: return -ENOTSUP;
            default: return -EIO;
        }
    }

    /// Open a file using Zephyr-style flags (`read`, `write`, `create`, `append`).
    [[nodiscard]] int z_open(vfs::file_handle& out_handle,
                             const char* path,
                             bool read,
                             bool write,
                             bool create,
                             bool append) const noexcept
    {
        if (!m_bridge.valid() || path == nullptr)
        {
            return -EINVAL;
        }
        fs::open_flags f = fs::open_flags::none;
        if (read)
        {
            f = f | fs::open_flags::read;
        }
        if (write)
        {
            f = f | fs::open_flags::write;
        }
        if (create)
        {
            f = f | fs::open_flags::create;
        }
        if (append)
        {
            f = f | fs::open_flags::append;
        }
        auto res = m_bridge.open_fn(m_bridge.ctx, path, f);
        if (!res.has_value())
        {
            return to_zephyr_errno(res.err());
        }
        out_handle = res.value();
        return 0;
    }

    [[nodiscard]] int z_close(vfs::file_handle h) const noexcept
    {
        return to_zephyr_errno(m_bridge.close_fn(m_bridge.ctx, h));
    }

    [[nodiscard]] std::ptrdiff_t z_read(vfs::file_handle h,
                                        void* dst,
                                        std::size_t size) const noexcept
    {
        auto r = m_bridge.read_fn(m_bridge.ctx, h,
                                  std::span<uint8_t>(static_cast<uint8_t*>(dst), size));
        return r.has_value() ? static_cast<std::ptrdiff_t>(r.value()) : to_zephyr_errno(r.err());
    }

    [[nodiscard]] std::ptrdiff_t z_write(vfs::file_handle h,
                                         const void* src,
                                         std::size_t size) const noexcept
    {
        auto w = m_bridge.write_fn(m_bridge.ctx, h,
                                   std::span<const uint8_t>(static_cast<const uint8_t*>(src), size));
        return w.has_value() ? static_cast<std::ptrdiff_t>(w.value()) : to_zephyr_errno(w.err());
    }

    [[nodiscard]] int z_lseek(vfs::file_handle h, int64_t off, fs::seek_origin whence) const noexcept
    {
        auto s = m_bridge.seek_fn(m_bridge.ctx, h, off, whence);
        return s.has_value() ? 0 : to_zephyr_errno(s.err());
    }

    [[nodiscard]] int z_truncate(vfs::file_handle h, uint64_t size) const noexcept
    {
        return to_zephyr_errno(m_bridge.truncate_fn(m_bridge.ctx, h, size));
    }

    [[nodiscard]] int z_sync(vfs::file_handle h) const noexcept
    {
        return to_zephyr_errno(m_bridge.sync_fn(m_bridge.ctx, h));
    }

    [[nodiscard]] int z_mkdir(const char* path) const noexcept
    {
        return to_zephyr_errno(m_bridge.mkdir_fn(m_bridge.ctx, path));
    }

    [[nodiscard]] int z_unlink(const char* path) const noexcept
    {
        return to_zephyr_errno(m_bridge.unlink_fn(m_bridge.ctx, path));
    }

    [[nodiscard]] int z_rename(const char* from, const char* to) const noexcept
    {
        return to_zephyr_errno(m_bridge.rename_fn(m_bridge.ctx, from, to));
    }

    [[nodiscard]] int z_stat(const char* path, fs::file_status& out) const noexcept
    {
        auto r = m_bridge.stat_fn(m_bridge.ctx, path);
        if (!r.has_value())
        {
            return to_zephyr_errno(r.err());
        }
        out = r.value();
        return 0;
    }

#if defined(__ZEPHYR__)
    /// Build a native Zephyr `fs_file_system_t` descriptor pointing `fs_mount_t::fs_data`
    /// to a caller-owned `zephyr_vfs_driver*`.
    [[nodiscard]] static fs_file_system_t make_zephyr_fs_driver() noexcept
    {
        fs_file_system_t drv{};
        drv.open = [](struct fs_file_t* filp, const char* fs_path, fs_mode_t flags) -> int {
            auto* self = static_cast<zephyr_vfs_driver*>(filp->mp->fs_data);
            vfs::file_handle h{};
            const int rc = self->z_open(h, fs_path, (flags & FS_O_READ) != 0,
                                        (flags & FS_O_WRITE) != 0, (flags & FS_O_CREATE) != 0,
                                        (flags & FS_O_APPEND) != 0);
            if (rc == 0)
            {
                const uintptr_t packed =
                    (static_cast<uintptr_t>(h.generation) << 16U) | static_cast<uintptr_t>(h.slot);
                filp->filep = reinterpret_cast<void*>(packed);
            }
            return rc;
        };
        drv.close = [](struct fs_file_t* filp) -> int {
            auto* self = static_cast<zephyr_vfs_driver*>(filp->mp->fs_data);
            const uintptr_t packed = reinterpret_cast<uintptr_t>(filp->filep);
            const vfs::file_handle h{.slot = static_cast<uint16_t>(packed & 0xFFFFU),
                                     .generation = static_cast<uint16_t>((packed >> 16U) & 0xFFFFU)};
            filp->filep = nullptr;
            return self->z_close(h);
        };
        drv.read = [](struct fs_file_t* filp, void* dest, size_t nbytes) -> ssize_t {
            auto* self = static_cast<zephyr_vfs_driver*>(filp->mp->fs_data);
            const uintptr_t packed = reinterpret_cast<uintptr_t>(filp->filep);
            const vfs::file_handle h{.slot = static_cast<uint16_t>(packed & 0xFFFFU),
                                     .generation = static_cast<uint16_t>((packed >> 16U) & 0xFFFFU)};
            return static_cast<ssize_t>(self->z_read(h, dest, nbytes));
        };
        drv.write = [](struct fs_file_t* filp, const void* src, size_t nbytes) -> ssize_t {
            auto* self = static_cast<zephyr_vfs_driver*>(filp->mp->fs_data);
            const uintptr_t packed = reinterpret_cast<uintptr_t>(filp->filep);
            const vfs::file_handle h{.slot = static_cast<uint16_t>(packed & 0xFFFFU),
                                     .generation = static_cast<uint16_t>((packed >> 16U) & 0xFFFFU)};
            return static_cast<ssize_t>(self->z_write(h, src, nbytes));
        };
        drv.mkdir = [](struct fs_mount_t* mp, const char* name) -> int {
            return static_cast<zephyr_vfs_driver*>(mp->fs_data)->z_mkdir(name);
        };
        drv.unlink = [](struct fs_mount_t* mp, const char* name) -> int {
            return static_cast<zephyr_vfs_driver*>(mp->fs_data)->z_unlink(name);
        };
        drv.rename = [](struct fs_mount_t* mp, const char* from, const char* to) -> int {
            return static_cast<zephyr_vfs_driver*>(mp->fs_data)->z_rename(from, to);
        };
        return drv;
    }
#endif

private:
    compat::vfs_bridge m_bridge;
};

} // namespace atlas::adapters
