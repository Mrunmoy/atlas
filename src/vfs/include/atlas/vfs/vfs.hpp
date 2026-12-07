// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file vfs.hpp
/// @brief Caller-owned, zero-allocation Virtual File System with per-volume concurrency, safe lifecycle, and file sharing.

#pragma once

#include "atlas/core/error.hpp"
#include "atlas/core/fixed_string.hpp"
#include "atlas/core/result.hpp"
#include "atlas/core/sync.hpp"
#include "atlas/core/time.hpp"
#include "atlas/fs/backend.hpp"
#include "atlas/observability/metrics.hpp"

#include <array>
#include <atomic>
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
///
/// Lock hierarchy (strictly deadlock-free):
/// - `m_table_mtx` protects mount/handle tables and `in_flight` reference counts ONLY (never held across I/O).
/// - `volume_mutex` protects backend calls for one mounted volume; independent volumes progress concurrently.
/// - Every operation acquires an `in_flight` lease under `m_table_mtx` before releasing `m_table_mtx` and
///   acquiring `volume_mutex`. `close()` and `unmount()` acquire `volume_mutex` before closing/unmounting
///   the backend, guaranteeing backend handles and mount resources remain valid across all in-flight ops.
template <std::size_t MaxMounts = 4U, std::size_t MaxOpenFiles = 16U, std::size_t MaxOpenDirs = 8U>
class vfs_instance
{
public:
    explicit vfs_instance(core::mutex_interface* table_mutex = nullptr,
                          observability::storage_metrics* metrics = nullptr,
                          const core::monotonic_clock* clk = nullptr,
                          core::condvar_interface* quiesce_cv = nullptr) noexcept
        : m_table_mtx(table_mutex)
        , m_metrics(metrics)
        , m_clk(clk)
        , m_quiesce_cv(quiesce_cv)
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

        std::size_t free_slot = MaxMounts;
        {
            const core::scoped_lock tguard(m_table_mtx);
            for (std::size_t i = 0; i < MaxMounts; ++i)
            {
                if (m_mounts[i].active)
                {
                    if (m_mounts[i].mount_point == norm_mp || m_mounts[i].backend == &backend)
                    {
                        return core::error::already_mounted;
                    }
                }
                else if (m_mounts[i].in_flight == 0U && free_slot == MaxMounts)
                {
                    free_slot = i;
                }
            }
            if (free_slot == MaxMounts)
            {
                return core::error::pool_exhausted;
            }
            // Reserve slot before calling backend.mount() so validation failures never leave
            // the backend mounted, and concurrent ops cannot enter until mounting completes.
            mount_slot& ms = m_mounts[free_slot];
            ms.active = true;
            ms.unmounting.store(true, std::memory_order_release);
            ms.removed.store(false, std::memory_order_release);
            ms.read_only = opts.read_only;
            ms.case_sensitive = true;
            ms.backend = &backend;
            ms.volume_mtx = opts.volume_mutex;
            ms.open_count = 0U;
            ms.in_flight = 0U;
            (void)ms.mount_point.assign(norm_mp.view());
        }

        core::error merr = core::error::ok;
        bool case_sensitive = true;
        {
            const core::scoped_lock vguard(opts.volume_mutex);
            if (!backend.is_mounted())
            {
                merr = backend.mount(opts.read_only);
            }
            if (merr == core::error::ok)
            {
                case_sensitive = backend.capabilities().supports_case_sensitive;
            }
        }

        const core::scoped_lock tguard(m_table_mtx);
        mount_slot& ms = m_mounts[free_slot];
        if (merr != core::error::ok)
        {
            ms.active = false;
            ms.unmounting.store(false, std::memory_order_release);
            ms.backend = nullptr;
            ms.volume_mtx = nullptr;
            return merr;
        }
        ms.case_sensitive = case_sensitive;
        ms.unmounting.store(false, std::memory_order_release);
        return core::error::ok;
    }

    [[nodiscard]] core::error unmount(std::string_view mount_point, bool force = false) noexcept
    {
        core::fixed_string<fs::k_max_path_len> norm_mp;
        if (normalize_path(mount_point, norm_mp) != core::error::ok)
        {
            return core::error::invalid_argument;
        }

        std::size_t idx = MaxMounts;
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;

        {
            const core::scoped_lock tguard(m_table_mtx);
            idx = find_exact_mount_locked(norm_mp.view());
            if (idx >= MaxMounts)
            {
                return core::error::not_mounted;
            }
            mount_slot& ms = m_mounts[idx];
            if (ms.unmounting.load(std::memory_order_acquire))
            {
                return core::error::busy;
            }
            if ((ms.open_count > 0U || ms.in_flight > 0U) && !force)
            {
                return core::error::busy;
            }
            // Mark unmounting so no new operations can enter this mount
            ms.unmounting.store(true, std::memory_order_release);
            backend = ms.backend;
            vmtx = ms.volume_mtx;
        }

        // Wait for any already-in-flight operations on this mount to release their leases
        // via the execution PAL (never busy-spins on preemptive RTOSes; returns busy on bare metal).
        {
            const core::scoped_lock tguard(m_table_mtx);
            while (m_mounts[idx].in_flight > 0U)
            {
                if (!wait_quiesce_locked())
                {
                    m_mounts[idx].unmounting.store(false, std::memory_order_release);
                    return core::error::busy;
                }
            }
        }

        // Collect any remaining open backend handles under table lock and invalidate VFS slots.
        std::array<fs::backend_handle, MaxOpenFiles> open_files{};
        std::size_t open_file_cnt = 0U;
        std::array<fs::backend_handle, MaxOpenDirs> open_dirs{};
        std::size_t open_dir_cnt = 0U;
        if (force)
        {
            const core::scoped_lock tguard(m_table_mtx);
            for (file_slot& slot : m_files)
            {
                if (slot.active && slot.mount_idx == idx)
                {
                    if (slot.ready && open_file_cnt < MaxOpenFiles)
                    {
                        open_files[open_file_cnt++] = slot.backend_h;
                    }
                    slot.active = false;
                    slot.closing = false;
                    slot.ready = false;
                    ++slot.generation;
                }
            }
            for (dir_slot& slot : m_dirs)
            {
                if (slot.active && slot.mount_idx == idx)
                {
                    if (slot.ready && open_dir_cnt < MaxOpenDirs)
                    {
                        open_dirs[open_dir_cnt++] = slot.backend_h;
                    }
                    slot.active = false;
                    slot.closing = false;
                    slot.ready = false;
                    ++slot.generation;
                }
            }
            m_mounts[idx].open_count = 0U;
        }

        // Close collected backend handles and unmount under volume mutex.
        core::error unmount_err = core::error::ok;
        if (backend != nullptr)
        {
            const core::scoped_lock vguard(vmtx);
            if (backend->is_mounted())
            {
                for (std::size_t i = 0; i < open_file_cnt; ++i)
                {
                    (void)backend->close(open_files[i]);
                }
                for (std::size_t i = 0; i < open_dir_cnt; ++i)
                {
                    (void)backend->closedir(open_dirs[i]);
                }
                unmount_err = backend->unmount();
            }
        }

        {
            const core::scoped_lock tguard(m_table_mtx);
            mount_slot& ms = m_mounts[idx];
            if (unmount_err != core::error::ok && !force)
            {
                ms.unmounting.store(false, std::memory_order_release);
                return unmount_err;
            }
            ms.active = false;
            ms.unmounting.store(false, std::memory_order_release);
            ms.backend = nullptr;
            ms.volume_mtx = nullptr;
            ms.open_count = 0U;
        }
        return unmount_err;
    }

    /// Mark a mounted volume as unexpectedly removed (rejects new I/O and invalidates VFS handles;
    /// callers should subsequently call `unmount(mount_point, true)` to drain and release backend state).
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
            m_mounts[idx].removed.store(true, std::memory_order_release);
            invalidate_mount_handles_locked(idx);
            if (m_metrics != nullptr)
            {
                m_metrics->recovery_events.fetch_add(1U, std::memory_order_relaxed);
            }
        }
    }

    [[nodiscard]] std::size_t active_open_files() const noexcept
    {
        const core::scoped_lock tguard(m_table_mtx);
        std::size_t cnt = 0U;
        for (const file_slot& s : m_files)
        {
            if (s.active)
            {
                ++cnt;
            }
        }
        return cnt;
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

        {
            const core::scoped_lock tguard(m_table_mtx);
            mount_idx = resolve_mount_locked(norm_path.view(), rel_path);
            if (mount_idx >= MaxMounts)
            {
                return core::error::not_mounted;
            }
            mount_slot& ms = m_mounts[mount_idx];
            if (ms.unmounting)
            {
                return core::error::not_mounted;
            }
            if (ms.removed)
            {
                return core::error::device_removed;
            }
            if (ms.read_only && want_write)
            {
                return core::error::read_only;
            }

            // Enforce file-sharing policy (case-insensitive for FAT/HFS+, case-sensitive for LittleFS/HFSX)
            for (const file_slot& fs_slot : m_files)
            {
                if (!fs_slot.active || fs_slot.closing || fs_slot.mount_idx != mount_idx ||
                    !paths_equal(fs_slot.canonical_path.view(), norm_path.view(),
                                 ms.case_sensitive))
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
                if (!m_files[i].active && m_files[i].in_flight == 0U)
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
            slot.closing = false;
            slot.ready = false;
            slot.mount_idx = mount_idx;
            slot.has_read = want_read;
            slot.has_write = want_write;
            slot.sharing = sharing;
            slot.in_flight = 1U;
            (void)slot.canonical_path.assign(norm_path.view());
            ++ms.open_count;
            ++ms.in_flight;
            backend = ms.backend;
            vmtx = ms.volume_mtx;
        }

        core::result<fs::backend_handle> bh = core::error::internal_error;
        {
            const core::scoped_lock vguard(vmtx);
            const observability::scoped_latency ftimer(
                m_clk, m_metrics, observability::layer_id::filesystem);
            if (!m_mounts[mount_idx].removed.load(std::memory_order_acquire) &&
                !m_mounts[mount_idx].unmounting.load(std::memory_order_acquire) &&
                backend->is_mounted())
            {
                bh = backend->open(rel_path.view(), flags);
            }
            else
            {
                bh = m_mounts[mount_idx].removed.load(std::memory_order_acquire)
                         ? core::error::device_removed
                         : core::error::not_mounted;
            }
        }

        bool need_cleanup_close = false;
        fs::backend_handle leak_h{};
        core::error fail_err = core::error::ok;
        {
            const core::scoped_lock tguard(m_table_mtx);
            file_slot& slot = m_files[slot_idx];
            mount_slot& ms = m_mounts[mount_idx];
            if (!bh.has_value() || !slot.active ||
                ms.removed.load(std::memory_order_acquire) ||
                ms.unmounting.load(std::memory_order_acquire))
            {
                if (bh.has_value())
                {
                    // Keep ms.in_flight pinned across cleanup close so unmount cannot race teardown.
                    need_cleanup_close = true;
                    leak_h = bh.value();
                    fail_err = ms.removed.load(std::memory_order_acquire)
                                   ? core::error::device_removed
                                   : core::error::not_mounted;
                }
                else
                {
                    fail_err = bh.err();
                }
                if (slot.in_flight > 0U)
                {
                    --slot.in_flight;
                }
                if (!need_cleanup_close && ms.in_flight > 0U)
                {
                    --ms.in_flight;
                }
                slot.active = false;
                slot.closing = false;
                slot.ready = false;
                ++slot.generation;
                if (ms.open_count > 0U)
                {
                    --ms.open_count;
                }
            }
            else
            {
                if (slot.in_flight > 0U)
                {
                    --slot.in_flight;
                }
                if (ms.in_flight > 0U)
                {
                    --ms.in_flight;
                }
                slot.backend_h = bh.value();
                slot.ready = true;
                return file_handle{.slot = slot_idx, .generation = slot.generation};
            }
        }

        if (need_cleanup_close)
        {
            {
                const core::scoped_lock vguard(vmtx);
                if (backend->is_mounted())
                {
                    (void)backend->close(leak_h);
                }
            }
            release_mount_lease(mount_idx);
        }
        return fail_err;
    }

    [[nodiscard]] core::error close(file_handle h) noexcept
    {
        std::size_t midx = MaxMounts;
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        fs::backend_handle bh{};
        bool removed = false;

        // Phase 1: mark slot closing + bump generation so no new op can enter on `h`.
        {
            const core::scoped_lock tguard(m_table_mtx);
            if (!is_valid_file_locked(h))
            {
                return core::error::invalid_argument;
            }
            file_slot& slot = m_files[h.slot];
            midx = slot.mount_idx;
            mount_slot& ms = m_mounts[midx];
            slot.closing = true;
            ++slot.generation; // Immediately reject any future ops on stale handle `h`
            ++ms.in_flight;    // Pin mount until close finishes
        }

        // Phase 2: drain all already-in-flight read/write/seek/truncate/sync ops on this slot
        // via the execution PAL BEFORE calling backend->close(bh) (priority-safe, no busy-spin).
        {
            const core::scoped_lock tguard(m_table_mtx);
            file_slot& slot = m_files[h.slot];
            while (slot.in_flight > 0U)
            {
                if (!wait_quiesce_locked())
                {
                    // Single-threaded bare-metal reentrant close while op in-flight: undo cleanly.
                    slot.closing = false;
                    if (m_mounts[midx].in_flight > 0U)
                    {
                        --m_mounts[midx].in_flight;
                    }
                    return core::error::busy;
                }
            }
            // Pin slot.in_flight while backend->close() runs so invalidate/reuse cannot steal it.
            ++slot.in_flight;
            mount_slot& ms = m_mounts[midx];
            backend = ms.backend;
            vmtx = ms.volume_mtx;
            bh = slot.backend_h;
            removed = !slot.active || !slot.ready ||
                      ms.removed.load(std::memory_order_acquire) ||
                      ms.unmounting.load(std::memory_order_acquire) || !ms.active;
        }

        core::error cerr = core::error::ok;
        if (!removed && backend != nullptr)
        {
            const core::scoped_lock vguard(vmtx);
            if (backend->is_mounted())
            {
                cerr = backend->close(bh);
            }
        }

        {
            const core::scoped_lock tguard(m_table_mtx);
            file_slot& slot = m_files[h.slot];
            mount_slot& ms = m_mounts[midx];
            if (slot.in_flight > 0U)
            {
                --slot.in_flight;
            }
            if (slot.active)
            {
                slot.active = false;
                if (ms.open_count > 0U)
                {
                    --ms.open_count;
                }
            }
            slot.closing = false;
            slot.ready = false;
            if (ms.in_flight > 0U)
            {
                --ms.in_flight;
            }
            notify_quiesce_locked();
        }
        return cerr;
    }

    [[nodiscard]] core::result<std::size_t> read(file_handle h, std::span<uint8_t> out) noexcept
    {
        const observability::scoped_latency timer(m_clk, m_metrics, observability::layer_id::vfs);
        op_lease lease{};
        const core::error lerr = acquire_file_lease(h, false, lease);
        if (lerr != core::error::ok)
        {
            return lerr;
        }

        core::result<std::size_t> res = core::error::device_removed;
        {
            const core::scoped_lock vguard(lease.vmtx);
            const observability::scoped_latency ftimer(
                m_clk, m_metrics, observability::layer_id::filesystem);
            if (lease.backend->is_mounted() && !m_mounts[lease.mount_idx].removed &&
                !m_mounts[lease.mount_idx].unmounting)
            {
                res = lease.backend->read(lease.bh, out);
            }
        }
        release_file_lease(lease);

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
        op_lease lease{};
        const core::error lerr = acquire_file_lease(h, true, lease);
        if (lerr != core::error::ok)
        {
            return lerr;
        }

        core::result<std::size_t> res = core::error::device_removed;
        {
            const core::scoped_lock vguard(lease.vmtx);
            const observability::scoped_latency ftimer(
                m_clk, m_metrics, observability::layer_id::filesystem);
            if (lease.backend->is_mounted() && !m_mounts[lease.mount_idx].removed &&
                !m_mounts[lease.mount_idx].unmounting)
            {
                res = lease.backend->write(lease.bh, data);
            }
        }
        release_file_lease(lease);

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
        op_lease lease{};
        const core::error lerr = acquire_file_lease(h, false, lease);
        if (lerr != core::error::ok)
        {
            return lerr;
        }
        core::result<uint64_t> res = core::error::device_removed;
        {
            const core::scoped_lock vguard(lease.vmtx);
            if (lease.backend->is_mounted() && !m_mounts[lease.mount_idx].removed)
            {
                res = lease.backend->seek(lease.bh, offset, origin);
            }
        }
        release_file_lease(lease);
        return res;
    }

    [[nodiscard]] core::result<uint64_t> tell(file_handle h) noexcept
    {
        op_lease lease{};
        const core::error lerr = acquire_file_lease(h, false, lease);
        if (lerr != core::error::ok)
        {
            return lerr;
        }
        core::result<uint64_t> res = core::error::device_removed;
        {
            const core::scoped_lock vguard(lease.vmtx);
            if (lease.backend->is_mounted() && !m_mounts[lease.mount_idx].removed)
            {
                res = lease.backend->tell(lease.bh);
            }
        }
        release_file_lease(lease);
        return res;
    }

    [[nodiscard]] core::error truncate(file_handle h, uint64_t new_size) noexcept
    {
        op_lease lease{};
        const core::error lerr = acquire_file_lease(h, true, lease);
        if (lerr != core::error::ok)
        {
            return lerr;
        }
        core::error err = core::error::device_removed;
        {
            const core::scoped_lock vguard(lease.vmtx);
            if (lease.backend->is_mounted() && !m_mounts[lease.mount_idx].removed)
            {
                err = lease.backend->truncate(lease.bh, new_size);
            }
        }
        release_file_lease(lease);
        return err;
    }

    [[nodiscard]] core::error sync(file_handle h) noexcept
    {
        op_lease lease{};
        const core::error lerr = acquire_file_lease(h, false, lease);
        if (lerr != core::error::ok)
        {
            return lerr;
        }
        core::error err = core::error::device_removed;
        {
            const core::scoped_lock vguard(lease.vmtx);
            if (lease.backend->is_mounted() && !m_mounts[lease.mount_idx].removed)
            {
                err = lease.backend->sync_file(lease.bh);
            }
        }
        release_file_lease(lease);
        return err;
    }

    // ── path & directory operations ──────────────────────────────

    [[nodiscard]] core::result<fs::file_status> stat(std::string_view path) noexcept
    {
        mount_lease ml{};
        core::fixed_string<fs::k_max_path_len> rel;
        const core::error rerr = acquire_mount_lease(path, rel, false, ml);
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        core::result<fs::file_status> res = core::error::device_removed;
        {
            const core::scoped_lock vguard(ml.vmtx);
            if (ml.backend->is_mounted() && !m_mounts[ml.mount_idx].removed)
            {
                res = ml.backend->stat(rel.view());
            }
        }
        release_mount_lease(ml.mount_idx);
        return res;
    }

    [[nodiscard]] core::result<fs::space_info> statvfs(std::string_view path) noexcept
    {
        mount_lease ml{};
        core::fixed_string<fs::k_max_path_len> rel;
        const core::error rerr = acquire_mount_lease(path, rel, false, ml);
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        core::result<fs::space_info> res = core::error::device_removed;
        {
            const core::scoped_lock vguard(ml.vmtx);
            if (ml.backend->is_mounted() && !m_mounts[ml.mount_idx].removed)
            {
                res = ml.backend->statvfs();
            }
        }
        release_mount_lease(ml.mount_idx);
        return res;
    }

    [[nodiscard]] core::error mkdir(std::string_view path) noexcept
    {
        mount_lease ml{};
        core::fixed_string<fs::k_max_path_len> rel;
        const core::error rerr = acquire_mount_lease(path, rel, true, ml);
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        core::error err = core::error::device_removed;
        {
            const core::scoped_lock vguard(ml.vmtx);
            if (ml.backend->is_mounted() && !m_mounts[ml.mount_idx].removed)
            {
                err = ml.backend->mkdir(rel.view());
            }
        }
        release_mount_lease(ml.mount_idx);
        return err;
    }

    [[nodiscard]] core::error rmdir(std::string_view path) noexcept
    {
        mount_lease ml{};
        core::fixed_string<fs::k_max_path_len> rel;
        const core::error rerr = acquire_mount_lease(path, rel, true, ml);
        if (rerr != core::error::ok)
        {
            return rerr;
        }
        core::error err = core::error::device_removed;
        {
            const core::scoped_lock vguard(ml.vmtx);
            if (ml.backend->is_mounted() && !m_mounts[ml.mount_idx].removed)
            {
                err = ml.backend->rmdir(rel.view());
            }
        }
        release_mount_lease(ml.mount_idx);
        return err;
    }

    [[nodiscard]] core::error unlink(std::string_view path) noexcept
    {
        core::fixed_string<fs::k_max_path_len> norm;
        if (normalize_path(path, norm) != core::error::ok)
        {
            return core::error::invalid_argument;
        }
        core::fixed_string<fs::k_max_path_len> rel;
        mount_lease ml{};
        {
            const core::scoped_lock tguard(m_table_mtx);
            const std::size_t midx = resolve_mount_locked(norm.view(), rel);
            if (midx >= MaxMounts || m_mounts[midx].unmounting)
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
            ++m_mounts[midx].in_flight;
            ml.mount_idx = midx;
            ml.backend = m_mounts[midx].backend;
            ml.vmtx = m_mounts[midx].volume_mtx;
        }
        core::error err = core::error::device_removed;
        {
            const core::scoped_lock vguard(ml.vmtx);
            if (ml.backend->is_mounted() && !m_mounts[ml.mount_idx].removed)
            {
                err = ml.backend->unlink(rel.view());
            }
        }
        release_mount_lease(ml.mount_idx);
        return err;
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
        mount_lease ml{};

        {
            const core::scoped_lock tguard(m_table_mtx);
            const std::size_t m_old = resolve_mount_locked(norm_old.view(), rel_old);
            const std::size_t m_new = resolve_mount_locked(norm_new.view(), rel_new);
            if (m_old >= MaxMounts || m_new >= MaxMounts || m_mounts[m_old].unmounting)
            {
                return core::error::not_mounted;
            }
            if (m_old != m_new)
            {
                return core::error::unsupported;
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
            ++m_mounts[m_old].in_flight;
            ml.mount_idx = m_old;
            ml.backend = m_mounts[m_old].backend;
            ml.vmtx = m_mounts[m_old].volume_mtx;
        }
        core::error err = core::error::device_removed;
        {
            const core::scoped_lock vguard(ml.vmtx);
            if (ml.backend->is_mounted() && !m_mounts[ml.mount_idx].removed)
            {
                err = ml.backend->rename(rel_old.view(), rel_new.view());
            }
        }
        release_mount_lease(ml.mount_idx);
        return err;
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
            if (midx >= MaxMounts || m_mounts[midx].unmounting)
            {
                return core::error::not_mounted;
            }
            if (m_mounts[midx].removed)
            {
                return core::error::device_removed;
            }
            for (uint16_t i = 0; i < MaxOpenDirs; ++i)
            {
                if (!m_dirs[i].active && m_dirs[i].in_flight == 0U)
                {
                    slot_idx = i;
                    break;
                }
            }
            if (slot_idx == UINT16_MAX)
            {
                return core::error::handle_exhausted;
            }
            dir_slot& dslot = m_dirs[slot_idx];
            dslot.active = true;
            dslot.closing = false;
            dslot.ready = false;
            dslot.in_flight = 1U;
            dslot.mount_idx = midx;
            ++m_mounts[midx].open_count;
            ++m_mounts[midx].in_flight;
            backend = m_mounts[midx].backend;
            vmtx = m_mounts[midx].volume_mtx;
        }

        core::result<fs::backend_handle> bh = core::error::device_removed;
        {
            const core::scoped_lock vguard(vmtx);
            if (backend->is_mounted() && !m_mounts[midx].removed.load(std::memory_order_acquire) &&
                !m_mounts[midx].unmounting.load(std::memory_order_acquire))
            {
                bh = backend->opendir(rel.view());
            }
        }

        bool need_cleanup_close = false;
        fs::backend_handle leak_h{};
        core::error fail_err = core::error::ok;
        {
            const core::scoped_lock tguard(m_table_mtx);
            dir_slot& dslot = m_dirs[slot_idx];
            mount_slot& ms = m_mounts[midx];
            if (!bh.has_value() || !dslot.active ||
                ms.removed.load(std::memory_order_acquire) ||
                ms.unmounting.load(std::memory_order_acquire))
            {
                if (bh.has_value())
                {
                    need_cleanup_close = true;
                    leak_h = bh.value();
                    fail_err = ms.removed.load(std::memory_order_acquire)
                                   ? core::error::device_removed
                                   : core::error::not_mounted;
                }
                else
                {
                    fail_err = bh.err();
                }
                if (dslot.in_flight > 0U)
                {
                    --dslot.in_flight;
                }
                if (!need_cleanup_close && ms.in_flight > 0U)
                {
                    --ms.in_flight;
                }
                dslot.active = false;
                dslot.closing = false;
                dslot.ready = false;
                ++dslot.generation;
                if (ms.open_count > 0U)
                {
                    --ms.open_count;
                }
            }
            else
            {
                if (dslot.in_flight > 0U)
                {
                    --dslot.in_flight;
                }
                if (ms.in_flight > 0U)
                {
                    --ms.in_flight;
                }
                dslot.backend_h = bh.value();
                dslot.ready = true;
                return dir_handle{.slot = slot_idx, .generation = dslot.generation};
            }
        }

        if (need_cleanup_close)
        {
            {
                const core::scoped_lock vguard(vmtx);
                if (backend->is_mounted())
                {
                    (void)backend->closedir(leak_h);
                }
            }
            release_mount_lease(midx);
        }
        return fail_err;
    }

    [[nodiscard]] core::result<bool> readdir(dir_handle h, fs::dir_entry& out) noexcept
    {
        std::size_t midx = MaxMounts;
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        fs::backend_handle bh{};
        {
            const core::scoped_lock tguard(m_table_mtx);
            if (h.slot >= MaxOpenDirs || !m_dirs[h.slot].active || m_dirs[h.slot].closing ||
                !m_dirs[h.slot].ready || m_dirs[h.slot].generation != h.generation)
            {
                return core::error::invalid_argument;
            }
            midx = m_dirs[h.slot].mount_idx;
            mount_slot& ms = m_mounts[midx];
            if (!ms.active || ms.unmounting.load(std::memory_order_acquire) ||
                ms.removed.load(std::memory_order_acquire))
            {
                return core::error::device_removed;
            }
            ++m_dirs[h.slot].in_flight;
            ++ms.in_flight;
            backend = ms.backend;
            vmtx = ms.volume_mtx;
            bh = m_dirs[h.slot].backend_h;
        }
        core::result<bool> res = core::error::device_removed;
        {
            const core::scoped_lock vguard(vmtx);
            if (backend->is_mounted() && !m_mounts[midx].removed.load(std::memory_order_acquire) &&
                !m_mounts[midx].unmounting.load(std::memory_order_acquire))
            {
                res = backend->readdir(bh, out);
            }
        }
        {
            const core::scoped_lock tguard(m_table_mtx);
            if (m_dirs[h.slot].in_flight > 0U)
            {
                --m_dirs[h.slot].in_flight;
            }
            if (m_mounts[midx].in_flight > 0U)
            {
                --m_mounts[midx].in_flight;
            }
            notify_quiesce_locked();
        }
        return res;
    }

    [[nodiscard]] core::error closedir(dir_handle h) noexcept
    {
        std::size_t midx = MaxMounts;
        fs::filesystem_backend* backend = nullptr;
        core::mutex_interface* vmtx = nullptr;
        fs::backend_handle bh{};
        bool removed = false;
        {
            const core::scoped_lock tguard(m_table_mtx);
            if (h.slot >= MaxOpenDirs || !m_dirs[h.slot].active || m_dirs[h.slot].closing ||
                !m_dirs[h.slot].ready || m_dirs[h.slot].generation != h.generation)
            {
                return core::error::invalid_argument;
            }
            dir_slot& slot = m_dirs[h.slot];
            midx = slot.mount_idx;
            slot.closing = true;
            ++slot.generation;
            ++m_mounts[midx].in_flight;
        }
        {
            const core::scoped_lock tguard(m_table_mtx);
            dir_slot& slot = m_dirs[h.slot];
            while (slot.in_flight > 0U)
            {
                if (!wait_quiesce_locked())
                {
                    slot.closing = false;
                    if (m_mounts[midx].in_flight > 0U)
                    {
                        --m_mounts[midx].in_flight;
                    }
                    return core::error::busy;
                }
            }
            ++slot.in_flight;
            mount_slot& ms = m_mounts[midx];
            backend = ms.backend;
            vmtx = ms.volume_mtx;
            bh = slot.backend_h;
            removed = !slot.active || !slot.ready ||
                      ms.removed.load(std::memory_order_acquire) ||
                      ms.unmounting.load(std::memory_order_acquire) || !ms.active;
        }
        core::error err = core::error::ok;
        if (!removed && backend != nullptr)
        {
            const core::scoped_lock vguard(vmtx);
            if (backend->is_mounted())
            {
                err = backend->closedir(bh);
            }
        }
        {
            const core::scoped_lock tguard(m_table_mtx);
            dir_slot& slot = m_dirs[h.slot];
            mount_slot& ms = m_mounts[midx];
            if (slot.in_flight > 0U)
            {
                --slot.in_flight;
            }
            if (slot.active)
            {
                slot.active = false;
                if (ms.open_count > 0U)
                {
                    --ms.open_count;
                }
            }
            slot.closing = false;
            slot.ready = false;
            if (ms.in_flight > 0U)
            {
                --ms.in_flight;
            }
            notify_quiesce_locked();
        }
        return err;
    }

    [[nodiscard]] core::error sync_all() noexcept
    {
        std::array<mount_lease, MaxMounts> leases{};
        std::size_t n = 0U;
        {
            const core::scoped_lock tguard(m_table_mtx);
            for (std::size_t i = 0; i < MaxMounts; ++i)
            {
                mount_slot& ms = m_mounts[i];
                if (ms.active && !ms.unmounting && !ms.removed && ms.backend != nullptr)
                {
                    ++ms.in_flight;
                    leases[n++] = mount_lease{
                        .mount_idx = i,
                        .backend = ms.backend,
                        .vmtx = ms.volume_mtx,
                    };
                }
            }
        }
        core::error first_err = core::error::ok;
        for (std::size_t i = 0; i < n; ++i)
        {
            core::error err = core::error::ok;
            {
                const core::scoped_lock vguard(leases[i].vmtx);
                if (leases[i].backend->is_mounted())
                {
                    err = leases[i].backend->sync_volume();
                }
            }
            release_mount_lease(leases[i].mount_idx);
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
        std::atomic<bool> unmounting{false};
        std::atomic<bool> removed{false};
        bool read_only{false};
        bool case_sensitive{true};
        core::fixed_string<fs::k_max_path_len> mount_point{};
        fs::filesystem_backend* backend{nullptr};
        core::mutex_interface* volume_mtx{nullptr};
        std::size_t open_count{0U};
        std::size_t in_flight{0U};
    };

    struct file_slot
    {
        bool active{false};
        bool closing{false};
        bool ready{false};
        uint16_t generation{1U};
        std::size_t mount_idx{0U};
        fs::backend_handle backend_h{};
        bool has_read{false};
        bool has_write{false};
        share_mode sharing{share_mode::read};
        std::size_t in_flight{0U};
        core::fixed_string<fs::k_max_path_len> canonical_path{};
    };

    struct dir_slot
    {
        bool active{false};
        bool closing{false};
        bool ready{false};
        uint16_t generation{1U};
        std::size_t mount_idx{0U};
        fs::backend_handle backend_h{};
        std::size_t in_flight{0U};
    };

    struct op_lease
    {
        uint16_t file_slot_idx{UINT16_MAX};
        std::size_t mount_idx{MaxMounts};
        fs::filesystem_backend* backend{nullptr};
        core::mutex_interface* vmtx{nullptr};
        fs::backend_handle bh{};
    };

    struct mount_lease
    {
        std::size_t mount_idx{MaxMounts};
        fs::filesystem_backend* backend{nullptr};
        core::mutex_interface* vmtx{nullptr};
    };

    [[nodiscard]] static char ascii_lower(char c) noexcept
    {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }

    [[nodiscard]] static bool paths_equal(std::string_view a,
                                          std::string_view b,
                                          bool case_sensitive) noexcept
    {
        if (a.size() != b.size())
        {
            return false;
        }
        if (case_sensitive)
        {
            return a == b;
        }
        for (std::size_t i = 0; i < a.size(); ++i)
        {
            if (ascii_lower(a[i]) != ascii_lower(b[i]))
            {
                return false;
            }
        }
        return true;
    }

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
        return h.slot < MaxOpenFiles && m_files[h.slot].active && !m_files[h.slot].closing &&
               m_files[h.slot].ready && m_files[h.slot].generation == h.generation;
    }

    [[nodiscard]] core::error acquire_file_lease(file_handle h,
                                                 bool require_write,
                                                 op_lease& out) noexcept
    {
        const core::scoped_lock tguard(m_table_mtx);
        if (!is_valid_file_locked(h))
        {
            return core::error::invalid_argument;
        }
        file_slot& slot = m_files[h.slot];
        mount_slot& ms = m_mounts[slot.mount_idx];
        if (!ms.active || ms.unmounting || ms.removed)
        {
            return ms.removed ? core::error::device_removed : core::error::not_mounted;
        }
        if (require_write && !slot.has_write)
        {
            return core::error::read_only;
        }
        ++slot.in_flight;
        ++ms.in_flight;
        out.file_slot_idx = h.slot;
        out.mount_idx = slot.mount_idx;
        out.backend = ms.backend;
        out.vmtx = ms.volume_mtx;
        out.bh = slot.backend_h;
        return core::error::ok;
    }

    void release_file_lease(const op_lease& lease) noexcept
    {
        const core::scoped_lock tguard(m_table_mtx);
        if (lease.file_slot_idx < MaxOpenFiles && m_files[lease.file_slot_idx].in_flight > 0U)
        {
            --m_files[lease.file_slot_idx].in_flight;
        }
        if (lease.mount_idx < MaxMounts && m_mounts[lease.mount_idx].in_flight > 0U)
        {
            --m_mounts[lease.mount_idx].in_flight;
        }
        notify_quiesce_locked();
    }

    [[nodiscard]] core::error acquire_mount_lease(
        std::string_view path,
        core::fixed_string<fs::k_max_path_len>& rel,
        bool require_writable,
        mount_lease& out) noexcept
    {
        core::fixed_string<fs::k_max_path_len> norm;
        if (normalize_path(path, norm) != core::error::ok)
        {
            return core::error::invalid_argument;
        }
        const core::scoped_lock tguard(m_table_mtx);
        const std::size_t midx = resolve_mount_locked(norm.view(), rel);
        if (midx >= MaxMounts || m_mounts[midx].unmounting)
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
        ++m_mounts[midx].in_flight;
        out.mount_idx = midx;
        out.backend = m_mounts[midx].backend;
        out.vmtx = m_mounts[midx].volume_mtx;
        return core::error::ok;
    }

    void release_mount_lease(std::size_t mount_idx) noexcept
    {
        const core::scoped_lock tguard(m_table_mtx);
        if (mount_idx < MaxMounts && m_mounts[mount_idx].in_flight > 0U)
        {
            --m_mounts[mount_idx].in_flight;
        }
        notify_quiesce_locked();
    }

    [[nodiscard]] bool wait_quiesce_locked() noexcept
    {
        if (m_table_mtx == nullptr)
        {
            return false;
        }
        if (m_quiesce_cv != nullptr)
        {
            m_quiesce_cv->wait(*m_table_mtx);
            return true;
        }
        m_table_mtx->unlock();
        m_table_mtx->yield();
        m_table_mtx->lock();
        return true;
    }

    void notify_quiesce_locked() noexcept
    {
        if (m_quiesce_cv != nullptr)
        {
            m_quiesce_cv->notify_all();
        }
    }

    [[nodiscard]] bool has_delete_conflict_locked(std::size_t mount_idx,
                                                  std::string_view norm_path) const noexcept
    {
        const bool cs = m_mounts[mount_idx].case_sensitive;
        for (const file_slot& slot : m_files)
        {
            if (slot.active && !slot.closing && slot.mount_idx == mount_idx &&
                paths_equal(slot.canonical_path.view(), norm_path, cs) &&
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
                slot.closing = false;
                slot.ready = false;
                ++slot.generation;
            }
        }
        for (dir_slot& slot : m_dirs)
        {
            if (slot.active && slot.mount_idx == mount_idx)
            {
                slot.active = false;
                slot.closing = false;
                slot.ready = false;
                ++slot.generation;
            }
        }
        m_mounts[mount_idx].open_count = 0U;
    }

    mutable core::mutex_interface* m_table_mtx{nullptr};
    observability::storage_metrics* m_metrics{nullptr};
    const core::monotonic_clock* m_clk{nullptr};
    core::condvar_interface* m_quiesce_cv{nullptr};
    std::array<mount_slot, MaxMounts> m_mounts{};
    std::array<file_slot, MaxOpenFiles> m_files{};
    std::array<dir_slot, MaxOpenDirs> m_dirs{};
};

} // namespace atlas::vfs
