// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file filesystem.hpp
/// @brief Zero-allocation C++20 atlas::filesystem API source-compatible with a documented
/// std::filesystem subset.

#pragma once

#include "atlas/core/error.hpp"
#include "atlas/core/fixed_string.hpp"
#include "atlas/fs/backend.hpp"
#include "atlas/vfs/vfs.hpp"

#include <cstdint>
#include <string_view>

namespace atlas::filesystem
{

/// Lightweight allocation-free error code mirroring std::error_code's common interface.
class error_code
{
public:
    constexpr error_code() noexcept = default;
    constexpr explicit error_code(core::error e) noexcept
        : m_err(e)
    {
    }

    constexpr void clear() noexcept
    {
        m_err = core::error::ok;
    }
    constexpr void assign(core::error e) noexcept
    {
        m_err = e;
    }

    [[nodiscard]] constexpr int value() const noexcept
    {
        return static_cast<int>(m_err);
    }
    [[nodiscard]] constexpr core::error code() const noexcept
    {
        return m_err;
    }
    [[nodiscard]] constexpr std::string_view message() const noexcept
    {
        return core::to_string(m_err);
    }
    [[nodiscard]] constexpr explicit operator bool() const noexcept
    {
        return m_err != core::error::ok;
    }

    [[nodiscard]] constexpr bool operator==(const error_code&) const noexcept = default;

private:
    core::error m_err{core::error::ok};
};

/// Non-owning path view.
using path_view = std::string_view;

/// Bounded owning path (zero dynamic allocation) with std::filesystem::path-like operations.
class path
{
public:
    static constexpr std::size_t k_max_len = fs::k_max_path_len;

    constexpr path() noexcept = default;

    path(std::string_view sv) noexcept
    {
        m_overflow = (m_buf.assign(sv) != core::error::ok);
    }

    path(const char* cstr) noexcept
        : path(cstr != nullptr ? std::string_view(cstr) : std::string_view{})
    {
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return m_buf.empty();
    }
    [[nodiscard]] bool overflowed() const noexcept
    {
        return m_overflow;
    }
    [[nodiscard]] bool is_absolute() const noexcept
    {
        return !m_buf.empty() && m_buf[0] == '/';
    }

    [[nodiscard]] const char* c_str() const noexcept
    {
        return m_buf.c_str();
    }
    [[nodiscard]] std::string_view native() const noexcept
    {
        return m_buf.view();
    }
    [[nodiscard]] std::string_view string_view() const noexcept
    {
        return m_buf.view();
    }
    [[nodiscard]] operator std::string_view() const noexcept
    {
        return m_buf.view();
    }

    path& operator/=(std::string_view rhs) noexcept
    {
        if (rhs.empty())
        {
            return *this;
        }
        if (rhs[0] == '/')
        {
            m_overflow = (m_buf.assign(rhs) != core::error::ok);
            return *this;
        }
        if (!m_buf.empty() && m_buf[m_buf.size() - 1U] != '/')
        {
            if (m_buf.push_back('/') != core::error::ok)
            {
                m_overflow = true;
                return *this;
            }
        }
        if (m_buf.append(rhs) != core::error::ok)
        {
            m_overflow = true;
        }
        return *this;
    }

    [[nodiscard]] path operator/(std::string_view rhs) const noexcept
    {
        path copy = *this;
        copy /= rhs;
        return copy;
    }

    [[nodiscard]] path filename() const noexcept
    {
        const std::string_view v = m_buf.view();
        const std::size_t pos = v.find_last_of('/');
        return (pos == std::string_view::npos) ? path(v) : path(v.substr(pos + 1U));
    }

    [[nodiscard]] path parent_path() const noexcept
    {
        const std::string_view v = m_buf.view();
        const std::size_t pos = v.find_last_of('/');
        if (pos == std::string_view::npos)
        {
            return path{};
        }
        if (pos == 0U)
        {
            return path("/");
        }
        return path(v.substr(0U, pos));
    }

    [[nodiscard]] path extension() const noexcept
    {
        const path fn = filename();
        const std::string_view v = fn.string_view();
        const std::size_t dot = v.find_last_of('.');
        if (dot == std::string_view::npos || dot == 0U)
        {
            return path{};
        }
        return path(v.substr(dot));
    }

    [[nodiscard]] bool operator==(const path& rhs) const noexcept
    {
        return m_buf == rhs.m_buf;
    }

private:
    core::fixed_string<k_max_len> m_buf{};
    bool m_overflow{false};
};

using file_type = fs::file_type;
using file_status = fs::file_status;
using space_info = fs::space_info;

/// Caller-owned filesystem facade bound to a VFS instance (zero global state).
template <typename VfsType>
class context
{
public:
    explicit context(VfsType& vfs) noexcept
        : m_vfs(vfs)
    {
    }

    [[nodiscard]] file_status status(const path& p, error_code& ec) noexcept
    {
        if (p.overflowed())
        {
            ec.assign(core::error::path_too_long);
            return file_status{};
        }
        auto res = m_vfs.stat(p.string_view());
        if (!res.has_value())
        {
            ec.assign(res.err());
            return file_status{};
        }
        ec.clear();
        return res.value();
    }

    [[nodiscard]] bool exists(const path& p, error_code& ec) noexcept
    {
        const file_status st = status(p, ec);
        if (ec.code() == core::error::not_found)
        {
            ec.clear();
            return false;
        }
        return !ec && st.type != file_type::none;
    }

    [[nodiscard]] bool is_regular_file(const path& p, error_code& ec) noexcept
    {
        const file_status st = status(p, ec);
        return !ec && st.type == file_type::regular;
    }

    [[nodiscard]] bool is_directory(const path& p, error_code& ec) noexcept
    {
        const file_status st = status(p, ec);
        return !ec && st.type == file_type::directory;
    }

    [[nodiscard]] uint64_t file_size(const path& p, error_code& ec) noexcept
    {
        const file_status st = status(p, ec);
        if (ec)
        {
            return static_cast<uint64_t>(-1);
        }
        if (st.type != file_type::regular)
        {
            ec.assign(core::error::is_a_directory);
            return static_cast<uint64_t>(-1);
        }
        return st.size;
    }

    [[nodiscard]] space_info space(const path& p, error_code& ec) noexcept
    {
        auto res = m_vfs.statvfs(p.string_view());
        if (!res.has_value())
        {
            ec.assign(res.err());
            return space_info{};
        }
        ec.clear();
        return res.value();
    }

    [[nodiscard]] bool create_directory(const path& p, error_code& ec) noexcept
    {
        const core::error err = m_vfs.mkdir(p.string_view());
        if (err == core::error::already_exists)
        {
            ec.clear();
            return false;
        }
        ec.assign(err);
        return err == core::error::ok;
    }

    [[nodiscard]] bool remove(const path& p, error_code& ec) noexcept
    {
        const core::error err = m_vfs.unlink(p.string_view());
        if (err == core::error::not_found)
        {
            ec.clear();
            return false;
        }
        ec.assign(err);
        return err == core::error::ok;
    }

    void rename(const path& old_p, const path& new_p, error_code& ec) noexcept
    {
        ec.assign(m_vfs.rename(old_p.string_view(), new_p.string_view()));
    }

private:
    VfsType& m_vfs;
};

/// RAII allocation-free file handle wrapper for Strict and Hybrid applications.
template <typename VfsType>
class file
{
public:
    file() noexcept = default;
    file(VfsType& vfs, vfs::file_handle h) noexcept
        : m_vfs(&vfs)
        , m_h(h)
    {
    }

    file(const file&) = delete;
    file& operator=(const file&) = delete;

    file(file&& other) noexcept
        : m_vfs(other.m_vfs)
        , m_h(other.m_h)
    {
        other.m_vfs = nullptr;
        other.m_h = {};
    }

    file& operator=(file&& other) noexcept
    {
        if (this != &other)
        {
            (void)close();
            m_vfs = other.m_vfs;
            m_h = other.m_h;
            other.m_vfs = nullptr;
            other.m_h = {};
        }
        return *this;
    }

    ~file() noexcept
    {
        (void)close();
    }

    [[nodiscard]] static core::result<file>
    open(VfsType& vfs, const path& p, fs::open_flags flags,
         vfs::share_mode sharing = vfs::share_mode::read) noexcept
    {
        auto h = vfs.open(p.string_view(), flags, sharing);
        if (!h.has_value())
        {
            return h.err();
        }
        return file(vfs, h.value());
    }

    [[nodiscard]] bool is_open() const noexcept
    {
        return m_vfs != nullptr && m_h.valid();
    }

    [[nodiscard]] core::result<std::size_t> read(std::span<uint8_t> out) noexcept
    {
        return is_open() ? m_vfs->read(m_h, out)
                         : core::result<std::size_t>{core::error::invalid_argument};
    }

    [[nodiscard]] core::result<std::size_t> write(std::span<const uint8_t> data) noexcept
    {
        return is_open() ? m_vfs->write(m_h, data)
                         : core::result<std::size_t>{core::error::invalid_argument};
    }

    [[nodiscard]] core::result<uint64_t> seek(int64_t off, fs::seek_origin origin) noexcept
    {
        return is_open() ? m_vfs->seek(m_h, off, origin)
                         : core::result<uint64_t>{core::error::invalid_argument};
    }

    [[nodiscard]] core::result<uint64_t> tell() noexcept
    {
        return is_open() ? m_vfs->tell(m_h) : core::result<uint64_t>{core::error::invalid_argument};
    }

    [[nodiscard]] core::error truncate(uint64_t new_size) noexcept
    {
        return is_open() ? m_vfs->truncate(m_h, new_size) : core::error::invalid_argument;
    }

    [[nodiscard]] core::error sync() noexcept
    {
        return is_open() ? m_vfs->sync(m_h) : core::error::invalid_argument;
    }

    [[nodiscard]] core::error close() noexcept
    {
        if (!is_open())
        {
            return core::error::ok;
        }
        const core::error err = m_vfs->close(m_h);
        m_vfs = nullptr;
        m_h = {};
        return err;
    }

private:
    VfsType* m_vfs{nullptr};
    vfs::file_handle m_h{};
};

} // namespace atlas::filesystem
