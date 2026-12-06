// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file external_fs_adapter.hpp
/// @brief Concrete C-vtable adapter implementing `atlas::fs::filesystem_backend` for third-party
///        C filesystems such as ChaN FatFs (`f_mount`/`f_open`/...) or Azure RTOS FileX
///        (`fx_media_open`/`fx_file_open`/...).

#pragma once

#include "atlas/fs/backend.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace atlas::adapters
{

/// Plain C function-pointer table implemented by an external filesystem integration
/// (e.g. ChaN FatFs or Azure RTOS FileX). All functions return 0 on success or a negative
/// integer error code mapped via `external_fs_ops::map_error`.
struct external_fs_ops
{
    const char* fs_name{"external"};
    bool supports_rename{true};
    bool supports_truncate{true};
    bool supports_case_sensitive{false};
    uint32_t max_name_len{63U};

    int (*mount)(void* ctx, bool read_only) noexcept{nullptr};
    int (*unmount)(void* ctx) noexcept{nullptr};
    int (*format)(void* ctx) noexcept{nullptr};
    int (*statvfs)(void* ctx, fs::space_info* out) noexcept{nullptr};
    int (*stat)(void* ctx, const char* path, fs::file_status* out) noexcept{nullptr};

    int (*open)(void* ctx, const char* path, fs::open_flags flags, uint32_t* out_id) noexcept{
        nullptr};
    int (*close)(void* ctx, uint32_t id) noexcept{nullptr};
    int (*read)(void* ctx, uint32_t id, uint8_t* dst, std::size_t len, std::size_t* out_n) noexcept{
        nullptr};
    int (*write)(void* ctx,
                 uint32_t id,
                 const uint8_t* src,
                 std::size_t len,
                 std::size_t* out_n) noexcept{nullptr};
    int (*seek)(void* ctx,
                uint32_t id,
                int64_t off,
                fs::seek_origin orig,
                uint64_t* out_pos) noexcept{nullptr};
    int (*truncate)(void* ctx, uint32_t id, uint64_t new_size) noexcept{nullptr};
    int (*sync_file)(void* ctx, uint32_t id) noexcept{nullptr};
    int (*sync_volume)(void* ctx) noexcept{nullptr};

    int (*mkdir)(void* ctx, const char* path) noexcept{nullptr};
    int (*rmdir)(void* ctx, const char* path) noexcept{nullptr};
    int (*unlink)(void* ctx, const char* path) noexcept{nullptr};
    int (*rename)(void* ctx, const char* old_p, const char* new_p) noexcept{nullptr};

    int (*opendir)(void* ctx, const char* path, uint32_t* out_id) noexcept{nullptr};
    int (*readdir)(void* ctx, uint32_t id, fs::dir_entry* out, bool* out_has_entry) noexcept{
        nullptr};
    int (*closedir)(void* ctx, uint32_t id) noexcept{nullptr};

    core::error (*map_error)(int rc) noexcept{nullptr};
};

/// Zero-allocation `atlas::fs::filesystem_backend` wrapper over `external_fs_ops`.
class external_fs_backend final : public fs::filesystem_backend
{
public:
    external_fs_backend(const external_fs_ops& ops, void* user_ctx) noexcept
        : m_ops(ops)
        , m_ctx(user_ctx)
    {
    }

    [[nodiscard]] fs::backend_capabilities capabilities() const noexcept override
    {
        return fs::backend_capabilities{
            .fs_name = (m_ops.fs_name != nullptr) ? m_ops.fs_name : "external",
            .concurrency = fs::concurrency_mode::volume_serialized,
            .durability = fs::durability_model::non_journaled,
            .max_file_size = 0xFFFFFFFFULL,
            .max_name_len = m_ops.max_name_len,
            .supports_rename = m_ops.supports_rename,
            .supports_truncate = m_ops.supports_truncate,
            .supports_case_sensitive = m_ops.supports_case_sensitive,
        };
    }

    [[nodiscard]] core::error mount(bool read_only = false) noexcept override
    {
        if (m_ops.mount == nullptr)
        {
            return core::error::unsupported;
        }
        const int rc = m_ops.mount(m_ctx, read_only);
        if (rc == 0)
        {
            m_mounted = true;
            return core::error::ok;
        }
        return map_err(rc);
    }

    [[nodiscard]] core::error unmount() noexcept override
    {
        if (m_ops.unmount == nullptr)
        {
            return core::error::unsupported;
        }
        const int rc = m_ops.unmount(m_ctx);
        m_mounted = false;
        return map_err(rc);
    }

    [[nodiscard]] bool is_mounted() const noexcept override
    {
        return m_mounted;
    }

    [[nodiscard]] core::error format(partition::destructive_authorization auth) noexcept override
    {
        if (!auth.confirmed)
        {
            return core::error::authorization_required;
        }
        if (m_ops.format == nullptr)
        {
            return core::error::unsupported;
        }
        return map_err(m_ops.format(m_ctx));
    }

    [[nodiscard]] core::result<fs::space_info> statvfs() noexcept override
    {
        if (m_ops.statvfs == nullptr)
        {
            return core::error::unsupported;
        }
        fs::space_info info{};
        const int rc = m_ops.statvfs(m_ctx, &info);
        if (rc != 0)
        {
            return map_err(rc);
        }
        return info;
    }

    [[nodiscard]] core::result<fs::file_status> stat(std::string_view path) noexcept override
    {
        if (m_ops.stat == nullptr)
        {
            return core::error::unsupported;
        }
        core::fixed_string<fs::k_max_path_len> cpath;
        if (cpath.assign(path) != core::error::ok)
        {
            return core::error::invalid_argument;
        }
        fs::file_status st{};
        const int rc = m_ops.stat(m_ctx, cpath.c_str(), &st);
        if (rc != 0)
        {
            return map_err(rc);
        }
        return st;
    }

    [[nodiscard]] core::result<fs::backend_handle> open(std::string_view path,
                                                        fs::open_flags flags) noexcept override
    {
        if (m_ops.open == nullptr)
        {
            return core::error::unsupported;
        }
        core::fixed_string<fs::k_max_path_len> cpath;
        if (cpath.assign(path) != core::error::ok)
        {
            return core::error::invalid_argument;
        }
        uint32_t id = 0U;
        const int rc = m_ops.open(m_ctx, cpath.c_str(), flags, &id);
        if (rc != 0)
        {
            return map_err(rc);
        }
        return fs::backend_handle{.id = id};
    }

    [[nodiscard]] core::error close(fs::backend_handle h) noexcept override
    {
        if (m_ops.close == nullptr)
        {
            return core::error::unsupported;
        }
        return map_err(m_ops.close(m_ctx, h.id));
    }

    [[nodiscard]] core::result<std::size_t> read(fs::backend_handle h,
                                                 std::span<uint8_t> out) noexcept override
    {
        if (m_ops.read == nullptr)
        {
            return core::error::unsupported;
        }
        std::size_t n = 0U;
        const int rc = m_ops.read(m_ctx, h.id, out.data(), out.size(), &n);
        if (rc != 0)
        {
            return map_err(rc);
        }
        return n;
    }

    [[nodiscard]] core::result<std::size_t> write(fs::backend_handle h,
                                                  std::span<const uint8_t> data) noexcept override
    {
        if (m_ops.write == nullptr)
        {
            return core::error::unsupported;
        }
        std::size_t n = 0U;
        const int rc = m_ops.write(m_ctx, h.id, data.data(), data.size(), &n);
        if (rc != 0)
        {
            return map_err(rc);
        }
        return n;
    }

    [[nodiscard]] core::result<uint64_t> seek(fs::backend_handle h,
                                              int64_t offset,
                                              fs::seek_origin origin) noexcept override
    {
        if (m_ops.seek == nullptr)
        {
            return core::error::unsupported;
        }
        uint64_t pos = 0U;
        const int rc = m_ops.seek(m_ctx, h.id, offset, origin, &pos);
        if (rc != 0)
        {
            return map_err(rc);
        }
        return pos;
    }

    [[nodiscard]] core::result<uint64_t> tell(fs::backend_handle h) noexcept override
    {
        return seek(h, 0, fs::seek_origin::cur);
    }

    [[nodiscard]] core::error truncate(fs::backend_handle h, uint64_t new_size) noexcept override
    {
        if (m_ops.truncate == nullptr)
        {
            return core::error::unsupported;
        }
        return map_err(m_ops.truncate(m_ctx, h.id, new_size));
    }

    [[nodiscard]] core::error sync_file(fs::backend_handle h) noexcept override
    {
        if (m_ops.sync_file == nullptr)
        {
            return core::error::ok;
        }
        return map_err(m_ops.sync_file(m_ctx, h.id));
    }

    [[nodiscard]] core::error sync_volume() noexcept override
    {
        if (m_ops.sync_volume == nullptr)
        {
            return core::error::ok;
        }
        return map_err(m_ops.sync_volume(m_ctx));
    }

    [[nodiscard]] core::error mkdir(std::string_view path) noexcept override
    {
        if (m_ops.mkdir == nullptr)
        {
            return core::error::unsupported;
        }
        core::fixed_string<fs::k_max_path_len> cpath;
        if (cpath.assign(path) != core::error::ok)
        {
            return core::error::invalid_argument;
        }
        return map_err(m_ops.mkdir(m_ctx, cpath.c_str()));
    }

    [[nodiscard]] core::error rmdir(std::string_view path) noexcept override
    {
        if (m_ops.rmdir == nullptr)
        {
            return core::error::unsupported;
        }
        core::fixed_string<fs::k_max_path_len> cpath;
        if (cpath.assign(path) != core::error::ok)
        {
            return core::error::invalid_argument;
        }
        return map_err(m_ops.rmdir(m_ctx, cpath.c_str()));
    }

    [[nodiscard]] core::error unlink(std::string_view path) noexcept override
    {
        if (m_ops.unlink == nullptr)
        {
            return core::error::unsupported;
        }
        core::fixed_string<fs::k_max_path_len> cpath;
        if (cpath.assign(path) != core::error::ok)
        {
            return core::error::invalid_argument;
        }
        return map_err(m_ops.unlink(m_ctx, cpath.c_str()));
    }

    [[nodiscard]] core::error rename(std::string_view old_p,
                                     std::string_view new_p) noexcept override
    {
        if (m_ops.rename == nullptr)
        {
            return core::error::unsupported;
        }
        core::fixed_string<fs::k_max_path_len> c_old;
        core::fixed_string<fs::k_max_path_len> c_new;
        if (c_old.assign(old_p) != core::error::ok || c_new.assign(new_p) != core::error::ok)
        {
            return core::error::invalid_argument;
        }
        return map_err(m_ops.rename(m_ctx, c_old.c_str(), c_new.c_str()));
    }

    [[nodiscard]] core::result<fs::backend_handle> opendir(std::string_view path) noexcept override
    {
        if (m_ops.opendir == nullptr)
        {
            return core::error::unsupported;
        }
        core::fixed_string<fs::k_max_path_len> cpath;
        if (cpath.assign(path) != core::error::ok)
        {
            return core::error::invalid_argument;
        }
        uint32_t id = 0U;
        const int rc = m_ops.opendir(m_ctx, cpath.c_str(), &id);
        if (rc != 0)
        {
            return map_err(rc);
        }
        return fs::backend_handle{.id = id};
    }

    [[nodiscard]] core::result<bool> readdir(fs::backend_handle dir_h,
                                             fs::dir_entry& out) noexcept override
    {
        if (m_ops.readdir == nullptr)
        {
            return core::error::unsupported;
        }
        bool has_entry = false;
        const int rc = m_ops.readdir(m_ctx, dir_h.id, &out, &has_entry);
        if (rc != 0)
        {
            return map_err(rc);
        }
        return has_entry;
    }

    [[nodiscard]] core::error closedir(fs::backend_handle dir_h) noexcept override
    {
        if (m_ops.closedir == nullptr)
        {
            return core::error::unsupported;
        }
        return map_err(m_ops.closedir(m_ctx, dir_h.id));
    }

private:
    [[nodiscard]] core::error map_err(int rc) const noexcept
    {
        if (rc == 0)
        {
            return core::error::ok;
        }
        if (m_ops.map_error != nullptr)
        {
            return m_ops.map_error(rc);
        }
        return core::error::io_error;
    }

    external_fs_ops m_ops{};
    void* m_ctx{nullptr};
    bool m_mounted{false};
};

} // namespace atlas::adapters
