// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file vfs.hpp
/// @brief Caller-owned, zero-allocation Virtual File System with per-volume concurrency and file sharing.

#pragma once

#include "atlas/core/error.hpp"
#include "atlas/core/fixed_string.hpp"
#include "atlas/core/result.hpp"
#include "atlas/core/sync.hpp"
#include "atlas/core/time.hpp"
#include "atlas/fs/backend.hpp"
#include "atlas/observability/metrics.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace atlas::vfs
{

/// File-sharing policy bitmask enforced by the VFS across independent tasks.
enum class share_mode : uint8_t
{
    none = 0U,
    read = 1U << 0U,
    write = 1U << 1U,
    read_write = (1U << 0U) | (1U << 1U),
    delete_ok = 1U << 2U,
    all = (1U << 0U) | (1U << 1U) | (1U << 2U),
};

[[nodiscard]] constexpr share_mode operator|(share_mode a, share_mode b) noexcept
{
    return static_cast<share_mode>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

[[nodiscard]] constexpr bool has_share(share_mode set, share_mode flag) noexcept
{
    return (static_cast<uint8_t>(set) & static_cast<uint8_t>(flag)) == static_cast<uint8_t>(flag);
}

/// Generational VFS file handle (detects stale/closed/unmounted handles safely).
struct file_handle
{
    uint16_t slot{UINT16_MAX};
    uint16_t generation{0U};

    [[nodiscard]] constexpr bool valid() const noexcept
    {
        return slot != UINT16_MAX;
    }

    [[nodiscard]] constexpr bool operator==(const file_handle&) const noexcept = default;
};

/// Generational VFS directory handle.
struct dir_handle
{
    uint16_t slot{UINT16_MAX};
    uint16_t generation{0U};

    [[nodiscard]] constexpr bool valid() const noexcept
    {
        return slot != UINT16_MAX;
    }

    [[nodiscard]] constexpr bool operator==(const dir_handle&) const noexcept = default;
};

/// Mount configuration for attaching a filesystem_backend at a mount point.
struct mount_options
{
    bool read_only{false};
    /// Optional per-volume mutex enabling independent volumes/devices to progress concurrently.
    core::mutex_interface* volume_mutex{nullptr};
};

/// Caller-owned, zero-allocation Virtual File System coordinator.
/// Thread-safe when `table_mutex` and per-mount `volume_mutex` are provided by the OS adapter.
template <std::size_t MaxMounts = 4U, std::size_t MaxOpenFiles = 16U, std::size_t MaxOpenDirs = 8U>
class vfs_instance
{
public:
    explicit vfs_instance(core::mutex_interface* table_mutex = nullptr,
                          observability::storage_metrics* metrics = nullptr,
                          const core::monotonic_clock* clk = nullptr) noexcept
        : m_table_mtx(table_mutex)
        , m_metrics(metrics)
        , m_clk(clk)
    {
    }

    vfs_instance(const vfs_instance&) = delete;
    vfs_instance& operator=(const vfs_instance&) = delete;

    // ── mount lifecycle ──────────────────────────────────────────

    [[nodiscard]] core::error mount(std::string_view mount_point,
                                    fs::filesystem_backend& backend,
                                    mount_options opts = {}) noexcept
    {
        core::fixed_string<fs::k_max_path_len> norm_mp;
        if (normalize_path(mount_point, norm_mp) != core::error::ok)
        {
            return core::error::invalid_argument;
        }

        // Mount the backend under its volume mutex (outside table lock)
        {
            const core::scoped_lock vguard(opts.volume_mutex);
            if (!backend.is_mounted())
            {
                const core::error merr = backend.mount(opts.read_only);
                if (merr != core::error::ok)
                {
                    return merr;
                }
            }
        }

        const core::scoped_lock tguard(m_table_mtx);
        std::size_t free_slot = MaxMounts;
        for (std::size_t i = 0; i < MaxMounts; ++i)
        {
            if (m_mounts[i].active)
            {
                if (m_mounts[i].mount_point == norm_mp)
                {
                    return core::error::already_mounted;
                }
            }
            else if (free_slot == MaxMounts)
            {
                free_slot = i;
            }
        }
        if (free_slot == MaxMounts)
        {
            return core::error::pool_exhausted;
        }

        mount_slot& ms = m_mounts[free_slot];
        ms.active = true;
        ms.removed = false;
        ms.read_only = opts.read_only;
        ms.backend = &backend;
        ms.volume_mtx = opts.volume_mutex;
        ms.open_count = 0U;
        (void)ms.mount_point.assign(norm_mp.view());
        return core::error::ok;
    }

    [[nodiscard]] core::error unmount(std::string_view mount_point, bool force = false) noexcept
    {
        core::fixed_string<fs::k_max_path_len> norm_mp;
        if (normalize_path(mount_point, norm_mp) != core::error::ok)
        {
            return core::error::invalid_argument;
        }

        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;

        {
            const core::scoped_lock tguard(m_table_mtx);
            std::size_t idx = find_exact_mount_locked(norm_mp.view());
            if (idx >= MaxMounts)
            {
                return core::error::not_mounted;
            }
            mount_slot& ms = m_mounts[idx];
            if (ms.open_count > 0U && !force)
            {
                return core::error::busy;
            }
            if (force)
            {
                invalidate_mount_handles_locked(idx);
            }
            backend = ms.backend;
            vmtx = ms.volume_mtx;
            ms.active = false;
            ms.backend = nullptr;
            ms.volume_mtx = nullptr;
            ms.open_count = 0U;
        }

        if (backend != nullptr)
        {
            const core::scoped_lock vguard(vmtx);
            if (backend->is_mounted())
            {
                return backend->unmount();
            }
        }
        return core::error::ok;
    }

    /// Mark a mounted volume as unexpectedly removed (invalidates handles cleanly without leaking).
    void notify_device_removed(std::string_view mount_point) noexcept
    {
        core::fixed_string<fs::k_max_path_len> norm_mp;
        if (normalize_path(mount_point, norm_mp) != core::error::ok)
        {
            return;
        }
        const core::scoped_lock tguard(m_table_mtx);
        const std::size_t idx = find_exact_mount_locked(norm_mp.view());
        if (idx < MaxMounts)
        {
            m_mounts[idx].removed = true;
            invalidate_mount_handles_locked(idx);
            if (m_metrics != nullptr)
            {
                m_metrics->recovery_events.fetch_add(1U, std::memory_order_relaxed);
            }
        }
    }

    // ── file operations ──────────────────────────────────────────

    [[nodiscard]] core::result<file_handle> open(
        std::string_view path,
        fs::open_flags flags,
        share_mode sharing = share_mode::read) noexcept
    {
        const observability::scoped_latency timer(m_clk, m_metrics, observability::layer_id::vfs);

        core::fixed_string<fs::k_max_path_len> norm_path;
        if (normalize_path(path, norm_path) != core::error::ok)
        {
            return core::error::invalid_argument;
        }

        std::size_t mount_idx = MaxMounts;
        core::fixed_string<fs::k_max_path_len> rel_path;
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        uint16_t slot_idx = UINT16_MAX;

        const bool want_read = fs::has_flag(flags, fs::open_flags::read) ||
                               !fs::has_flag(flags, fs::open_flags::write);
        const bool want_write = fs::has_flag(flags, fs::open_flags::write) ||
                                fs::has_flag(flags, fs::open_flags::create) ||
                                fs::has_flag(flags, fs::open_flags::truncate) ||
                                fs::has_flag(flags, fs::open_flags::append);

        // Reserve handle slot and check sharing rules under table lock (NO disk I/O under table lock!)
        {
            const core::scoped_lock tguard(m_table_mtx);
            mount_idx = resolve_mount_locked(norm_path.view(), rel_path);
            if (mount_idx >= MaxMounts)
            {
                return core::error::not_mounted;
            }
            mount_slot& ms = m_mounts[mount_idx];
            if (ms.removed)
            {
                return core::error::device_removed;
            }
            if (ms.read_only && want_write)
            {
                return core::error::read_only;
            }

            // Enforce file-sharing policy against all open handles on this canonical path
            for (const file_slot& fs_slot : m_files)
            {
                if (!fs_slot.active || fs_slot.mount_idx != mount_idx ||
                    fs_slot.canonical_path != norm_path)
                {
                    continue;
                }
                if (want_write && !has_share(fs_slot.sharing, share_mode::write))
                {
                    return core::error::sharing_violation;
                }
                if (want_read && !has_share(fs_slot.sharing, share_mode::read))
                {
                    return core::error::sharing_violation;
                }
                if (fs_slot.has_write && !has_share(sharing, share_mode::write))
                {
                    return core::error::sharing_violation;
                }
                if (fs_slot.has_read && !has_share(sharing, share_mode::read))
                {
                    return core::error::sharing_violation;
                }
            }

            for (uint16_t i = 0; i < MaxOpenFiles; ++i)
            {
                if (!m_files[i].active)
                {
                    slot_idx = i;
                    break;
                }
            }
            if (slot_idx == UINT16_MAX)
            {
                if (m_metrics != nullptr)
                {
                    m_metrics->handle_exhaustions.fetch_add(1U, std::memory_order_relaxed);
                }
                return core::error::handle_exhausted;
            }

            file_slot& slot = m_files[slot_idx];
            slot.active = true;
            slot.mount_idx = mount_idx;
            slot.has_read = want_read;
            slot.has_write = want_write;
            slot.sharing = sharing;
            (void)slot.canonical_path.assign(norm_path.view());
            ++ms.open_count;
            backend = ms.backend;
            vmtx = ms.volume_mtx;
        }

        // Perform backend open under per-volume lock (independent volumes run concurrently!)
        core::result<fs::backend_handle> bh = core::error::internal_error;
        {
            const core::scoped_lock vguard(vmtx);
            const observability::scoped_latency ftimer(
                m_clk, m_metrics, observability::layer_id::filesystem);
            bh = backend->open(rel_path.view(), flags);
        }

        if (!bh.has_value())
        {
            const core::scoped_lock tguard(m_table_mtx);
            m_files[slot_idx].active = false;
            if (m_mounts[mount_idx].open_count > 0U)
            {
                --m_mounts[mount_idx].open_count;
            }
            return bh.err();
        }

        const core::scoped_lock tguard(m_table_mtx);
        m_files[slot_idx].backend_h = bh.value();
        return file_handle{.slot = slot_idx, .generation = m_files[slot_idx].generation};
    }

    [[nodiscard]] core::error close(file_handle h) noexcept
    {
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        fs::backend_handle bh{};

        {
            const core::scoped_lock tguard(m_table_mtx);
            if (!is_valid_file_locked(h))
            {
                return core::error::invalid_argument;
            }
            file_slot& slot = m_files[h.slot];
            mount_slot& ms = m_mounts[slot.mount_idx];
            backend = ms.backend;
            vmtx = ms.volume_mtx;
            bh = slot.backend_h;
            slot.active = false;
            ++slot.generation;
            if (ms.open_count > 0U)
            {
                --ms.open_count;
            }
            if (ms.removed)
            {
                return core::error::ok;
            }
        }

        const core::scoped_lock vguard(vmtx);
        return backend->close(bh);
    }

    [[nodiscard]] core::result<std::size_t> read(file_handle h, std::span<uint8_t> out) noexcept
    {
        const observability::scoped_latency timer(m_clk, m_metrics, observability::layer_id::vfs);
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        fs::backend_handle bh{};

        {
            const core::scoped_lock tguard(m_table_mtx);
            const core::error verr = lookup_file_locked(h, backend, vmtx, bh);
            if (verr != core::error::ok)
            {
                return verr;
            }
        }

        const core::scoped_lock vguard(vmtx);
        const observability::scoped_latency ftimer(
            m_clk, m_metrics, observability::layer_id::filesystem);
        auto res = backend->read(bh, out);
        if (res.has_value() && m_metrics != nullptr)
        {
            m_metrics->logical_reads.fetch_add(1U, std::memory_order_relaxed);
            m_metrics->logical_read_bytes.fetch_add(res.value(), std::memory_order_relaxed);
        }
        return res;
    }

    [[nodiscard]] core::result<std::size_t> write(file_handle h,
                                                  std::span<const uint8_t> data) noexcept
    {
        const observability::scoped_latency timer(m_clk, m_metrics, observability::layer_id::vfs);
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        fs::backend_handle bh{};

        {
            const core::scoped_lock tguard(m_table_mtx);
            const core::error verr = lookup_file_locked(h, backend, vmtx, bh);
            if (verr != core::error::ok)
            {
                return verr;
            }
            if (!m_files[h.slot].has_write)
            {
                return core::error::read_only;
            }
        }

        const core::scoped_lock vguard(vmtx);
        const observability::scoped_latency ftimer(
            m_clk, m_metrics, observability::layer_id::filesystem);
        auto res = backend->write(bh, data);
        if (res.has_value() && m_metrics != nullptr)
        {
            m_metrics->logical_writes.fetch_add(1U, std::memory_order_relaxed);
            m_metrics->logical_write_bytes.fetch_add(res.value(), std::memory_order_relaxed);
        }
        return res;
    }

    [[nodiscard]] core::result<uint64_t> seek(file_handle h,
                                              int64_t offset,
                                              fs::seek_origin origin) noexcept
    {
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        fs::backend_handle bh{};
        {
            const core::scoped_lock tguard(m_table_mtx);
            const core::error verr = lookup_file_locked(h, backend, vmtx, bh);
            if (verr != core::error::ok)
            {
                return verr;
            }
        }
        const core::scoped_lock vguard(vmtx);
        return backend->seek(bh, offset, origin);
    }

    [[nodiscard]] core::result<uint64_t> tell(file_handle h) noexcept
    {
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        fs::backend_handle bh{};
        {
            const core::scoped_lock tguard(m_table_mtx);
            const core::error verr = lookup_file_locked(h, backend, vmtx, bh);
            if (verr != core::error::ok)
            {
                return verr;
            }
        }
        const core::scoped_lock vguard(vmtx);
        return backend->tell(bh);
    }

    [[nodiscard]] core::error truncate(file_handle h, uint64_t new_size) noexcept
    {
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        fs::backend_handle bh{};
        {
            const core::scoped_lock tguard(m_table_mtx);
            const core::error verr = lookup_file_locked(h, backend, vmtx, bh);
            if (verr != core::error::ok)
            {
                return verr;
            }
            if (!m_files[h.slot].has_write)
            {
                return core::error::read_only;
            }
        }
        const core::scoped_lock vguard(vmtx);
        return backend->truncate(bh, new_size);
    }

    [[nodiscard]] core::error sync(file_handle h) noexcept
    {
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        fs::backend_handle bh{};
        {
            const core::scoped_lock tguard(m_table_mtx);
            const core::error verr = lookup_file_locked(h, backend, vmtx, bh);
            if (verr != core::error::ok)
            {
                return verr;
            }
        }
        const core::scoped_lock vguard(vmtx);
        return backend->sync_file(bh);
    }

    // ── path & directory operations ──────────────────────────────

    [[nodiscard]] core::result<fs::file_status> stat(std::string_view path) noexcept
    {
        core::fixed_string<fs::k_max_path_len> rel;
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        const core::error rerr = resolve_target(path, rel, backend, vmtx, false);
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        const core::scoped_lock vguard(vmtx);
        return backend->stat(rel.view());
    }

    [[nodiscard]] core::result<fs::space_info> statvfs(std::string_view path) noexcept
    {
        core::fixed_string<fs::k_max_path_len> rel;
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        const core::error rerr = resolve_target(path, rel, backend, vmtx, false);
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        const core::scoped_lock vguard(vmtx);
        return backend->statvfs();
    }

    [[nodiscard]] core::error mkdir(std::string_view path) noexcept
    {
        core::fixed_string<fs::k_max_path_len> rel;
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        const core::error rerr = resolve_target(path, rel, backend, vmtx, true);
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        const core::scoped_lock vguard(vmtx);
        return backend->mkdir(rel.view());
    }

    [[nodiscard]] core::error rmdir(std::string_view path) noexcept
    {
        core::fixed_string<fs::k_max_path_len> rel;
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        const core::error rerr = resolve_target(path, rel, backend, vmtx, true);
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        const core::scoped_lock vguard(vmtx);
        return backend->rmdir(rel.view());
    }

    [[nodiscard]] core::error unlink(std::string_view path) noexcept
    {
        core::fixed_string<fs::k_max_path_len> norm;
        if (normalize_path(path, norm) != core::error::ok)
        {
            return core::error::invalid_argument;
        }
        core::fixed_string<fs::k_max_path_len> rel;
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        {
            const core::scoped_lock tguard(m_table_mtx);
            const std::size_t midx = resolve_mount_locked(norm.view(), rel);
            if (midx >= MaxMounts)
            {
                return core::error::not_mounted;
            }
            if (m_mounts[midx].removed)
            {
                return core::error::device_removed;
            }
            if (m_mounts[midx].read_only)
            {
                return core::error::read_only;
            }
            if (has_delete_conflict_locked(midx, norm.view()))
            {
                return core::error::busy;
            }
            backend = m_mounts[midx].backend;
            vmtx = m_mounts[midx].volume_mtx;
        }
        const core::scoped_lock vguard(vmtx);
        return backend->unlink(rel.view());
    }

    [[nodiscard]] core::error rename(std::string_view old_path, std::string_view new_path) noexcept
    {
        core::fixed_string<fs::k_max_path_len> norm_old;
        core::fixed_string<fs::k_max_path_len> norm_new;
        if (normalize_path(old_path, norm_old) != core::error::ok ||
            normalize_path(new_path, norm_new) != core::error::ok)
        {
            return core::error::invalid_argument;
        }

        core::fixed_string<fs::k_max_path_len> rel_old;
        core::fixed_string<fs::k_max_path_len> rel_new;
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;

        {
            const core::scoped_lock tguard(m_table_mtx);
            const std::size_t m_old = resolve_mount_locked(norm_old.view(), rel_old);
            const std::size_t m_new = resolve_mount_locked(norm_new.view(), rel_new);
            if (m_old >= MaxMounts || m_new >= MaxMounts)
            {
                return core::error::not_mounted;
            }
            if (m_old != m_new)
            {
                return core::error::unsupported; // Cross-mount rename
            }
            if (m_mounts[m_old].removed)
            {
                return core::error::device_removed;
            }
            if (m_mounts[m_old].read_only)
            {
                return core::error::read_only;
            }
            if (has_delete_conflict_locked(m_old, norm_old.view()) ||
                has_delete_conflict_locked(m_old, norm_new.view()))
            {
                return core::error::busy;
            }
            backend = m_mounts[m_old].backend;
            vmtx = m_mounts[m_old].volume_mtx;
        }
        const core::scoped_lock vguard(vmtx);
        return backend->rename(rel_old.view(), rel_new.view());
    }

    [[nodiscard]] core::result<dir_handle> opendir(std::string_view path) noexcept
    {
        core::fixed_string<fs::k_max_path_len> norm;
        if (normalize_path(path, norm) != core::error::ok)
        {
            return core::error::invalid_argument;
        }
        std::size_t midx = MaxMounts;
        core::fixed_string<fs::k_max_path_len> rel;
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        uint16_t slot_idx = UINT16_MAX;

        {
            const core::scoped_lock tguard(m_table_mtx);
            midx = resolve_mount_locked(norm.view(), rel);
            if (midx >= MaxMounts)
            {
                return core::error::not_mounted;
            }
            if (m_mounts[midx].removed)
            {
                return core::error::device_removed;
            }
            for (uint16_t i = 0; i < MaxOpenDirs; ++i)
            {
                if (!m_dirs[i].active)
                {
                    slot_idx = i;
                    break;
                }
            }
            if (slot_idx == UINT16_MAX)
            {
                return core::error::handle_exhausted;
            }
            m_dirs[slot_idx].active = true;
            m_dirs[slot_idx].mount_idx = midx;
            ++m_mounts[midx].open_count;
            backend = m_mounts[midx].backend;
            vmtx = m_mounts[midx].volume_mtx;
        }

        core::result<fs::backend_handle> bh = core::error::internal_error;
        {
            const core::scoped_lock vguard(vmtx);
            bh = backend->opendir(rel.view());
        }
        if (!bh.has_value())
        {
            const core::scoped_lock tguard(m_table_mtx);
            m_dirs[slot_idx].active = false;
            if (m_mounts[midx].open_count > 0U)
            {
                --m_mounts[midx].open_count;
            }
            return bh.err();
        }
        const core::scoped_lock tguard(m_table_mtx);
        m_dirs[slot_idx].backend_h = bh.value();
        return dir_handle{.slot = slot_idx, .generation = m_dirs[slot_idx].generation};
    }

    [[nodiscard]] core::result<bool> readdir(dir_handle h, fs::dir_entry& out) noexcept
    {
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        fs::backend_handle bh{};
        {
            const core::scoped_lock tguard(m_table_mtx);
            if (h.slot >= MaxOpenDirs || !m_dirs[h.slot].active ||
                m_dirs[h.slot].generation != h.generation)
            {
                return core::error::invalid_argument;
            }
            const mount_slot& ms = m_mounts[m_dirs[h.slot].mount_idx];
            if (!ms.active || ms.removed)
            {
                return core::error::device_removed;
            }
            backend = ms.backend;
            vmtx = ms.volume_mtx;
            bh = m_dirs[h.slot].backend_h;
        }
        const core::scoped_lock vguard(vmtx);
        return backend->readdir(bh, out);
    }

    [[nodiscard]] core::error closedir(dir_handle h) noexcept
    {
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        fs::backend_handle bh{};
        {
            const core::scoped_lock tguard(m_table_mtx);
            if (h.slot >= MaxOpenDirs || !m_dirs[h.slot].active ||
                m_dirs[h.slot].generation != h.generation)
            {
                return core::error::invalid_argument;
            }
            dir_slot& slot = m_dirs[h.slot];
            mount_slot& ms = m_mounts[slot.mount_idx];
            backend = ms.backend;
            vmtx = ms.volume_mtx;
            bh = slot.backend_h;
            slot.active = false;
            ++slot.generation;
            if (ms.open_count > 0U)
            {
                --ms.open_count;
            }
            if (ms.removed)
            {
                return core::error::ok;
            }
        }
        const core::scoped_lock vguard(vmtx);
        return backend->closedir(bh);
    }

    [[nodiscard]] core::error sync_all() noexcept
    {
        std::array<fs::filesystem_backend*, MaxMounts> backends{};
        std::array<core::mutex_interface*, MaxMounts> mutexes{};
        std::size_t n = 0U;
        {
            const core::scoped_lock tguard(m_table_mtx);
            for (const mount_slot& ms : m_mounts)
            {
                if (ms.active && !ms.removed && ms.backend != nullptr)
                {
                    backends[n] = ms.backend;
                    mutexes[n] = ms.volume_mtx;
                    ++n;
                }
            }
        }
        core::error first_err = core::error::ok;
        for (std::size_t i = 0; i < n; ++i)
        {
            const core::scoped_lock vguard(mutexes[i]);
            const core::error err = backends[i]->sync_volume();
            if (err != core::error::ok && first_err == core::error::ok)
            {
                first_err = err;
            }
        }
        return first_err;
    }

private:
    struct mount_slot
    {
        bool active{false};
        bool removed{false};
        bool read_only{false};
        core::fixed_string<fs::k_max_path_len> mount_point{};
        fs::filesystem_backend* backend{nullptr};
        core::mutex_interface* volume_mtx{nullptr};
        std::size_t open_count{0U};
    };

    struct file_slot
    {
        bool active{false};
        uint16_t generation{1U};
        std::size_t mount_idx{0U};
        fs::backend_handle backend_h{};
        bool has_read{false};
        bool has_write{false};
        share_mode sharing{share_mode::read};
        core::fixed_string<fs::k_max_path_len> canonical_path{};
    };

    struct dir_slot
    {
        bool active{false};
        uint16_t generation{1U};
        std::size_t mount_idx{0U};
        fs::backend_handle backend_h{};
    };

    [[nodiscard]] static core::error normalize_path(
        std::string_view in, core::fixed_string<fs::k_max_path_len>& out) noexcept
    {
        if (in.empty() || in[0] != '/')
        {
            return core::error::invalid_argument;
        }
        out.clear();
        if (out.push_back('/') != core::error::ok)
        {
            return core::error::path_too_long;
        }
        bool prev_slash = true;
        for (std::size_t i = 1U; i < in.size(); ++i)
        {
            const char c = in[i];
            if (c == '/')
            {
                if (!prev_slash)
                {
                    if (out.push_back('/') != core::error::ok)
                    {
                        return core::error::path_too_long;
                    }
                    prev_slash = true;
                }
            }
            else
            {
                if (out.push_back(c) != core::error::ok)
                {
                    return core::error::path_too_long;
                }
                prev_slash = false;
            }
        }
        if (out.size() > 1U && out[out.size() - 1U] == '/')
        {
            out.resize_shrink(out.size() - 1U);
        }
        return core::error::ok;
    }

    [[nodiscard]] std::size_t find_exact_mount_locked(std::string_view norm_mp) const noexcept
    {
        for (std::size_t i = 0; i < MaxMounts; ++i)
        {
            if (m_mounts[i].active && m_mounts[i].mount_point.view() == norm_mp)
            {
                return i;
            }
        }
        return MaxMounts;
    }

    [[nodiscard]] std::size_t resolve_mount_locked(
        std::string_view norm_path,
        core::fixed_string<fs::k_max_path_len>& rel_out) const noexcept
    {
        std::size_t best_idx = MaxMounts;
        std::size_t best_len = 0U;

        for (std::size_t i = 0; i < MaxMounts; ++i)
        {
            if (!m_mounts[i].active)
            {
                continue;
            }
            const std::string_view mp = m_mounts[i].mount_point.view();
            if (mp == "/")
            {
                if (best_len < 1U)
                {
                    best_idx = i;
                    best_len = 1U;
                }
            }
            else if (norm_path.size() >= mp.size() &&
                     norm_path.substr(0U, mp.size()) == mp &&
                     (norm_path.size() == mp.size() || norm_path[mp.size()] == '/'))
            {
                if (mp.size() > best_len)
                {
                    best_idx = i;
                    best_len = mp.size();
                }
            }
        }

        if (best_idx < MaxMounts)
        {
            const std::string_view mp = m_mounts[best_idx].mount_point.view();
            if (mp == "/")
            {
                (void)rel_out.assign(norm_path);
            }
            else if (norm_path.size() == mp.size())
            {
                (void)rel_out.assign("/");
            }
            else
            {
                (void)rel_out.assign(norm_path.substr(mp.size()));
            }
        }
        return best_idx;
    }

    [[nodiscard]] bool is_valid_file_locked(file_handle h) const noexcept
    {
        return h.slot < MaxOpenFiles && m_files[h.slot].active &&
               m_files[h.slot].generation == h.generation;
    }

    [[nodiscard]] core::error lookup_file_locked(file_handle h,
                                                 fs::filesystem_backend*& backend,
                                                 core::mutex_interface*& vmtx,
                                                 fs::backend_handle& bh) const noexcept
    {
        if (!is_valid_file_locked(h))
        {
            return core::error::invalid_argument;
        }
        const mount_slot& ms = m_mounts[m_files[h.slot].mount_idx];
        if (!ms.active || ms.removed)
        {
            return core::error::device_removed;
        }
        backend = ms.backend;
        vmtx = ms.volume_mtx;
        bh = m_files[h.slot].backend_h;
        return core::error::ok;
    }

    [[nodiscard]] bool has_delete_conflict_locked(std::size_t mount_idx,
                                                  std::string_view norm_path) const noexcept
    {
        for (const file_slot& slot : m_files)
        {
            if (slot.active && slot.mount_idx == mount_idx &&
                slot.canonical_path.view() == norm_path &&
                !has_share(slot.sharing, share_mode::delete_ok))
            {
                return true;
            }
        }
        return false;
    }

    void invalidate_mount_handles_locked(std::size_t mount_idx) noexcept
    {
        for (file_slot& slot : m_files)
        {
            if (slot.active && slot.mount_idx == mount_idx)
            {
                slot.active = false;
                ++slot.generation;
            }
        }
        for (dir_slot& slot : m_dirs)
        {
            if (slot.active && slot.mount_idx == mount_idx)
            {
                slot.active = false;
                ++slot.generation;
            }
        }
        m_mounts[mount_idx].open_count = 0U;
    }

    [[nodiscard]] core::error resolve_target(std::string_view path,
                                             core::fixed_string<fs::k_max_path_len>& rel,
                                             fs::filesystem_backend*& backend,
                                             core::mutex_interface*& vmtx,
                                             bool require_writable) noexcept
    {
        core::fixed_string<fs::k_max_path_len> norm;
        if (normalize_path(path, norm) != core::error::ok)
        {
            return core::error::invalid_argument;
        }
        const core::scoped_lock tguard(m_table_mtx);
        const std::size_t midx = resolve_mount_locked(norm.view(), rel);
        if (midx >= MaxMounts)
        {
            return core::error::not_mounted;
        }
        if (m_mounts[midx].removed)
        {
            return core::error::device_removed;
        }
        if (require_writable && m_mounts[midx].read_only)
        {
            return core::error::read_only;
        }
        backend = m_mounts[midx].backend;
        vmtx = m_mounts[midx].volume_mtx;
        return core::error::ok;
    }

    core::mutex_interface* m_table_mtx{nullptr};
    observability::storage_metrics* m_metrics{nullptr};
    const core::monotonic_clock* m_clk{nullptr};
    std::array<mount_slot, MaxMounts> m_mounts{};
    std::array<file_slot, MaxOpenFiles> m_files{};
    std::array<dir_slot, MaxOpenDirs> m_dirs{};
};

} // namespace atlas::vfs
