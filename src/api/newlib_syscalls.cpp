// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/compat/newlib_syscalls.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <limits>

#if defined(__NEWLIB__)
#include <reent.h>
#endif

extern "C"
{
    __attribute__((weak)) std::ptrdiff_t atlas_console_write(int /*fd*/, const void* /*buf*/,
                                                             std::size_t count) noexcept
    {
        return static_cast<std::ptrdiff_t>(count);
    }

    __attribute__((weak)) std::ptrdiff_t atlas_console_read(int /*fd*/, void* /*buf*/,
                                                            std::size_t /*count*/) noexcept
    {
        return 0;
    }
}

namespace atlas::compat
{

namespace
{

constexpr std::size_t k_max_sys_fds = 16U;
constexpr int k_fd_base = 3;

struct sys_fd_slot
{
    bool in_use{false};
    bool ready{false};
    uint32_t bridge_gen{0U};
    vfs::file_handle vh{};
    core::fixed_string<fs::k_max_path_len> path{};
};

// Init-time stable synchronisation primitives (never mutated while g_in_flight > 0 or active).
core::mutex_interface* g_sys_mtx = nullptr;
core::condvar_interface* g_sys_cv = nullptr;

const vfs_bridge* g_bridge = nullptr;
uint32_t g_bridge_gen = 1U;
std::size_t g_in_flight = 0U;
bool g_unregistering = false;

std::array<sys_fd_slot, k_max_sys_fds> g_fds{};
uint8_t* g_sbrk_base = nullptr;
std::size_t g_sbrk_size = 0U;
std::size_t g_sbrk_pos = 0U;

void wait_sys_quiesce_locked() noexcept
{
    if (g_sys_mtx == nullptr)
    {
        return;
    }
    if (g_sys_cv != nullptr)
    {
        g_sys_cv->wait(*g_sys_mtx);
    }
    else
    {
        g_sys_mtx->unlock();
        g_sys_mtx->yield();
        g_sys_mtx->lock();
    }
}

void notify_sys_quiesce_locked() noexcept
{
    if (g_sys_cv != nullptr)
    {
        g_sys_cv->notify_all();
    }
}

/// RAII in-flight tracker for syscall bridge operations.
struct scoped_in_flight
{
    bool active{false};
    explicit scoped_in_flight(bool acquire_now = false) noexcept
        : active(acquire_now)
    {
    }
    ~scoped_in_flight() noexcept
    {
        if (active)
        {
            const core::scoped_lock guard(g_sys_mtx);
            if (g_in_flight > 0U)
            {
                --g_in_flight;
            }
            if (g_in_flight == 0U)
            {
                notify_sys_quiesce_locked();
            }
        }
    }
};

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
        case core::error::path_too_long: return ENAMETOOLONG;
        case core::error::out_of_range: return ERANGE;
        case core::error::handle_exhausted: return EMFILE;
        case core::error::busy:
        case core::error::sharing_violation: return EBUSY;
        case core::error::unsupported: return ENOSYS;
        case core::error::not_mounted: return ENODEV;
        case core::error::timeout: return ETIMEDOUT;
        case core::error::cancelled: return ECANCELED;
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

void unregister_syscall_bridge() noexcept
{
    const vfs_bridge* prev_bridge = nullptr;
    std::array<vfs::file_handle, k_max_sys_fds> to_close{};
    std::size_t close_cnt = 0U;
    {
        const core::scoped_lock guard(g_sys_mtx);
        g_unregistering = true;
        ++g_bridge_gen;
        if (g_sys_mtx != nullptr)
        {
            while (g_in_flight > 0U)
            {
                wait_sys_quiesce_locked();
            }
        }
        prev_bridge = g_bridge;
        for (auto& s : g_fds)
        {
            if (s.in_use)
            {
                if (s.ready)
                {
                    to_close[close_cnt++] = s.vh;
                }
                s.in_use = false;
                s.ready = false;
                s.bridge_gen = 0U;
                s.path.clear();
            }
        }
        g_bridge = nullptr;
        g_unregistering = false;
    }
    if (prev_bridge != nullptr && prev_bridge->valid())
    {
        for (std::size_t i = 0U; i < close_cnt; ++i)
        {
            (void)prev_bridge->close_fn(prev_bridge->ctx, to_close[i]);
        }
    }
}

void register_syscall_bridge(const vfs_bridge* bridge, uint8_t* sbrk_arena_base,
                             std::size_t sbrk_arena_bytes, core::mutex_interface* sys_mutex,
                             core::condvar_interface* sys_cv) noexcept
{
    if (bridge == nullptr && sbrk_arena_base == nullptr)
    {
        unregister_syscall_bridge();
        return;
    }

    // Quiesce any previously active bridge before swapping.
    if (g_bridge != nullptr)
    {
        unregister_syscall_bridge();
    }

    // Bind synchronisation primitives only while idle (init-time contract: g_in_flight == 0).
    if (g_sys_mtx == nullptr && sys_mutex != nullptr)
    {
        g_sys_mtx = sys_mutex;
    }
    if (g_sys_cv == nullptr && sys_cv != nullptr)
    {
        g_sys_cv = sys_cv;
    }

    const core::scoped_lock guard(g_sys_mtx);
    ++g_bridge_gen;
    g_bridge = bridge;
    g_unregistering = false;
    // Prevent unsafe heap arena replacement while live runtime allocations exist!
    if (sbrk_arena_base != nullptr && g_sbrk_pos == 0U)
    {
        g_sbrk_base = sbrk_arena_base;
        g_sbrk_size = sbrk_arena_bytes;
        g_sbrk_pos = 0U;
    }
}

std::size_t sbrk_used_bytes() noexcept
{
    const core::scoped_lock guard(g_sys_mtx);
    return g_sbrk_pos;
}

std::size_t syscall_in_flight_count() noexcept
{
    const core::scoped_lock guard(g_sys_mtx);
    return g_in_flight;
}

int atlas_sys_open(const char* path, int oflags, int* out_errno) noexcept
{
    if (path == nullptr)
    {
        set_err(out_errno, EINVAL);
        return -1;
    }
    const vfs_bridge* bridge = nullptr;
    uint32_t snap_gen = 0U;
    std::size_t slot = k_max_sys_fds;
    {
        const core::scoped_lock guard(g_sys_mtx);
        if (g_unregistering || g_bridge == nullptr || !g_bridge->valid())
        {
            set_err(out_errno, ENODEV);
            return -1;
        }
        bridge = g_bridge;
        snap_gen = g_bridge_gen;
        for (std::size_t i = 0U; i < k_max_sys_fds; ++i)
        {
            if (!g_fds[i].in_use)
            {
                slot = i;
                g_fds[i].in_use = true;
                g_fds[i].ready = false;
                g_fds[i].bridge_gen = snap_gen;
                g_fds[i].vh = vfs::file_handle{};
                g_fds[i].path.clear();
                break;
            }
        }
        if (slot == k_max_sys_fds)
        {
            set_err(out_errno, EMFILE);
            return -1;
        }
        ++g_in_flight;
    }

    const scoped_in_flight inflight_guard(true);
    auto res = bridge->open_fn(bridge->ctx, path, decode_oflags(oflags));
    if (!res.has_value())
    {
        const core::scoped_lock guard(g_sys_mtx);
        if (g_fds[slot].in_use && g_fds[slot].bridge_gen == snap_gen)
        {
            g_fds[slot].in_use = false;
            g_fds[slot].ready = false;
            g_fds[slot].bridge_gen = 0U;
        }
        set_err(out_errno, map_error_to_errno(res.err()));
        return -1;
    }

    bool stale_registration = false;
    {
        const core::scoped_lock guard(g_sys_mtx);
        if (g_unregistering || g_bridge_gen != snap_gen || !g_fds[slot].in_use ||
            g_fds[slot].bridge_gen != snap_gen)
        {
            stale_registration = true;
        }
        else
        {
            g_fds[slot].vh = res.value();
            g_fds[slot].ready = true;
            (void)g_fds[slot].path.assign(path);
        }
    }
    if (stale_registration)
    {
        (void)bridge->close_fn(bridge->ctx, res.value());
        set_err(out_errno, ENODEV);
        return -1;
    }
    return k_fd_base + static_cast<int>(slot);
}

int atlas_sys_close(int fd, int* out_errno) noexcept
{
    if (fd >= 0 && fd < k_fd_base)
    {
        return 0;
    }
    const vfs_bridge* bridge = nullptr;
    vfs::file_handle vh{};
    {
        const core::scoped_lock guard(g_sys_mtx);
        if (g_unregistering || g_bridge == nullptr || !g_bridge->valid())
        {
            set_err(out_errno, ENODEV);
            return -1;
        }
        const int idx = fd - k_fd_base;
        if (idx < 0 || static_cast<std::size_t>(idx) >= k_max_sys_fds ||
            !g_fds[static_cast<std::size_t>(idx)].in_use ||
            !g_fds[static_cast<std::size_t>(idx)].ready)
        {
            set_err(out_errno, EBADF);
            return -1;
        }
        auto& slot = g_fds[static_cast<std::size_t>(idx)];
        bridge = g_bridge;
        vh = slot.vh;
        slot.in_use = false;
        slot.ready = false;
        slot.bridge_gen = 0U;
        slot.path.clear();
        ++g_in_flight;
    }
    const scoped_in_flight inflight_guard(true);
    const core::error err = bridge->close_fn(bridge->ctx, vh);
    if (err != core::error::ok)
    {
        set_err(out_errno, map_error_to_errno(err));
        return -1;
    }
    return 0;
}

std::ptrdiff_t atlas_sys_read(int fd, void* buf, std::size_t count, int* out_errno) noexcept
{
    if (buf == nullptr && count > 0U)
    {
        set_err(out_errno, EINVAL);
        return -1;
    }
    if (fd >= 0 && fd < k_fd_base)
    {
        return atlas_console_read(fd, buf, count);
    }
    const vfs_bridge* bridge = nullptr;
    vfs::file_handle vh{};
    {
        const core::scoped_lock guard(g_sys_mtx);
        if (g_unregistering || g_bridge == nullptr || !g_bridge->valid() ||
            g_bridge->read_fn == nullptr)
        {
            set_err(out_errno, ENODEV);
            return -1;
        }
        const int idx = fd - k_fd_base;
        if (idx < 0 || static_cast<std::size_t>(idx) >= k_max_sys_fds ||
            !g_fds[static_cast<std::size_t>(idx)].in_use ||
            !g_fds[static_cast<std::size_t>(idx)].ready)
        {
            set_err(out_errno, EBADF);
            return -1;
        }
        bridge = g_bridge;
        vh = g_fds[static_cast<std::size_t>(idx)].vh;
        ++g_in_flight;
    }
    const scoped_in_flight inflight_guard(true);
    auto res =
        bridge->read_fn(bridge->ctx, vh, std::span<uint8_t>(static_cast<uint8_t*>(buf), count));
    if (!res.has_value())
    {
        set_err(out_errno, map_error_to_errno(res.err()));
        return -1;
    }
    return static_cast<std::ptrdiff_t>(res.value());
}

std::ptrdiff_t atlas_sys_write(int fd, const void* buf, std::size_t count, int* out_errno) noexcept
{
    if (buf == nullptr && count > 0U)
    {
        set_err(out_errno, EINVAL);
        return -1;
    }
    if (fd >= 0 && fd < k_fd_base)
    {
        return atlas_console_write(fd, buf, count);
    }
    const vfs_bridge* bridge = nullptr;
    vfs::file_handle vh{};
    {
        const core::scoped_lock guard(g_sys_mtx);
        if (g_unregistering || g_bridge == nullptr || !g_bridge->valid() ||
            g_bridge->write_fn == nullptr)
        {
            set_err(out_errno, ENODEV);
            return -1;
        }
        const int idx = fd - k_fd_base;
        if (idx < 0 || static_cast<std::size_t>(idx) >= k_max_sys_fds ||
            !g_fds[static_cast<std::size_t>(idx)].in_use ||
            !g_fds[static_cast<std::size_t>(idx)].ready)
        {
            set_err(out_errno, EBADF);
            return -1;
        }
        bridge = g_bridge;
        vh = g_fds[static_cast<std::size_t>(idx)].vh;
        ++g_in_flight;
    }
    const scoped_in_flight inflight_guard(true);
    auto res = bridge->write_fn(bridge->ctx, vh,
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
    fs::seek_origin orig = fs::seek_origin::set;
    if (whence == SEEK_SET)
    {
        orig = fs::seek_origin::set;
    }
    else if (whence == SEEK_CUR)
    {
        orig = fs::seek_origin::cur;
    }
    else if (whence == SEEK_END)
    {
        orig = fs::seek_origin::end;
    }
    else
    {
        set_err(out_errno, EINVAL);
        return -1;
    }
    const vfs_bridge* bridge = nullptr;
    vfs::file_handle vh{};
    {
        const core::scoped_lock guard(g_sys_mtx);
        if (g_unregistering || g_bridge == nullptr || !g_bridge->valid() ||
            g_bridge->seek_fn == nullptr)
        {
            set_err(out_errno, ENODEV);
            return -1;
        }
        const int idx = fd - k_fd_base;
        if (idx < 0 || static_cast<std::size_t>(idx) >= k_max_sys_fds ||
            !g_fds[static_cast<std::size_t>(idx)].in_use ||
            !g_fds[static_cast<std::size_t>(idx)].ready)
        {
            set_err(out_errno, EBADF);
            return -1;
        }
        bridge = g_bridge;
        vh = g_fds[static_cast<std::size_t>(idx)].vh;
        ++g_in_flight;
    }
    const scoped_in_flight inflight_guard(true);
    auto res = bridge->seek_fn(bridge->ctx, vh, offset, orig);
    if (!res.has_value())
    {
        set_err(out_errno, map_error_to_errno(res.err()));
        return -1;
    }
    return static_cast<int64_t>(res.value());
}

int atlas_sys_stat(const char* path, sys_stat_info* out, int* out_errno) noexcept
{
    if (path == nullptr || out == nullptr)
    {
        set_err(out_errno, EINVAL);
        return -1;
    }
    const vfs_bridge* bridge = nullptr;
    {
        const core::scoped_lock guard(g_sys_mtx);
        if (g_unregistering || g_bridge == nullptr || !g_bridge->valid() ||
            g_bridge->stat_fn == nullptr)
        {
            set_err(out_errno, ENODEV);
            return -1;
        }
        bridge = g_bridge;
        ++g_in_flight;
    }
    const scoped_in_flight inflight_guard(true);
    auto res = bridge->stat_fn(bridge->ctx, path);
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
    if (out == nullptr)
    {
        set_err(out_errno, EINVAL);
        return -1;
    }
    const vfs_bridge* bridge = nullptr;
    vfs::file_handle vh{};
    core::fixed_string<256U> path_copy{};
    {
        const core::scoped_lock guard(g_sys_mtx);
        if (g_unregistering || g_bridge == nullptr || !g_bridge->valid() ||
            g_bridge->stat_fn == nullptr)
        {
            set_err(out_errno, ENODEV);
            return -1;
        }
        const int idx = fd - k_fd_base;
        if (idx < 0 || static_cast<std::size_t>(idx) >= k_max_sys_fds ||
            !g_fds[static_cast<std::size_t>(idx)].in_use ||
            !g_fds[static_cast<std::size_t>(idx)].ready)
        {
            set_err(out_errno, EBADF);
            return -1;
        }
        bridge = g_bridge;
        vh = g_fds[static_cast<std::size_t>(idx)].vh;
        path_copy = g_fds[static_cast<std::size_t>(idx)].path;
        ++g_in_flight;
    }
    const scoped_in_flight inflight_guard(true);
    if (bridge->sync_fn != nullptr)
    {
        (void)bridge->sync_fn(bridge->ctx, vh);
    }
    auto res = bridge->stat_fn(bridge->ctx, path_copy.c_str());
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

int atlas_sys_unlink(const char* path, int* out_errno) noexcept
{
    if (path == nullptr)
    {
        set_err(out_errno, EINVAL);
        return -1;
    }
    const vfs_bridge* bridge = nullptr;
    {
        const core::scoped_lock guard(g_sys_mtx);
        if (g_unregistering || g_bridge == nullptr || !g_bridge->valid() ||
            g_bridge->unlink_fn == nullptr)
        {
            set_err(out_errno, ENODEV);
            return -1;
        }
        bridge = g_bridge;
        ++g_in_flight;
    }
    const scoped_in_flight inflight_guard(true);
    const core::error err = bridge->unlink_fn(bridge->ctx, path);
    if (err != core::error::ok)
    {
        set_err(out_errno, map_error_to_errno(err));
        return -1;
    }
    return 0;
}

int atlas_sys_rename(const char* old_path, const char* new_path, int* out_errno) noexcept
{
    if (old_path == nullptr || new_path == nullptr)
    {
        set_err(out_errno, EINVAL);
        return -1;
    }
    const vfs_bridge* bridge = nullptr;
    {
        const core::scoped_lock guard(g_sys_mtx);
        if (g_unregistering || g_bridge == nullptr || !g_bridge->valid() ||
            g_bridge->rename_fn == nullptr)
        {
            set_err(out_errno, ENODEV);
            return -1;
        }
        bridge = g_bridge;
        ++g_in_flight;
    }
    const scoped_in_flight inflight_guard(true);
    const core::error err = bridge->rename_fn(bridge->ctx, old_path, new_path);
    if (err != core::error::ok)
    {
        set_err(out_errno, map_error_to_errno(err));
        return -1;
    }
    return 0;
}

int atlas_sys_mkdir(const char* path, int* out_errno) noexcept
{
    if (path == nullptr)
    {
        set_err(out_errno, EINVAL);
        return -1;
    }
    const vfs_bridge* bridge = nullptr;
    {
        const core::scoped_lock guard(g_sys_mtx);
        if (g_unregistering || g_bridge == nullptr || !g_bridge->valid() ||
            g_bridge->mkdir_fn == nullptr)
        {
            set_err(out_errno, ENODEV);
            return -1;
        }
        bridge = g_bridge;
        ++g_in_flight;
    }
    const scoped_in_flight inflight_guard(true);
    const core::error err = bridge->mkdir_fn(bridge->ctx, path);
    if (err != core::error::ok)
    {
        set_err(out_errno, map_error_to_errno(err));
        return -1;
    }
    return 0;
}

int atlas_sys_rmdir(const char* path, int* out_errno) noexcept
{
    if (path == nullptr)
    {
        set_err(out_errno, EINVAL);
        return -1;
    }
    const vfs_bridge* bridge = nullptr;
    {
        const core::scoped_lock guard(g_sys_mtx);
        if (g_unregistering || g_bridge == nullptr || !g_bridge->valid() ||
            g_bridge->rmdir_fn == nullptr)
        {
            set_err(out_errno, ENODEV);
            return -1;
        }
        bridge = g_bridge;
        ++g_in_flight;
    }
    const scoped_in_flight inflight_guard(true);
    const core::error err = bridge->rmdir_fn(bridge->ctx, path);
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
        const int64_t pos = atlas::compat::atlas_sys_lseek(fd, offset, whence, &r->_errno);
        if (pos < 0)
        {
            return static_cast<_off_t>(-1);
        }
        if (pos > static_cast<int64_t>(std::numeric_limits<_off_t>::max()))
        {
            r->_errno = EOVERFLOW;
            return static_cast<_off_t>(-1);
        }
        return static_cast<_off_t>(pos);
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
        const atlas::core::scoped_lock guard(atlas::compat::g_sys_mtx);
        if (atlas::compat::g_sbrk_base == nullptr || incr < 0 ||
            static_cast<std::size_t>(incr) > atlas::compat::g_sbrk_size - atlas::compat::g_sbrk_pos)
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
