// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/compat/newlib_syscalls.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__NEWLIB__)
#include <reent.h>
#endif

namespace atlas::compat
{

namespace
{

constexpr std::size_t k_max_sys_fds = 16U;
constexpr int k_fd_base = 3;

struct sys_fd_slot
{
    bool in_use{false};
    vfs::file_handle vh{};
    core::fixed_string<fs::k_max_path_len> path{};
};

const vfs_bridge* g_bridge = nullptr;
std::array<sys_fd_slot, k_max_sys_fds> g_fds{};
uint8_t* g_sbrk_base = nullptr;
std::size_t g_sbrk_size = 0U;
std::size_t g_sbrk_pos = 0U;

[[nodiscard]] int map_error_to_errno(core::error e) noexcept
{
    switch (e)
    {
        case core::error::ok: return 0;
        case core::error::not_found: return ENOENT;
        case core::error::already_exists: return EEXIST;
        case core::error::not_a_directory: return ENOTDIR;
        case core::error::is_a_directory: return EISDIR;
        case core::error::directory_not_empty: return ENOTEMPTY;
        case core::error::no_space: return ENOSPC;
        case core::error::read_only: return EROFS;
        case core::error::invalid_argument: return EINVAL;
        case core::error::handle_exhausted: return EMFILE;
        case core::error::busy:
        case core::error::sharing_violation: return EBUSY;
        case core::error::unsupported: return ENOSYS;
        case core::error::io_error:
        case core::error::device_removed:
        case core::error::corrupt_metadata: return EIO;
        default: return EIO;
    }
}

void set_err(int* out_errno, int val) noexcept
{
    if (out_errno != nullptr)
    {
        *out_errno = val;
    }
}

[[nodiscard]] fs::open_flags decode_oflags(int oflags) noexcept
{
    fs::open_flags f = fs::open_flags::none;
    const int acc = oflags & O_ACCMODE;
    if (acc == O_RDONLY)
    {
        f = f | fs::open_flags::read;
    }
    else if (acc == O_WRONLY)
    {
        f = f | fs::open_flags::write;
    }
    else if (acc == O_RDWR)
    {
        f = f | fs::open_flags::read | fs::open_flags::write;
    }
    if ((oflags & O_CREAT) != 0)
    {
        f = f | fs::open_flags::create;
    }
    if ((oflags & O_TRUNC) != 0)
    {
        f = f | fs::open_flags::truncate;
    }
    if ((oflags & O_APPEND) != 0)
    {
        f = f | fs::open_flags::append;
    }
    if ((oflags & O_EXCL) != 0)
    {
        f = f | fs::open_flags::exclusive;
    }
    return f;
}

} // namespace

void register_syscall_bridge(const vfs_bridge* bridge,
                             uint8_t* sbrk_arena_base,
                             std::size_t sbrk_arena_bytes) noexcept
{
    g_bridge = bridge;
    for (auto& s : g_fds)
    {
        s.in_use = false;
    }
    if (sbrk_arena_base != nullptr)
    {
        g_sbrk_base = sbrk_arena_base;
        g_sbrk_size = sbrk_arena_bytes;
        g_sbrk_pos = 0U;
    }
}

std::size_t sbrk_used_bytes() noexcept
{
    return g_sbrk_pos;
}

int atlas_sys_open(const char* path, int oflags, int* out_errno) noexcept
{
    if (g_bridge == nullptr || !g_bridge->valid() || path == nullptr)
    {
        set_err(out_errno, ENODEV);
        return -1;
    }
    std::size_t slot = k_max_sys_fds;
    for (std::size_t i = 0U; i < k_max_sys_fds; ++i)
    {
        if (!g_fds[i].in_use)
        {
            slot = i;
            break;
        }
    }
    if (slot == k_max_sys_fds)
    {
        set_err(out_errno, EMFILE);
        return -1;
    }
    auto res = g_bridge->open_fn(g_bridge->ctx, path, decode_oflags(oflags));
    if (!res.has_value())
    {
        set_err(out_errno, map_error_to_errno(res.err()));
        return -1;
    }
    g_fds[slot].in_use = true;
    g_fds[slot].vh = res.value();
    (void)g_fds[slot].path.assign(path);
    return k_fd_base + static_cast<int>(slot);
}

int atlas_sys_close(int fd, int* out_errno) noexcept
{
    if (g_bridge == nullptr || !g_bridge->valid())
    {
        set_err(out_errno, ENODEV);
        return -1;
    }
    const int idx = fd - k_fd_base;
    if (idx < 0 || static_cast<std::size_t>(idx) >= k_max_sys_fds || !g_fds[static_cast<std::size_t>(idx)].in_use)
    {
        set_err(out_errno, EBADF);
        return -1;
    }
    auto& slot = g_fds[static_cast<std::size_t>(idx)];
    const core::error err = g_bridge->close_fn(g_bridge->ctx, slot.vh);
    slot.in_use = false;
    if (err != core::error::ok)
    {
        set_err(out_errno, map_error_to_errno(err));
        return -1;
    }
    return 0;
}

std::ptrdiff_t atlas_sys_read(int fd, void* buf, std::size_t count, int* out_errno) noexcept
{
    if (g_bridge == nullptr || !g_bridge->valid())
    {
        set_err(out_errno, ENODEV);
        return -1;
    }
    const int idx = fd - k_fd_base;
    if (idx < 0 || static_cast<std::size_t>(idx) >= k_max_sys_fds || !g_fds[static_cast<std::size_t>(idx)].in_use)
    {
        set_err(out_errno, EBADF);
        return -1;
    }
    auto res = g_bridge->read_fn(
        g_bridge->ctx, g_fds[static_cast<std::size_t>(idx)].vh,
        std::span<uint8_t>(static_cast<uint8_t*>(buf), count));
    if (!res.has_value())
    {
        set_err(out_errno, map_error_to_errno(res.err()));
        return -1;
    }
    return static_cast<std::ptrdiff_t>(res.value());
}

std::ptrdiff_t atlas_sys_write(int fd, const void* buf, std::size_t count, int* out_errno) noexcept
{
    if (g_bridge == nullptr || !g_bridge->valid())
    {
        set_err(out_errno, ENODEV);
        return -1;
    }
    const int idx = fd - k_fd_base;
    if (idx < 0 || static_cast<std::size_t>(idx) >= k_max_sys_fds || !g_fds[static_cast<std::size_t>(idx)].in_use)
    {
        set_err(out_errno, EBADF);
        return -1;
    }
    auto res = g_bridge->write_fn(
        g_bridge->ctx, g_fds[static_cast<std::size_t>(idx)].vh,
        std::span<const uint8_t>(static_cast<const uint8_t*>(buf), count));
    if (!res.has_value())
    {
        set_err(out_errno, map_error_to_errno(res.err()));
        return -1;
    }
    return static_cast<std::ptrdiff_t>(res.value());
}

int64_t atlas_sys_lseek(int fd, int64_t offset, int whence, int* out_errno) noexcept
{
    if (g_bridge == nullptr || !g_bridge->valid())
    {
        set_err(out_errno, ENODEV);
        return -1;
    }
    const int idx = fd - k_fd_base;
    if (idx < 0 || static_cast<std::size_t>(idx) >= k_max_sys_fds || !g_fds[static_cast<std::size_t>(idx)].in_use)
    {
        set_err(out_errno, EBADF);
        return -1;
    }
    fs::seek_origin orig = fs::seek_origin::set;
    if (whence == SEEK_CUR)
    {
        orig = fs::seek_origin::cur;
    }
    else if (whence == SEEK_END)
    {
        orig = fs::seek_origin::end;
    }
    auto res = g_bridge->seek_fn(g_bridge->ctx, g_fds[static_cast<std::size_t>(idx)].vh, offset, orig);
    if (!res.has_value())
    {
        set_err(out_errno, map_error_to_errno(res.err()));
        return -1;
    }
    return static_cast<int64_t>(res.value());
}

int atlas_sys_stat(const char* path, sys_stat_info* out, int* out_errno) noexcept
{
    if (g_bridge == nullptr || !g_bridge->valid() || path == nullptr || out == nullptr)
    {
        set_err(out_errno, EINVAL);
        return -1;
    }
    auto res = g_bridge->stat_fn(g_bridge->ctx, path);
    if (!res.has_value())
    {
        set_err(out_errno, map_error_to_errno(res.err()));
        return -1;
    }
    out->size = res.value().size;
    out->is_dir = (res.value().type == fs::file_type::directory);
    out->mode = out->is_dir ? (S_IFDIR | 0755U) : (S_IFREG | 0644U);
    return 0;
}

int atlas_sys_fstat(int fd, sys_stat_info* out, int* out_errno) noexcept
{
    const int idx = fd - k_fd_base;
    if (idx < 0 || static_cast<std::size_t>(idx) >= k_max_sys_fds || !g_fds[static_cast<std::size_t>(idx)].in_use)
    {
        set_err(out_errno, EBADF);
        return -1;
    }
    if (g_bridge != nullptr && g_bridge->sync_fn != nullptr)
    {
        (void)g_bridge->sync_fn(g_bridge->ctx, g_fds[static_cast<std::size_t>(idx)].vh);
    }
    return atlas_sys_stat(g_fds[static_cast<std::size_t>(idx)].path.c_str(), out, out_errno);
}

int atlas_sys_unlink(const char* path, int* out_errno) noexcept
{
    if (g_bridge == nullptr || !g_bridge->valid() || path == nullptr)
    {
        set_err(out_errno, EINVAL);
        return -1;
    }
    const core::error err = g_bridge->unlink_fn(g_bridge->ctx, path);
    if (err != core::error::ok)
    {
        set_err(out_errno, map_error_to_errno(err));
        return -1;
    }
    return 0;
}

int atlas_sys_rename(const char* old_path, const char* new_path, int* out_errno) noexcept
{
    if (g_bridge == nullptr || !g_bridge->valid() || old_path == nullptr || new_path == nullptr)
    {
        set_err(out_errno, EINVAL);
        return -1;
    }
    const core::error err = g_bridge->rename_fn(g_bridge->ctx, old_path, new_path);
    if (err != core::error::ok)
    {
        set_err(out_errno, map_error_to_errno(err));
        return -1;
    }
    return 0;
}

int atlas_sys_mkdir(const char* path, int* out_errno) noexcept
{
    if (g_bridge == nullptr || !g_bridge->valid() || path == nullptr)
    {
        set_err(out_errno, EINVAL);
        return -1;
    }
    const core::error err = g_bridge->mkdir_fn(g_bridge->ctx, path);
    if (err != core::error::ok)
    {
        set_err(out_errno, map_error_to_errno(err));
        return -1;
    }
    return 0;
}

int atlas_sys_rmdir(const char* path, int* out_errno) noexcept
{
    if (g_bridge == nullptr || !g_bridge->valid() || path == nullptr)
    {
        set_err(out_errno, EINVAL);
        return -1;
    }
    const core::error err = g_bridge->rmdir_fn(g_bridge->ctx, path);
    if (err != core::error::ok)
    {
        set_err(out_errno, map_error_to_errno(err));
        return -1;
    }
    return 0;
}

} // namespace atlas::compat

#if defined(__NEWLIB__)
extern "C"
{

int _open_r(struct _reent* r, const char* path, int flags, int /*mode*/)
{
    return atlas::compat::atlas_sys_open(path, flags, &r->_errno);
}

int _close_r(struct _reent* r, int fd)
{
    return atlas::compat::atlas_sys_close(fd, &r->_errno);
}

_ssize_t _read_r(struct _reent* r, int fd, void* buf, size_t count)
{
    return static_cast<_ssize_t>(atlas::compat::atlas_sys_read(fd, buf, count, &r->_errno));
}

_ssize_t _write_r(struct _reent* r, int fd, const void* buf, size_t count)
{
    return static_cast<_ssize_t>(atlas::compat::atlas_sys_write(fd, buf, count, &r->_errno));
}

_off_t _lseek_r(struct _reent* r, int fd, _off_t offset, int whence)
{
    return static_cast<_off_t>(atlas::compat::atlas_sys_lseek(fd, offset, whence, &r->_errno));
}

int _fstat_r(struct _reent* r, int fd, struct stat* st)
{
    if (st == nullptr)
    {
        r->_errno = EINVAL;
        return -1;
    }
    std::memset(st, 0, sizeof(*st));
    if (fd >= 0 && fd < 3)
    {
        st->st_mode = S_IFCHR;
        return 0;
    }
    atlas::compat::sys_stat_info info{};
    if (atlas::compat::atlas_sys_fstat(fd, &info, &r->_errno) != 0)
    {
        return -1;
    }
    st->st_mode = info.mode;
    st->st_size = static_cast<off_t>(info.size);
    return 0;
}

int _stat_r(struct _reent* r, const char* path, struct stat* st)
{
    if (st == nullptr)
    {
        r->_errno = EINVAL;
        return -1;
    }
    std::memset(st, 0, sizeof(*st));
    atlas::compat::sys_stat_info info{};
    if (atlas::compat::atlas_sys_stat(path, &info, &r->_errno) != 0)
    {
        return -1;
    }
    st->st_mode = info.mode;
    st->st_size = static_cast<off_t>(info.size);
    return 0;
}

int _unlink_r(struct _reent* r, const char* path)
{
    return atlas::compat::atlas_sys_unlink(path, &r->_errno);
}

int _rename_r(struct _reent* r, const char* old_path, const char* new_path)
{
    return atlas::compat::atlas_sys_rename(old_path, new_path, &r->_errno);
}

int _isatty_r(struct _reent* /*r*/, int fd)
{
    return (fd >= 0 && fd < 3) ? 1 : 0;
}

void* _sbrk_r(struct _reent* r, ptrdiff_t incr)
{
    if (atlas::compat::g_sbrk_base == nullptr || incr < 0 ||
        atlas::compat::g_sbrk_pos + static_cast<std::size_t>(incr) > atlas::compat::g_sbrk_size)
    {
        r->_errno = ENOMEM;
        return reinterpret_cast<void*>(-1);
    }
    void* prev = atlas::compat::g_sbrk_base + atlas::compat::g_sbrk_pos;
    atlas::compat::g_sbrk_pos += static_cast<std::size_t>(incr);
    return prev;
}

int mkdir(const char* path, mode_t /*mode*/)
{
    return atlas::compat::atlas_sys_mkdir(path, &errno);
}

int rmdir(const char* path)
{
    return atlas::compat::atlas_sys_rmdir(path, &errno);
}

} // extern "C"
#endif
