// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/hfsplus_backend.hpp"

#include "atlas/core/fixed_string.hpp"

#include <cstring>

namespace atlas::hfsplus
{

namespace
{

[[nodiscard]] core::error to_cpath(std::string_view path,
                                   core::fixed_string<fs::k_max_path_len>& out) noexcept
{
    if (path.empty() || path[0] != '/')
    {
        return core::error::invalid_argument;
    }
    return out.assign(path);
}

} // namespace

hfsplus_backend::hfsplus_backend(block::block_device& dev,
                                 hfsplus_arena& arena,
                                 bool case_sensitive_hfsx) noexcept
    : m_dev(dev)
    , m_arena(arena)
    , m_case_sensitive(case_sensitive_hfsx)
{
    const std::int32_t rc = m_vol.bind(&m_dev, &m_arena);
    (void)rc;
}

hfsplus_backend::~hfsplus_backend() noexcept
{
    if (m_vol.is_mounted())
    {
        const std::int32_t rc = m_vol.unmount();
        (void)rc;
    }
}

core::error hfsplus_backend::map_hfs_error(std::int32_t rc) noexcept
{
    if (rc >= 0)
    {
        return core::error::ok;
    }
    switch (rc)
    {
        case k_fs_err_io: return core::error::io_error;
        case k_fs_err_no_card: return core::error::device_removed;
        case k_fs_err_not_mounted: return core::error::not_mounted;
        case k_fs_err_not_found: return core::error::not_found;
        case k_fs_err_no_space:
        case k_fs_err_disk_full: return core::error::no_space;
        case k_fs_err_invalid: return core::error::invalid_argument;
        case k_fs_err_corrupt: return core::error::corrupt_metadata;
        case k_fs_err_no_handle: return core::error::handle_exhausted;
        case k_fs_err_exists: return core::error::already_exists;
        case k_fs_err_not_empty: return core::error::directory_not_empty;
        case k_fs_err_is_dir: return core::error::is_a_directory;
        case k_fs_err_read_only: return core::error::read_only;
        case k_fs_err_busy: return core::error::busy;
        default: return core::error::internal_error;
    }
}

fs::backend_capabilities hfsplus_backend::capabilities() const noexcept
{
    return fs::backend_capabilities{
        .fs_name = m_case_sensitive ? "hfsx" : "hfsplus",
        .concurrency = fs::concurrency_mode::volume_serialized,
        .durability = fs::durability_model::power_loss_atomic,
        .max_file_size = 0xFFFFFFFFULL,
        .max_name_len = 255U,
        .supports_rename = true,
        .supports_truncate = true,
        .supports_case_sensitive = m_case_sensitive,
        .supports_stable_file_id = true,
    };
}

core::error hfsplus_backend::mount(bool read_only) noexcept
{
    if (m_vol.is_mounted())
    {
        return core::error::already_mounted;
    }
    const std::int32_t brc = m_vol.bind(&m_dev, &m_arena);
    if (brc != k_fs_ok)
    {
        return map_hfs_error(brc);
    }
    const std::int32_t rc = m_vol.mount();
    if (rc != k_fs_ok)
    {
        return map_hfs_error(rc);
    }
    m_read_only = read_only || m_dev.info().read_only;
    return core::error::ok;
}

core::error hfsplus_backend::unmount() noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    const std::int32_t rc = m_vol.unmount();
    const core::error serr = m_dev.sync();
    return (rc != k_fs_ok) ? map_hfs_error(rc) : serr;
}

bool hfsplus_backend::is_mounted() const noexcept
{
    return m_vol.is_mounted();
}

core::error hfsplus_backend::format(partition::destructive_authorization auth) noexcept
{
    if (!auth.confirmed)
    {
        return core::error::authorization_required;
    }
    if (m_vol.is_mounted())
    {
        return core::error::busy;
    }
    const std::int32_t brc = m_vol.bind(&m_dev, &m_arena);
    if (brc != k_fs_ok)
    {
        return map_hfs_error(brc);
    }
    const std::int32_t rc = m_vol.format(m_case_sensitive);
    if (rc != k_fs_ok)
    {
        return map_hfs_error(rc);
    }
    return m_dev.sync();
}

core::result<fs::space_info> hfsplus_backend::statvfs() noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    std::uint32_t free_bytes = 0U;
    const std::int32_t rc = m_vol.free_space(free_bytes);
    if (rc != k_fs_ok)
    {
        return map_hfs_error(rc);
    }
    const std::uint64_t cap = m_dev.info().capacity_bytes();
    return fs::space_info{
        .capacity_bytes = cap,
        .free_bytes = free_bytes,
        .available_bytes = free_bytes,
        .block_size = k_default_block_size,
    };
}

core::result<fs::file_status> hfsplus_backend::stat(std::string_view path) noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    core::fixed_string<fs::k_max_path_len> cpath;
    const core::error perr = to_cpath(path, cpath);
    if (perr != core::error::ok)
    {
        return perr;
    }
    file_stat st{};
    const std::int32_t rc = m_vol.stat(cpath.c_str(), st);
    if (rc != k_fs_ok)
    {
        return map_hfs_error(rc);
    }
    const bool is_dir = (st.attributes & k_attr_directory) != 0U;
    return fs::file_status{
        .type = is_dir ? fs::file_type::directory : fs::file_type::regular,
        .size = st.size,
        .mtime_unix_s = 0U,
        .permissions = is_dir ? 0755U : 0644U,
        .file_id = static_cast<uint64_t>(st.cnid),
    };
}

core::result<fs::backend_handle> hfsplus_backend::open(std::string_view path,
                                                       fs::open_flags flags) noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    const bool want_write = fs::has_flag(flags, fs::open_flags::write) ||
                            fs::has_flag(flags, fs::open_flags::create) ||
                            fs::has_flag(flags, fs::open_flags::truncate) ||
                            fs::has_flag(flags, fs::open_flags::append);
    if (m_read_only && want_write)
    {
        return core::error::read_only;
    }
    core::fixed_string<fs::k_max_path_len> cpath;
    const core::error perr = to_cpath(path, cpath);
    if (perr != core::error::ok)
    {
        return perr;
    }

    if (fs::has_flag(flags, fs::open_flags::create) &&
        fs::has_flag(flags, fs::open_flags::exclusive))
    {
        file_stat existing{};
        if (m_vol.stat(cpath.c_str(), existing) == k_fs_ok)
        {
            return core::error::already_exists;
        }
    }

    std::uint32_t hfs_flags = 0U;
    if (fs::has_flag(flags, fs::open_flags::read))
    {
        hfs_flags |= k_fs_read;
    }
    if (fs::has_flag(flags, fs::open_flags::write))
    {
        hfs_flags |= k_fs_write;
    }
    if (fs::has_flag(flags, fs::open_flags::create))
    {
        hfs_flags |= k_fs_create;
    }
    if (fs::has_flag(flags, fs::open_flags::append))
    {
        hfs_flags |= k_fs_append;
    }
    if (fs::has_flag(flags, fs::open_flags::truncate))
    {
        hfs_flags |= k_fs_trunc;
    }
    if (hfs_flags == 0U)
    {
        hfs_flags = k_fs_read;
    }

    const std::int32_t fd = m_vol.open(cpath.c_str(), hfs_flags);
    if (fd < 0)
    {
        return map_hfs_error(fd);
    }
    return fs::backend_handle{.id = static_cast<uint32_t>(fd)};
}

core::error hfsplus_backend::close(fs::backend_handle h) noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    return map_hfs_error(m_vol.close(static_cast<std::int32_t>(h.id)));
}

core::result<std::size_t> hfsplus_backend::read(fs::backend_handle h,
                                                std::span<uint8_t> out) noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    const std::int32_t rc =
        m_vol.read(static_cast<std::int32_t>(h.id), out.data(), static_cast<std::uint32_t>(out.size()));
    if (rc < 0)
    {
        return map_hfs_error(rc);
    }
    return static_cast<std::size_t>(rc);
}

core::result<std::size_t> hfsplus_backend::write(fs::backend_handle h,
                                                 std::span<const uint8_t> data) noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    const std::int32_t rc = m_vol.write(static_cast<std::int32_t>(h.id), data.data(),
                                        static_cast<std::uint32_t>(data.size()));
    if (rc < 0)
    {
        return map_hfs_error(rc);
    }
    return static_cast<std::size_t>(rc);
}

core::result<uint64_t> hfsplus_backend::seek(fs::backend_handle h,
                                             int64_t offset,
                                             fs::seek_origin origin) noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    std::uint32_t whence = k_seek_set;
    if (origin == fs::seek_origin::cur)
    {
        whence = k_seek_cur;
    }
    else if (origin == fs::seek_origin::end)
    {
        whence = k_seek_end;
    }
    const std::int32_t rc =
        m_vol.seek(static_cast<std::int32_t>(h.id), static_cast<std::int32_t>(offset), whence);
    if (rc < 0)
    {
        return map_hfs_error(rc);
    }
    return static_cast<uint64_t>(rc);
}

core::result<uint64_t> hfsplus_backend::tell(fs::backend_handle h) noexcept
{
    return seek(h, 0, fs::seek_origin::cur);
}

core::error hfsplus_backend::truncate(fs::backend_handle h, uint64_t new_size) noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (!h.valid())
    {
        return core::error::invalid_argument;
    }
    return map_hfs_error(m_vol.truncate(static_cast<std::int32_t>(h.id), new_size));
}

core::error hfsplus_backend::sync_file(fs::backend_handle /*h*/) noexcept
{
    return sync_volume();
}

core::error hfsplus_backend::sync_volume() noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    return m_dev.sync();
}

core::error hfsplus_backend::mkdir(std::string_view path) noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    core::fixed_string<fs::k_max_path_len> cpath;
    const core::error perr = to_cpath(path, cpath);
    if (perr != core::error::ok)
    {
        return perr;
    }
    return map_hfs_error(m_vol.mkdir(cpath.c_str()));
}

core::error hfsplus_backend::rmdir(std::string_view path) noexcept
{
    return unlink(path);
}

core::error hfsplus_backend::unlink(std::string_view path) noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    core::fixed_string<fs::k_max_path_len> cpath;
    const core::error perr = to_cpath(path, cpath);
    if (perr != core::error::ok)
    {
        return perr;
    }
    return map_hfs_error(m_vol.remove(cpath.c_str()));
}

core::error hfsplus_backend::rename(std::string_view old_path, std::string_view new_path) noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    core::fixed_string<fs::k_max_path_len> cold;
    core::fixed_string<fs::k_max_path_len> cnew;
    if (to_cpath(old_path, cold) != core::error::ok || to_cpath(new_path, cnew) != core::error::ok)
    {
        return core::error::invalid_argument;
    }
    return map_hfs_error(m_vol.rename(cold.c_str(), cnew.c_str()));
}

core::result<fs::backend_handle> hfsplus_backend::opendir(std::string_view path) noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    core::fixed_string<fs::k_max_path_len> cpath;
    const core::error perr = to_cpath(path, cpath);
    if (perr != core::error::ok)
    {
        return perr;
    }
    const std::int32_t dh = m_vol.opendir(cpath.c_str());
    if (dh < 0)
    {
        return map_hfs_error(dh);
    }
    return fs::backend_handle{.id = static_cast<uint32_t>(dh)};
}

core::result<bool> hfsplus_backend::readdir(fs::backend_handle dir_h, fs::dir_entry& out) noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    dir_ent ent{};
    const std::int32_t rc = m_vol.readdir(static_cast<std::int32_t>(dir_h.id), ent);
    if (rc < 0)
    {
        return map_hfs_error(rc);
    }
    if (rc == 0)
    {
        return false;
    }
    const core::error nerr = out.name.assign(std::string_view(ent.name));
    if (nerr != core::error::ok)
    {
        return nerr;
    }
    out.type = ((ent.attributes & k_attr_directory) != 0U) ? fs::file_type::directory
                                                           : fs::file_type::regular;
    out.size = ent.size;
    return true;
}

core::error hfsplus_backend::closedir(fs::backend_handle dir_h) noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    return map_hfs_error(m_vol.closedir(static_cast<std::int32_t>(dir_h.id)));
}

core::result<uint64_t> hfsplus_backend::file_id(fs::backend_handle h) noexcept
{
    if (!m_vol.is_mounted())
    {
        return core::error::not_mounted;
    }
    const std::uint32_t cnid = m_vol.handle_cnid(static_cast<std::int32_t>(h.id));
    if (cnid == 0U)
    {
        return core::error::invalid_argument;
    }
    return static_cast<uint64_t>(cnid);
}

} // namespace atlas::hfsplus
