// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/littlefs/littlefs_volume.hpp"

#include "atlas/core/fixed_string.hpp"

#include <cstring>

namespace atlas::littlefs
{

namespace
{

[[nodiscard]] core::error copy_path(std::string_view path,
                                    core::fixed_string<fs::k_max_path_len>& out) noexcept
{
    if (path.empty())
    {
        return core::error::invalid_argument;
    }
    return out.assign(path);
}

} // namespace

littlefs_volume::littlefs_volume(block::block_device& dev, volume_config cfg) noexcept
    : m_block_dev(&dev)
    , m_user_cfg(cfg)
{
}

littlefs_volume::littlefs_volume(block::raw_flash_device& flash, volume_config cfg) noexcept
    : m_flash_dev(&flash)
    , m_user_cfg(cfg)
{
}

littlefs_volume::~littlefs_volume() noexcept
{
    if (m_mounted)
    {
        const core::error err = unmount();
        (void)err;
    }
}

fs::backend_capabilities littlefs_volume::capabilities() const noexcept
{
    return fs::backend_capabilities{
        .fs_name = "littlefs",
        .concurrency = fs::concurrency_mode::volume_serialized,
        .durability = fs::durability_model::power_loss_atomic,
        .max_file_size = 0x7FFFFFFFULL,
        .max_name_len = LFS_NAME_MAX,
        .supports_rename = true,
        .supports_truncate = true,
        .supports_case_sensitive = true,
    };
}

core::error littlefs_volume::map_lfs_error(int err) noexcept
{
    if (err >= 0)
    {
        return core::error::ok;
    }
    switch (err)
    {
        case LFS_ERR_IO: return core::error::io_error;
        case LFS_ERR_CORRUPT: return core::error::corrupt_metadata;
        case LFS_ERR_NOENT: return core::error::not_found;
        case LFS_ERR_EXIST: return core::error::already_exists;
        case LFS_ERR_NOTDIR: return core::error::not_a_directory;
        case LFS_ERR_ISDIR: return core::error::is_a_directory;
        case LFS_ERR_NOTEMPTY: return core::error::directory_not_empty;
        case LFS_ERR_BADF: return core::error::invalid_argument;
        case LFS_ERR_FBIG: return core::error::no_space;
        case LFS_ERR_INVAL: return core::error::invalid_argument;
        case LFS_ERR_NOSPC: return core::error::no_space;
        case LFS_ERR_NOMEM: return core::error::pool_exhausted;
        case LFS_ERR_NOATTR: return core::error::not_found;
        case LFS_ERR_NAMETOOLONG: return core::error::name_too_long;
        default: return core::error::internal_error;
    }
}

int littlefs_volume::bd_read(const lfs_config* c,
                             lfs_block_t block,
                             lfs_off_t off,
                             void* buffer,
                             lfs_size_t size) noexcept
{
    auto* self = static_cast<littlefs_volume*>(c->context);
    if (self->m_flash_dev != nullptr)
    {
        const core::error err = self->m_flash_dev->read(
            block, off, std::span<uint8_t>(static_cast<uint8_t*>(buffer), size));
        return (err == core::error::ok) ? LFS_ERR_OK : LFS_ERR_IO;
    }
    if (self->m_block_dev != nullptr)
    {
        const uint32_t sec_sz = self->m_block_dev->info().sector_size;
        if (sec_sz == 0U || (c->block_size % sec_sz) != 0U)
        {
            return LFS_ERR_INVAL;
        }
        const uint32_t spb = c->block_size / sec_sz;
        const uint64_t start_lba =
            static_cast<uint64_t>(block) * static_cast<uint64_t>(spb) + (off / sec_sz);
        if ((off % sec_sz) == 0U && (size % sec_sz) == 0U)
        {
            const core::error err = self->m_block_dev->read_sectors(
                start_lba, size / sec_sz, std::span<uint8_t>(static_cast<uint8_t*>(buffer), size));
            return (err == core::error::ok) ? LFS_ERR_OK : LFS_ERR_IO;
        }
        // Sub-sector read fallback
        auto* dst = static_cast<uint8_t*>(buffer);
        uint32_t rem = size;
        uint32_t cur_off = off;
        while (rem > 0U)
        {
            const uint64_t lba =
                static_cast<uint64_t>(block) * static_cast<uint64_t>(spb) + (cur_off / sec_sz);
            const uint32_t in_sec = cur_off % sec_sz;
            const uint32_t chunk = ((sec_sz - in_sec) < rem) ? (sec_sz - in_sec) : rem;
            const core::error err = self->m_block_dev->read_sectors(
                lba, 1U, std::span<uint8_t>(self->m_sector_scratch.data(), sec_sz));
            if (err != core::error::ok)
            {
                return LFS_ERR_IO;
            }
            std::memcpy(dst, self->m_sector_scratch.data() + in_sec, chunk);
            dst += chunk;
            cur_off += chunk;
            rem -= chunk;
        }
        return LFS_ERR_OK;
    }
    return LFS_ERR_IO;
}

int littlefs_volume::bd_prog(const lfs_config* c,
                             lfs_block_t block,
                             lfs_off_t off,
                             const void* buffer,
                             lfs_size_t size) noexcept
{
    auto* self = static_cast<littlefs_volume*>(c->context);
    if (self->m_flash_dev != nullptr)
    {
        const core::error err = self->m_flash_dev->program(
            block, off, std::span<const uint8_t>(static_cast<const uint8_t*>(buffer), size));
        return (err == core::error::ok) ? LFS_ERR_OK : LFS_ERR_IO;
    }
    if (self->m_block_dev != nullptr)
    {
        const uint32_t sec_sz = self->m_block_dev->info().sector_size;
        if (sec_sz == 0U || (c->block_size % sec_sz) != 0U)
        {
            return LFS_ERR_INVAL;
        }
        const uint32_t spb = c->block_size / sec_sz;
        const uint64_t start_lba =
            static_cast<uint64_t>(block) * static_cast<uint64_t>(spb) + (off / sec_sz);
        if ((off % sec_sz) == 0U && (size % sec_sz) == 0U)
        {
            const core::error err = self->m_block_dev->write_sectors(
                start_lba, size / sec_sz,
                std::span<const uint8_t>(static_cast<const uint8_t*>(buffer), size));
            return (err == core::error::ok) ? LFS_ERR_OK : LFS_ERR_IO;
        }
        return LFS_ERR_INVAL;
    }
    return LFS_ERR_IO;
}

int littlefs_volume::bd_erase(const lfs_config* c, lfs_block_t block) noexcept
{
    auto* self = static_cast<littlefs_volume*>(c->context);
    if (self->m_flash_dev != nullptr)
    {
        const core::error err = self->m_flash_dev->erase(block);
        return (err == core::error::ok) ? LFS_ERR_OK : LFS_ERR_IO;
    }
    if (self->m_block_dev != nullptr)
    {
        const uint32_t sec_sz = self->m_block_dev->info().sector_size;
        if (sec_sz == 0U || sec_sz > self->m_sector_scratch.size() || (c->block_size % sec_sz) != 0U)
        {
            return LFS_ERR_INVAL;
        }
        std::memset(self->m_sector_scratch.data(), 0xFF, sec_sz);
        const uint32_t spb = c->block_size / sec_sz;
        const uint64_t start_lba = static_cast<uint64_t>(block) * static_cast<uint64_t>(spb);
        for (uint32_t i = 0; i < spb; ++i)
        {
            const core::error err = self->m_block_dev->write_sectors(
                start_lba + i, 1U, std::span<const uint8_t>(self->m_sector_scratch.data(), sec_sz));
            if (err != core::error::ok)
            {
                return LFS_ERR_IO;
            }
        }
        return LFS_ERR_OK;
    }
    return LFS_ERR_IO;
}

int littlefs_volume::bd_sync(const lfs_config* c) noexcept
{
    auto* self = static_cast<littlefs_volume*>(c->context);
    if (self->m_flash_dev != nullptr)
    {
        return (self->m_flash_dev->sync() == core::error::ok) ? LFS_ERR_OK : LFS_ERR_IO;
    }
    if (self->m_block_dev != nullptr)
    {
        return (self->m_block_dev->sync() == core::error::ok) ? LFS_ERR_OK : LFS_ERR_IO;
    }
    return LFS_ERR_IO;
}

core::error littlefs_volume::configure_lfs() noexcept
{
    std::memset(&m_lfs_cfg, 0, sizeof(m_lfs_cfg));
    m_lfs_cfg.context = this;
    m_lfs_cfg.read = &littlefs_volume::bd_read;
    m_lfs_cfg.prog = &littlefs_volume::bd_prog;
    m_lfs_cfg.erase = &littlefs_volume::bd_erase;
    m_lfs_cfg.sync = &littlefs_volume::bd_sync;

    if (m_flash_dev != nullptr)
    {
        const block::raw_flash_geometry geo = m_flash_dev->geometry();
        if (geo.erase_block_count < 2U || geo.erase_block_size < 128U)
        {
            return core::error::invalid_argument;
        }
        m_lfs_cfg.read_size = geo.read_size;
        m_lfs_cfg.prog_size = geo.prog_size;
        m_lfs_cfg.block_size = geo.erase_block_size;
        m_lfs_cfg.block_count = static_cast<lfs_size_t>(geo.erase_block_count);
        const uint32_t cache_sz =
            (m_user_cfg.cache_size <= k_max_cache_size && m_user_cfg.cache_size <= geo.erase_block_size)
                ? m_user_cfg.cache_size
                : geo.prog_size;
        m_lfs_cfg.cache_size = cache_sz;
        m_lfs_cfg.block_cycles = m_user_cfg.block_cycles;
    }
    else if (m_block_dev != nullptr)
    {
        const block::block_device_info bi = m_block_dev->info();
        const uint32_t blk_sz = (m_user_cfg.block_size >= bi.sector_size) ? m_user_cfg.block_size
                                                                          : bi.sector_size;
        if (bi.sector_size == 0U || (blk_sz % bi.sector_size) != 0U)
        {
            return core::error::invalid_argument;
        }
        const uint64_t blk_cnt = (bi.sector_count * bi.sector_size) / blk_sz;
        if (blk_cnt < 2U || blk_cnt > 0xFFFFFFFFULL)
        {
            return core::error::invalid_argument;
        }
        m_lfs_cfg.read_size = bi.sector_size;
        m_lfs_cfg.prog_size = bi.sector_size;
        m_lfs_cfg.block_size = blk_sz;
        m_lfs_cfg.block_count = static_cast<lfs_size_t>(blk_cnt);
        m_lfs_cfg.cache_size = (bi.sector_size <= k_max_cache_size) ? bi.sector_size : k_max_cache_size;
        m_lfs_cfg.block_cycles = -1;
    }
    else
    {
        return core::error::invalid_argument;
    }

    m_lfs_cfg.lookahead_size =
        (m_user_cfg.lookahead_size <= k_max_lookahead_size) ? m_user_cfg.lookahead_size
                                                            : k_max_lookahead_size;
    m_lfs_cfg.read_buffer = m_read_buf.data();
    m_lfs_cfg.prog_buffer = m_prog_buf.data();
    m_lfs_cfg.lookahead_buffer = m_lookahead_buf.data();
    return core::error::ok;
}

core::error littlefs_volume::mount(bool read_only) noexcept
{
    if (m_mounted)
    {
        return core::error::already_mounted;
    }
    const core::error cfg_err = configure_lfs();
    if (cfg_err != core::error::ok)
    {
        return cfg_err;
    }
    const int rc = lfs_mount(&m_lfs, &m_lfs_cfg);
    if (rc < 0)
    {
        return map_lfs_error(rc);
    }
    m_mounted = true;
    m_read_only = read_only;
    return core::error::ok;
}

core::error littlefs_volume::unmount() noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    for (file_slot& slot : m_files)
    {
        if (slot.active)
        {
            (void)lfs_file_close(&m_lfs, &slot.file);
            slot.active = false;
        }
    }
    for (dir_slot& slot : m_dirs)
    {
        if (slot.active)
        {
            (void)lfs_dir_close(&m_lfs, &slot.dir);
            slot.active = false;
        }
    }
    const int rc = lfs_unmount(&m_lfs);
    m_mounted = false;
    m_read_only = false;
    return map_lfs_error(rc);
}

bool littlefs_volume::is_mounted() const noexcept
{
    return m_mounted;
}

core::error littlefs_volume::format(partition::destructive_authorization auth) noexcept
{
    if (!auth.confirmed)
    {
        return core::error::authorization_required;
    }
    if (m_mounted)
    {
        return core::error::busy;
    }
    const core::error cfg_err = configure_lfs();
    if (cfg_err != core::error::ok)
    {
        return cfg_err;
    }
    return map_lfs_error(lfs_format(&m_lfs, &m_lfs_cfg));
}

core::result<fs::space_info> littlefs_volume::statvfs() noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    const lfs_ssize_t used_blocks = lfs_fs_size(&m_lfs);
    if (used_blocks < 0)
    {
        return map_lfs_error(static_cast<int>(used_blocks));
    }
    const uint64_t cap =
        static_cast<uint64_t>(m_lfs_cfg.block_count) * static_cast<uint64_t>(m_lfs_cfg.block_size);
    const uint64_t used =
        static_cast<uint64_t>(used_blocks) * static_cast<uint64_t>(m_lfs_cfg.block_size);
    const uint64_t free_b = (cap > used) ? (cap - used) : 0U;
    return fs::space_info{
        .capacity_bytes = cap,
        .free_bytes = free_b,
        .available_bytes = free_b,
        .block_size = m_lfs_cfg.block_size,
    };
}

core::result<fs::file_status> littlefs_volume::stat(std::string_view path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    core::fixed_string<fs::k_max_path_len> cpath;
    const core::error perr = copy_path(path, cpath);
    if (perr != core::error::ok)
    {
        return perr;
    }
    lfs_info info{};
    const int rc = lfs_stat(&m_lfs, cpath.c_str(), &info);
    if (rc < 0)
    {
        return map_lfs_error(rc);
    }
    return fs::file_status{
        .type = (info.type == LFS_TYPE_DIR) ? fs::file_type::directory : fs::file_type::regular,
        .size = info.size,
        .mtime_unix_s = 0U,
        .permissions = (info.type == LFS_TYPE_DIR) ? 0755U : 0644U,
    };
}

core::result<fs::backend_handle> littlefs_volume::open(std::string_view path,
                                                       fs::open_flags flags) noexcept
{
    if (!m_mounted)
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

    uint32_t slot_idx = UINT32_MAX;
    for (uint32_t i = 0; i < k_max_open_files; ++i)
    {
        if (!m_files[i].active)
        {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx == UINT32_MAX)
    {
        return core::error::handle_exhausted;
    }

    core::fixed_string<fs::k_max_path_len> cpath;
    const core::error perr = copy_path(path, cpath);
    if (perr != core::error::ok)
    {
        return perr;
    }

    int lfs_flags = 0;
    if (fs::has_flag(flags, fs::open_flags::read) && fs::has_flag(flags, fs::open_flags::write))
    {
        lfs_flags |= LFS_O_RDWR;
    }
    else if (fs::has_flag(flags, fs::open_flags::write))
    {
        lfs_flags |= LFS_O_WRONLY;
    }
    else
    {
        lfs_flags |= LFS_O_RDONLY;
    }
    if (fs::has_flag(flags, fs::open_flags::create))
    {
        lfs_flags |= LFS_O_CREAT;
    }
    if (fs::has_flag(flags, fs::open_flags::exclusive))
    {
        lfs_flags |= LFS_O_EXCL;
    }
    if (fs::has_flag(flags, fs::open_flags::truncate))
    {
        lfs_flags |= LFS_O_TRUNC;
    }
    if (fs::has_flag(flags, fs::open_flags::append))
    {
        lfs_flags |= LFS_O_APPEND;
    }

    file_slot& slot = m_files[slot_idx];
    std::memset(&slot.file, 0, sizeof(slot.file));
    std::memset(&slot.cfg, 0, sizeof(slot.cfg));
    slot.cfg.buffer = slot.cache.data();

    const int rc = lfs_file_opencfg(&m_lfs, &slot.file, cpath.c_str(), lfs_flags, &slot.cfg);
    if (rc < 0)
    {
        return map_lfs_error(rc);
    }
    slot.active = true;
    slot.writable = want_write;
    return fs::backend_handle{.id = slot_idx};
}

core::error littlefs_volume::close(fs::backend_handle h) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (h.id >= k_max_open_files || !m_files[h.id].active)
    {
        return core::error::invalid_argument;
    }
    const int rc = lfs_file_close(&m_lfs, &m_files[h.id].file);
    m_files[h.id].active = false;
    return map_lfs_error(rc);
}

core::result<std::size_t> littlefs_volume::read(fs::backend_handle h,
                                                std::span<uint8_t> out) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (h.id >= k_max_open_files || !m_files[h.id].active)
    {
        return core::error::invalid_argument;
    }
    const lfs_ssize_t rc =
        lfs_file_read(&m_lfs, &m_files[h.id].file, out.data(), static_cast<lfs_size_t>(out.size()));
    if (rc < 0)
    {
        return map_lfs_error(static_cast<int>(rc));
    }
    return static_cast<std::size_t>(rc);
}

core::result<std::size_t> littlefs_volume::write(fs::backend_handle h,
                                                 std::span<const uint8_t> data) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (h.id >= k_max_open_files || !m_files[h.id].active)
    {
        return core::error::invalid_argument;
    }
    if (m_read_only || !m_files[h.id].writable)
    {
        return core::error::read_only;
    }
    const lfs_ssize_t rc = lfs_file_write(&m_lfs, &m_files[h.id].file, data.data(),
                                          static_cast<lfs_size_t>(data.size()));
    if (rc < 0)
    {
        return map_lfs_error(static_cast<int>(rc));
    }
    return static_cast<std::size_t>(rc);
}

core::result<uint64_t> littlefs_volume::seek(fs::backend_handle h,
                                             int64_t offset,
                                             fs::seek_origin origin) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (h.id >= k_max_open_files || !m_files[h.id].active)
    {
        return core::error::invalid_argument;
    }
    int whence = LFS_SEEK_SET;
    if (origin == fs::seek_origin::cur)
    {
        whence = LFS_SEEK_CUR;
    }
    else if (origin == fs::seek_origin::end)
    {
        whence = LFS_SEEK_END;
    }
    const lfs_soff_t rc =
        lfs_file_seek(&m_lfs, &m_files[h.id].file, static_cast<lfs_soff_t>(offset), whence);
    if (rc < 0)
    {
        return map_lfs_error(static_cast<int>(rc));
    }
    return static_cast<uint64_t>(rc);
}

core::result<uint64_t> littlefs_volume::tell(fs::backend_handle h) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (h.id >= k_max_open_files || !m_files[h.id].active)
    {
        return core::error::invalid_argument;
    }
    const lfs_soff_t rc = lfs_file_tell(&m_lfs, &m_files[h.id].file);
    if (rc < 0)
    {
        return map_lfs_error(static_cast<int>(rc));
    }
    return static_cast<uint64_t>(rc);
}

core::error littlefs_volume::truncate(fs::backend_handle h, uint64_t new_size) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (h.id >= k_max_open_files || !m_files[h.id].active)
    {
        return core::error::invalid_argument;
    }
    if (m_read_only || !m_files[h.id].writable)
    {
        return core::error::read_only;
    }
    return map_lfs_error(
        lfs_file_truncate(&m_lfs, &m_files[h.id].file, static_cast<lfs_off_t>(new_size)));
}

core::error littlefs_volume::sync_file(fs::backend_handle h) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (h.id >= k_max_open_files || !m_files[h.id].active)
    {
        return core::error::invalid_argument;
    }
    return map_lfs_error(lfs_file_sync(&m_lfs, &m_files[h.id].file));
}

core::error littlefs_volume::sync_volume() noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    for (file_slot& slot : m_files)
    {
        if (slot.active && slot.writable)
        {
            const int rc = lfs_file_sync(&m_lfs, &slot.file);
            if (rc < 0)
            {
                return map_lfs_error(rc);
            }
        }
    }
    if (m_flash_dev != nullptr)
    {
        return m_flash_dev->sync();
    }
    return (m_block_dev != nullptr) ? m_block_dev->sync() : core::error::ok;
}

core::error littlefs_volume::mkdir(std::string_view path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    core::fixed_string<fs::k_max_path_len> cpath;
    const core::error perr = copy_path(path, cpath);
    if (perr != core::error::ok)
    {
        return perr;
    }
    return map_lfs_error(lfs_mkdir(&m_lfs, cpath.c_str()));
}

core::error littlefs_volume::rmdir(std::string_view path) noexcept
{
    return unlink(path);
}

core::error littlefs_volume::unlink(std::string_view path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    core::fixed_string<fs::k_max_path_len> cpath;
    const core::error perr = copy_path(path, cpath);
    if (perr != core::error::ok)
    {
        return perr;
    }
    return map_lfs_error(lfs_remove(&m_lfs, cpath.c_str()));
}

core::error littlefs_volume::rename(std::string_view old_path, std::string_view new_path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    core::fixed_string<fs::k_max_path_len> cold;
    core::fixed_string<fs::k_max_path_len> cnew;
    if (copy_path(old_path, cold) != core::error::ok ||
        copy_path(new_path, cnew) != core::error::ok)
    {
        return core::error::invalid_argument;
    }
    return map_lfs_error(lfs_rename(&m_lfs, cold.c_str(), cnew.c_str()));
}

core::result<fs::backend_handle> littlefs_volume::opendir(std::string_view path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    uint32_t slot_idx = UINT32_MAX;
    for (uint32_t i = 0; i < k_max_open_dirs; ++i)
    {
        if (!m_dirs[i].active)
        {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx == UINT32_MAX)
    {
        return core::error::handle_exhausted;
    }
    core::fixed_string<fs::k_max_path_len> cpath;
    const core::error perr = copy_path(path, cpath);
    if (perr != core::error::ok)
    {
        return perr;
    }
    const int rc = lfs_dir_open(&m_lfs, &m_dirs[slot_idx].dir, cpath.c_str());
    if (rc < 0)
    {
        return map_lfs_error(rc);
    }
    m_dirs[slot_idx].active = true;
    return fs::backend_handle{.id = slot_idx};
}

core::result<bool> littlefs_volume::readdir(fs::backend_handle dir_h, fs::dir_entry& out) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (dir_h.id >= k_max_open_dirs || !m_dirs[dir_h.id].active)
    {
        return core::error::invalid_argument;
    }
    lfs_info info{};
    while (true)
    {
        const int rc = lfs_dir_read(&m_lfs, &m_dirs[dir_h.id].dir, &info);
        if (rc < 0)
        {
            return map_lfs_error(rc);
        }
        if (rc == 0)
        {
            return false;
        }
        const std::string_view name(info.name);
        if (name == "." || name == "..")
        {
            continue;
        }
        const core::error nerr = out.name.assign(name);
        if (nerr != core::error::ok)
        {
            return nerr;
        }
        out.type = (info.type == LFS_TYPE_DIR) ? fs::file_type::directory : fs::file_type::regular;
        out.size = info.size;
        return true;
    }
}

core::error littlefs_volume::closedir(fs::backend_handle dir_h) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (dir_h.id >= k_max_open_dirs || !m_dirs[dir_h.id].active)
    {
        return core::error::invalid_argument;
    }
    const int rc = lfs_dir_close(&m_lfs, &m_dirs[dir_h.id].dir);
    m_dirs[dir_h.id].active = false;
    return map_lfs_error(rc);
}

} // namespace atlas::littlefs
