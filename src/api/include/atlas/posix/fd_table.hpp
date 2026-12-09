// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file fd_table.hpp
/// @brief Bounded POSIX-compatible file descriptor table over any Atlas VFS instance (zero heap).

#pragma once

#include "atlas/core/error.hpp"
#include "atlas/core/sync.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace atlas::posix
{

/// Portable POSIX open flags subset (decoupled from host <fcntl.h> values for bare-metal
/// portability).
inline constexpr int k_o_rdonly = 0x0000;
inline constexpr int k_o_wronly = 0x0001;
inline constexpr int k_o_rdwr = 0x0002;
inline constexpr int k_o_creat = 0x0040;
inline constexpr int k_o_excl = 0x0080;
inline constexpr int k_o_trunc = 0x0200;
inline constexpr int k_o_append = 0x0400;

inline constexpr int k_seek_set = 0;
inline constexpr int k_seek_cur = 1;
inline constexpr int k_seek_end = 2;

/// Convert Atlas core::error into standard POSIX errno.
[[nodiscard]] constexpr int to_errno(core::error err) noexcept
{
    switch (err)
    {
        case core::error::ok: return 0;
        case core::error::invalid_argument: return EINVAL;
        case core::error::not_found: return ENOENT;
        case core::error::already_exists: return EEXIST;
        case core::error::not_a_directory: return ENOTDIR;
        case core::error::is_a_directory: return EISDIR;
        case core::error::directory_not_empty: return ENOTEMPTY;
        case core::error::name_too_long:
        case core::error::path_too_long: return ENAMETOOLONG;
        case core::error::permission_denied:
        case core::error::sharing_violation: return EACCES;
        case core::error::read_only: return EROFS;
        case core::error::busy: return EBUSY;
        case core::error::not_mounted:
        case core::error::device_removed:
        case core::error::device_not_ready: return ENODEV;
        case core::error::no_space: return ENOSPC;
        case core::error::handle_exhausted: return EMFILE;
        case core::error::unsupported: return ENOSYS;
        case core::error::timeout: return ETIMEDOUT;
        case core::error::cancelled: return ECANCELED;
        case core::error::io_error:
        case core::error::partial_transfer:
        case core::error::corrupt_data:
        case core::error::corrupt_metadata:
        case core::error::indeterminate_write:
        default: return EIO;
    }
}

/// Caller-owned bounded POSIX descriptor table (FDs start at 3 to avoid colliding with
/// stdin/stdout/stderr).
template <typename VfsType, std::size_t MaxFds = 16U>
class fd_table
{
public:
    static constexpr int k_fd_base = 3;

    explicit fd_table(VfsType& vfs, core::mutex_interface* mtx = nullptr) noexcept
        : m_vfs(vfs)
        , m_mtx(mtx)
    {
    }

    [[nodiscard]] int open(const char* path, int flags, int& out_errno) noexcept
    {
        if (path == nullptr)
        {
            out_errno = EINVAL;
            return -1;
        }
        fs::open_flags vf = fs::open_flags::none;
        const int acc = flags & 0x0003;
        if (acc == k_o_rdwr)
        {
            vf = vf | fs::open_flags::read | fs::open_flags::write;
        }
        else if (acc == k_o_wronly)
        {
            vf = vf | fs::open_flags::write;
        }
        else
        {
            vf = vf | fs::open_flags::read;
        }
        if ((flags & k_o_creat) != 0)
        {
            vf = vf | fs::open_flags::create;
        }
        if ((flags & k_o_excl) != 0)
        {
            vf = vf | fs::open_flags::exclusive;
        }
        if ((flags & k_o_trunc) != 0)
        {
            vf = vf | fs::open_flags::truncate;
        }
        if ((flags & k_o_append) != 0)
        {
            vf = vf | fs::open_flags::append;
        }

        std::size_t slot = MaxFds;
        {
            const core::scoped_lock guard(m_mtx);
            for (std::size_t i = 0; i < MaxFds; ++i)
            {
                if (!m_fds[i].in_use)
                {
                    slot = i;
                    m_fds[i].in_use = true;
                    break;
                }
            }
        }
        if (slot >= MaxFds)
        {
            out_errno = EMFILE;
            return -1;
        }

        auto h = m_vfs.open(std::string_view(path), vf, vfs::share_mode::read_write);
        if (!h.has_value())
        {
            const core::scoped_lock guard(m_mtx);
            m_fds[slot].in_use = false;
            out_errno = to_errno(h.err());
            return -1;
        }

        const core::scoped_lock guard(m_mtx);
        m_fds[slot].handle = h.value();
        out_errno = 0;
        return k_fd_base + static_cast<int>(slot);
    }

    [[nodiscard]] int close(int fd, int& out_errno) noexcept
    {
        vfs::file_handle h{};
        {
            const core::scoped_lock guard(m_mtx);
            const std::size_t idx = to_slot(fd);
            if (idx >= MaxFds || !m_fds[idx].in_use)
            {
                out_errno = EBADF;
                return -1;
            }
            h = m_fds[idx].handle;
            m_fds[idx].in_use = false;
            m_fds[idx].handle = {};
        }
        const core::error err = m_vfs.close(h);
        out_errno = to_errno(err);
        return (err == core::error::ok) ? 0 : -1;
    }

    [[nodiscard]] int64_t read(int fd, void* buf, std::size_t count, int& out_errno) noexcept
    {
        vfs::file_handle h{};
        if (!lookup_fd(fd, h))
        {
            out_errno = EBADF;
            return -1;
        }
        auto res = m_vfs.read(h, std::span<uint8_t>(static_cast<uint8_t*>(buf), count));
        if (!res.has_value())
        {
            out_errno = to_errno(res.err());
            return -1;
        }
        out_errno = 0;
        return static_cast<int64_t>(res.value());
    }

    [[nodiscard]] int64_t write(int fd, const void* buf, std::size_t count, int& out_errno) noexcept
    {
        vfs::file_handle h{};
        if (!lookup_fd(fd, h))
        {
            out_errno = EBADF;
            return -1;
        }
        auto res =
            m_vfs.write(h, std::span<const uint8_t>(static_cast<const uint8_t*>(buf), count));
        if (!res.has_value())
        {
            out_errno = to_errno(res.err());
            return -1;
        }
        out_errno = 0;
        return static_cast<int64_t>(res.value());
    }

    [[nodiscard]] int64_t lseek(int fd, int64_t offset, int whence, int& out_errno) noexcept
    {
        vfs::file_handle h{};
        if (!lookup_fd(fd, h))
        {
            out_errno = EBADF;
            return -1;
        }
        fs::seek_origin orig = fs::seek_origin::set;
        if (whence == k_seek_cur)
        {
            orig = fs::seek_origin::cur;
        }
        else if (whence == k_seek_end)
        {
            orig = fs::seek_origin::end;
        }
        auto res = m_vfs.seek(h, offset, orig);
        if (!res.has_value())
        {
            out_errno = to_errno(res.err());
            return -1;
        }
        out_errno = 0;
        return static_cast<int64_t>(res.value());
    }

    [[nodiscard]] int fsync(int fd, int& out_errno) noexcept
    {
        vfs::file_handle h{};
        if (!lookup_fd(fd, h))
        {
            out_errno = EBADF;
            return -1;
        }
        const core::error err = m_vfs.sync(h);
        out_errno = to_errno(err);
        return (err == core::error::ok) ? 0 : -1;
    }

    [[nodiscard]] int unlink(const char* path, int& out_errno) noexcept
    {
        const core::error err = (path != nullptr) ? m_vfs.unlink(std::string_view(path))
                                                  : core::error::invalid_argument;
        out_errno = to_errno(err);
        return (err == core::error::ok) ? 0 : -1;
    }

    [[nodiscard]] int rename(const char* old_p, const char* new_p, int& out_errno) noexcept
    {
        const core::error err = (old_p != nullptr && new_p != nullptr)
                                    ? m_vfs.rename(std::string_view(old_p), std::string_view(new_p))
                                    : core::error::invalid_argument;
        out_errno = to_errno(err);
        return (err == core::error::ok) ? 0 : -1;
    }

private:
    struct entry
    {
        bool in_use{false};
        vfs::file_handle handle{};
    };

    [[nodiscard]] static constexpr std::size_t to_slot(int fd) noexcept
    {
        return (fd >= k_fd_base) ? static_cast<std::size_t>(fd - k_fd_base) : MaxFds;
    }

    [[nodiscard]] bool lookup_fd(int fd, vfs::file_handle& out) const noexcept
    {
        const core::scoped_lock guard(m_mtx);
        const std::size_t idx = to_slot(fd);
        if (idx >= MaxFds || !m_fds[idx].in_use)
        {
            return false;
        }
        out = m_fds[idx].handle;
        return true;
    }

    VfsType& m_vfs;
    mutable core::mutex_interface* m_mtx{nullptr};
    std::array<entry, MaxFds> m_fds{};
};

} // namespace atlas::posix
