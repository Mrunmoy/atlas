// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file newlib_syscalls.hpp
/// @brief Type-erased VFS syscall bridge for Newlib bare-metal libc/libstdc++ integration
///        and host-side POSIX/FUSE3 runtime interoperability.

#pragma once

#include "atlas/compat/bounded_heap.hpp"
#include "atlas/core/error.hpp"
#include "atlas/fs/backend.hpp"
#include "atlas/vfs/vfs.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace atlas::compat
{

/// Type-erased dispatch table bridging any `atlas::vfs::vfs_instance<...>` to C/POSIX/Newlib/FUSE3
/// runtime layers without dynamic allocation or virtual inheritance overhead.
struct vfs_bridge
{
    void* ctx{nullptr};

    core::result<vfs::file_handle> (*open_fn)(void*, std::string_view, fs::open_flags) noexcept{
        nullptr};
    core::error (*close_fn)(void*, vfs::file_handle) noexcept{nullptr};
    core::result<std::size_t> (*read_fn)(void*, vfs::file_handle, std::span<uint8_t>) noexcept{
        nullptr};
    core::result<std::size_t> (*write_fn)(void*,
                                          vfs::file_handle,
                                          std::span<const uint8_t>) noexcept{nullptr};
    core::result<uint64_t> (*seek_fn)(void*, vfs::file_handle, int64_t, fs::seek_origin) noexcept{
        nullptr};
    core::error (*truncate_fn)(void*, vfs::file_handle, uint64_t) noexcept{nullptr};
    core::error (*sync_fn)(void*, vfs::file_handle) noexcept{nullptr};
    core::result<fs::file_status> (*stat_fn)(void*, std::string_view) noexcept{nullptr};
    core::result<fs::space_info> (*statvfs_fn)(void*, std::string_view) noexcept{nullptr};
    core::error (*mkdir_fn)(void*, std::string_view) noexcept{nullptr};
    core::error (*rmdir_fn)(void*, std::string_view) noexcept{nullptr};
    core::error (*unlink_fn)(void*, std::string_view) noexcept{nullptr};
    core::error (*rename_fn)(void*, std::string_view, std::string_view) noexcept{nullptr};
    core::result<vfs::dir_handle> (*opendir_fn)(void*, std::string_view) noexcept{nullptr};
    core::result<bool> (*readdir_fn)(void*, vfs::dir_handle, fs::dir_entry&) noexcept{nullptr};
    core::error (*closedir_fn)(void*, vfs::dir_handle) noexcept{nullptr};

    [[nodiscard]] constexpr bool valid() const noexcept
    {
        return ctx != nullptr && open_fn != nullptr && close_fn != nullptr;
    }
};

/// Build a zero-allocation `vfs_bridge` bound to a caller-owned `vfs_instance`.
template <typename VfsType>
[[nodiscard]] vfs_bridge make_vfs_bridge(VfsType& vfs) noexcept
{
    return vfs_bridge{
        .ctx = &vfs,
        .open_fn = [](void* c, std::string_view p, fs::open_flags f) noexcept {
            return static_cast<VfsType*>(c)->open(p, f, vfs::share_mode::read_write);
        },
        .close_fn = [](void* c, vfs::file_handle h) noexcept {
            return static_cast<VfsType*>(c)->close(h);
        },
        .read_fn = [](void* c, vfs::file_handle h, std::span<uint8_t> dst) noexcept {
            return static_cast<VfsType*>(c)->read(h, dst);
        },
        .write_fn = [](void* c, vfs::file_handle h, std::span<const uint8_t> src) noexcept {
            return static_cast<VfsType*>(c)->write(h, src);
        },
        .seek_fn = [](void* c, vfs::file_handle h, int64_t off, fs::seek_origin orig) noexcept {
            return static_cast<VfsType*>(c)->seek(h, off, orig);
        },
        .truncate_fn = [](void* c, vfs::file_handle h, uint64_t sz) noexcept {
            return static_cast<VfsType*>(c)->truncate(h, sz);
        },
        .sync_fn = [](void* c, vfs::file_handle h) noexcept {
            return static_cast<VfsType*>(c)->sync(h);
        },
        .stat_fn = [](void* c, std::string_view p) noexcept {
            return static_cast<VfsType*>(c)->stat(p);
        },
        .statvfs_fn = [](void* c, std::string_view p) noexcept {
            return static_cast<VfsType*>(c)->statvfs(p);
        },
        .mkdir_fn = [](void* c, std::string_view p) noexcept {
            return static_cast<VfsType*>(c)->mkdir(p);
        },
        .rmdir_fn = [](void* c, std::string_view p) noexcept {
            return static_cast<VfsType*>(c)->rmdir(p);
        },
        .unlink_fn = [](void* c, std::string_view p) noexcept {
            return static_cast<VfsType*>(c)->unlink(p);
        },
        .rename_fn = [](void* c, std::string_view o, std::string_view n) noexcept {
            return static_cast<VfsType*>(c)->rename(o, n);
        },
        .opendir_fn = [](void* c, std::string_view p) noexcept {
            return static_cast<VfsType*>(c)->opendir(p);
        },
        .readdir_fn = [](void* c, vfs::dir_handle d, fs::dir_entry& e) noexcept {
            return static_cast<VfsType*>(c)->readdir(d, e);
        },
        .closedir_fn = [](void* c, vfs::dir_handle d) noexcept {
            return static_cast<VfsType*>(c)->closedir(d);
        },
    };
}

/// Bind a caller-owned `vfs_bridge` (optional `_sbrk_r` arena and optional priority-safe
/// `core::mutex_interface*` + `core::condvar_interface*`) to the Standard/Hybrid syscall shim.
///
/// Lifecycle & synchronisation contract:
/// - Synchronisation primitives (`sys_mutex`, `sys_cv`) must be configured at initialisation time
///   before concurrent tasks invoke syscalls, and remain alive for the lifetime of the runtime.
/// - Attempting to replace `sbrk_arena_base` while `sbrk_used_bytes() > 0` is rejected (preserving
///   live heap allocations).
/// - Pass `bridge = nullptr` (or call `unregister_syscall_bridge()`) to quiesce all in-flight
///   syscalls, close open descriptors, and detach safely.
void register_syscall_bridge(const vfs_bridge* bridge,
                             uint8_t* sbrk_arena_base = nullptr,
                             std::size_t sbrk_arena_bytes = 0U,
                             core::mutex_interface* sys_mutex = nullptr,
                             core::condvar_interface* sys_cv = nullptr) noexcept;

/// Quiesce all in-flight syscalls, close open descriptors, and detach the active `vfs_bridge`.
/// Safe to call from a dedicated teardown task once no further syscalls should proceed.
void unregister_syscall_bridge() noexcept;

/// Returns total bytes claimed from the caller-registered `_sbrk_r` arena (for runtime heap profiling).
[[nodiscard]] std::size_t sbrk_used_bytes() noexcept;

/// Returns the number of currently in-flight syscall operations (for lifecycle diagnostics/tests).
[[nodiscard]] std::size_t syscall_in_flight_count() noexcept;

/// Portable POSIX-style syscall entrypoints backed by the registered `vfs_bridge`.
/// On Newlib targets (`__NEWLIB__`), `_open_r`, `_close_r`, `_read_r`, `_write_r`, `_lseek_r`,
/// `_fstat_r`, `_stat_r`, `_unlink_r`, `_rename_r`, `_sbrk_r`, `mkdir`, and `rmdir` delegate here.
struct sys_stat_info
{
    uint64_t size{0U};
    uint32_t mode{0U};
    bool is_dir{false};
};

int atlas_sys_open(const char* path, int oflags, int* out_errno) noexcept;
int atlas_sys_close(int fd, int* out_errno) noexcept;
std::ptrdiff_t atlas_sys_read(int fd, void* buf, std::size_t count, int* out_errno) noexcept;
std::ptrdiff_t atlas_sys_write(int fd, const void* buf, std::size_t count, int* out_errno) noexcept;
int64_t atlas_sys_lseek(int fd, int64_t offset, int whence, int* out_errno) noexcept;
int atlas_sys_stat(const char* path, sys_stat_info* out, int* out_errno) noexcept;
int atlas_sys_fstat(int fd, sys_stat_info* out, int* out_errno) noexcept;
int atlas_sys_unlink(const char* path, int* out_errno) noexcept;
int atlas_sys_rename(const char* old_path, const char* new_path, int* out_errno) noexcept;
int atlas_sys_mkdir(const char* path, int* out_errno) noexcept;
int atlas_sys_rmdir(const char* path, int* out_errno) noexcept;

} // namespace atlas::compat
