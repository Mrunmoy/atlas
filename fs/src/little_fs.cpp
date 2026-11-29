// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/file_system.hpp"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#include "lfs.h"
#pragma GCC diagnostic pop

#include <cstring>

namespace elysium
{
namespace fs
{
namespace
{
constexpr std::uint32_t k_cache_size = k_sector_size;
constexpr std::uint32_t k_lookahead_size = 32;
constexpr std::uint32_t k_min_blocks = 16;

struct open_file
{
    bool in_use;
    std::uint32_t flags;
    lfs_file_t file;
    lfs_file_config cfg;
};

block_device* s_dev = nullptr;
bool s_mounted = false;
lfs_t s_lfs;
lfs_config s_cfg;
std::uint8_t s_read_cache[k_cache_size];
std::uint8_t s_prog_cache[k_cache_size];
std::uint8_t s_lookahead[k_lookahead_size];
std::uint8_t s_erase_fill[k_sector_size];
std::uint8_t s_file_caches[k_max_open_files][k_cache_size];
open_file s_files[k_max_open_files];

std::int32_t map_error(int err)
{
    if (err >= 0)
    {
        return static_cast<std::int32_t>(err);
    }

    switch (err)
    {
        case LFS_ERR_IO: return k_fs_err_io;
        case LFS_ERR_CORRUPT: return k_fs_err_corrupt;
        case LFS_ERR_NOENT: return k_fs_err_not_found;
        case LFS_ERR_EXIST: return k_fs_err_exists;
        case LFS_ERR_NOTDIR: return k_fs_err_not_found;
        case LFS_ERR_ISDIR: return k_fs_err_is_dir;
        case LFS_ERR_NOTEMPTY: return k_fs_err_not_empty;
        case LFS_ERR_BADF: return k_fs_err_no_handle;
        case LFS_ERR_FBIG: return k_fs_err_invalid;
        case LFS_ERR_INVAL: return k_fs_err_invalid;
        case LFS_ERR_NOSPC: return k_fs_err_disk_full;
        case LFS_ERR_NOMEM: return k_fs_err_no_handle;
        case LFS_ERR_NAMETOOLONG: return k_fs_err_invalid;
        default: return k_fs_err_io;
    }
}

// ── device ───────────────────────────────────────────────────
int lfs_read(const lfs_config* cfg, lfs_block_t block, lfs_off_t off, void* buffer, lfs_size_t size)
{
    block_device* dev = static_cast<block_device*>(cfg->context);
    if (dev == nullptr || off != 0 || size != k_sector_size)
    {
        return LFS_ERR_IO;
    }

    std::int32_t rc = dev->read(block, static_cast<std::uint8_t*>(buffer), 1);
    return (rc == 0) ? LFS_ERR_OK : LFS_ERR_IO;
}

int lfs_prog(const lfs_config* cfg, lfs_block_t block, lfs_off_t off, const void* buffer,
             lfs_size_t size)
{
    block_device* dev = static_cast<block_device*>(cfg->context);
    if (dev == nullptr || off != 0 || size != k_sector_size)
    {
        return LFS_ERR_IO;
    }

    std::int32_t rc = dev->write(block, static_cast<const std::uint8_t*>(buffer), 1);
    return (rc == 0) ? LFS_ERR_OK : LFS_ERR_IO;
}

int lfs_erase(const lfs_config* cfg, lfs_block_t block)
{
    block_device* dev = static_cast<block_device*>(cfg->context);
    if (dev == nullptr)
    {
        return LFS_ERR_IO;
    }

    std::memset(s_erase_fill, 0xFF, sizeof(s_erase_fill));
    std::int32_t rc = dev->write(block, s_erase_fill, 1);
    return (rc == 0) ? LFS_ERR_OK : LFS_ERR_IO;
}

int lfs_sync(const lfs_config* /* cfg */)
{
    return LFS_ERR_OK;
}

void reset_files()
{
    std::memset(s_files, 0, sizeof(s_files));
}

// ── volume ───────────────────────────────────────────────────
std::int32_t little_bind(block_device* dev)
{
    if (dev == nullptr || dev->read == nullptr || dev->write == nullptr ||
        dev->sector_count == nullptr)
    {
        return k_fs_err_invalid;
    }

    const std::uint32_t sectors = dev->sector_count();
    if (sectors < k_min_blocks)
    {
        return k_fs_err_invalid;
    }

    s_dev = dev;
    s_mounted = false;
    reset_files();
    std::memset(&s_lfs, 0, sizeof(s_lfs));
    std::memset(&s_cfg, 0, sizeof(s_cfg));

    s_cfg.context = dev;
    s_cfg.read = lfs_read;
    s_cfg.prog = lfs_prog;
    s_cfg.erase = lfs_erase;
    s_cfg.sync = lfs_sync;
    s_cfg.read_size = k_sector_size;
    s_cfg.prog_size = k_sector_size;
    s_cfg.block_size = k_sector_size;
    s_cfg.block_count = sectors;
    s_cfg.block_cycles = -1;
    s_cfg.cache_size = k_cache_size;
    s_cfg.lookahead_size = k_lookahead_size;
    s_cfg.read_buffer = s_read_cache;
    s_cfg.prog_buffer = s_prog_cache;
    s_cfg.lookahead_buffer = s_lookahead;
    s_cfg.name_max = k_max_path_len - 1;
    return k_fs_ok;
}

std::int32_t little_mount()
{
    if (s_dev == nullptr)
    {
        return k_fs_err_invalid;
    }
    if (s_mounted)
    {
        return k_fs_ok;
    }

    const int err = lfs_mount(&s_lfs, &s_cfg);
    if (err != LFS_ERR_OK)
    {
        return map_error(err);
    }

    s_mounted = true;
    return k_fs_ok;
}

std::int32_t little_unmount()
{
    if (!s_mounted)
    {
        return k_fs_err_not_mounted;
    }

    std::int32_t close_status = k_fs_ok;
    for (std::uint32_t i = 0; i < k_max_open_files; ++i)
    {
        if (s_files[i].in_use)
        {
            const int close_err = lfs_file_close(&s_lfs, &s_files[i].file);
            s_files[i].in_use = false;
            s_files[i].flags = 0;
            if (close_err != LFS_ERR_OK && close_status == k_fs_ok)
            {
                close_status = map_error(close_err);
            }
        }
    }

    const int err = lfs_unmount(&s_lfs);
    s_mounted = false;
    if (close_status != k_fs_ok)
    {
        return close_status;
    }
    return map_error(err);
}

int to_lfs_flags(std::uint32_t flags)
{
    int lfs_flags = 0;
    const bool want_read = (flags & k_fs_read) != 0;
    const bool want_write = (flags & k_fs_write) != 0;

    if (want_read && want_write)
    {
        lfs_flags = LFS_O_RDWR;
    }
    else if (want_write)
    {
        lfs_flags = LFS_O_WRONLY;
    }
    else
    {
        lfs_flags = LFS_O_RDONLY;
    }

    if ((flags & k_fs_create) != 0)
    {
        lfs_flags |= LFS_O_CREAT;
    }
    if ((flags & k_fs_trunc) != 0 && want_write)
    {
        lfs_flags |= LFS_O_TRUNC;
    }
    if ((flags & k_fs_append) != 0)
    {
        lfs_flags |= LFS_O_APPEND;
    }

    return lfs_flags;
}

// ── files ────────────────────────────────────────────────────
std::int32_t little_open(const char* path, std::uint32_t flags)
{
    if (!s_mounted)
    {
        return k_fs_err_not_mounted;
    }
    if (require_absolute_path(path) != k_fs_ok)
    {
        return k_fs_err_invalid;
    }
    if ((flags & (k_fs_read | k_fs_write)) == 0)
    {
        return k_fs_err_invalid;
    }

    std::int32_t slot = -1;
    for (std::uint32_t i = 0; i < k_max_open_files; ++i)
    {
        if (!s_files[i].in_use)
        {
            slot = static_cast<std::int32_t>(i);
            break;
        }
    }
    if (slot < 0)
    {
        return k_fs_err_no_handle;
    }

    open_file& entry = s_files[static_cast<std::uint32_t>(slot)];
    std::memset(&entry.file, 0, sizeof(entry.file));
    std::memset(&entry.cfg, 0, sizeof(entry.cfg));
    entry.cfg.buffer = s_file_caches[static_cast<std::uint32_t>(slot)];

    const int err = lfs_file_opencfg(&s_lfs, &entry.file, path, to_lfs_flags(flags), &entry.cfg);
    if (err != LFS_ERR_OK)
    {
        return map_error(err);
    }

    entry.in_use = true;
    entry.flags = flags;
    return slot;
}

std::int32_t little_close(std::int32_t handle)
{
    if (!s_mounted)
    {
        return k_fs_err_not_mounted;
    }
    if (handle < 0 || static_cast<std::uint32_t>(handle) >= k_max_open_files ||
        !s_files[static_cast<std::uint32_t>(handle)].in_use)
    {
        return k_fs_err_no_handle;
    }

    open_file& entry = s_files[static_cast<std::uint32_t>(handle)];
    const int err = lfs_file_close(&s_lfs, &entry.file);
    entry.in_use = false;
    entry.flags = 0;
    return map_error(err);
}

std::int32_t little_read(std::int32_t handle, std::uint8_t* buf, std::uint32_t count)
{
    if (!s_mounted)
    {
        return k_fs_err_not_mounted;
    }
    if (handle < 0 || static_cast<std::uint32_t>(handle) >= k_max_open_files ||
        !s_files[static_cast<std::uint32_t>(handle)].in_use)
    {
        return k_fs_err_no_handle;
    }
    if ((s_files[static_cast<std::uint32_t>(handle)].flags & k_fs_read) == 0)
    {
        return k_fs_err_invalid;
    }
    if (count > 0 && buf == nullptr)
    {
        return k_fs_err_invalid;
    }

    const lfs_ssize_t n =
        lfs_file_read(&s_lfs, &s_files[static_cast<std::uint32_t>(handle)].file, buf, count);
    return map_error(static_cast<int>(n));
}

std::int32_t little_write(std::int32_t handle, const std::uint8_t* buf, std::uint32_t count)
{
    if (!s_mounted)
    {
        return k_fs_err_not_mounted;
    }
    if (handle < 0 || static_cast<std::uint32_t>(handle) >= k_max_open_files ||
        !s_files[static_cast<std::uint32_t>(handle)].in_use)
    {
        return k_fs_err_no_handle;
    }
    if ((s_files[static_cast<std::uint32_t>(handle)].flags & k_fs_write) == 0)
    {
        return k_fs_err_invalid;
    }
    if (count > 0 && buf == nullptr)
    {
        return k_fs_err_invalid;
    }

    const lfs_ssize_t n =
        lfs_file_write(&s_lfs, &s_files[static_cast<std::uint32_t>(handle)].file, buf, count);
    return map_error(static_cast<int>(n));
}

std::int32_t little_seek(std::int32_t handle, std::int32_t offset, std::uint32_t whence)
{
    if (!s_mounted)
    {
        return k_fs_err_not_mounted;
    }
    if (handle < 0 || static_cast<std::uint32_t>(handle) >= k_max_open_files ||
        !s_files[static_cast<std::uint32_t>(handle)].in_use)
    {
        return k_fs_err_no_handle;
    }

    int lfs_whence = LFS_SEEK_SET;
    if (whence == k_seek_cur)
    {
        lfs_whence = LFS_SEEK_CUR;
    }
    else if (whence == k_seek_end)
    {
        lfs_whence = LFS_SEEK_END;
    }
    else if (whence != k_seek_set)
    {
        return k_fs_err_invalid;
    }

    const lfs_soff_t pos = lfs_file_seek(&s_lfs, &s_files[static_cast<std::uint32_t>(handle)].file,
                                         offset, lfs_whence);
    return map_error(static_cast<int>(pos));
}

std::int32_t little_stat(const char* path, file_stat* out)
{
    if (!s_mounted)
    {
        return k_fs_err_not_mounted;
    }
    if (require_absolute_path(path) != k_fs_ok || out == nullptr)
    {
        return k_fs_err_invalid;
    }

    lfs_info info{};
    const int err = lfs_stat(&s_lfs, path, &info);
    if (err != LFS_ERR_OK)
    {
        return map_error(err);
    }

    const bool is_dir = (info.type == LFS_TYPE_DIR);
    out->size = is_dir ? 0 : info.size;
    out->attributes = is_dir ? k_attr_directory : k_attr_archive;
    out->mode = 0;
    out->uid = 0;
    out->gid = 0;
    return k_fs_ok;
}

std::int32_t little_mkdir(const char* path)
{
    if (!s_mounted)
    {
        return k_fs_err_not_mounted;
    }
    if (require_absolute_path(path) != k_fs_ok)
    {
        return k_fs_err_invalid;
    }

    return map_error(lfs_mkdir(&s_lfs, path));
}

std::int32_t little_remove(const char* path)
{
    if (!s_mounted)
    {
        return k_fs_err_not_mounted;
    }
    if (require_absolute_path(path) != k_fs_ok)
    {
        return k_fs_err_invalid;
    }

    return map_error(lfs_remove(&s_lfs, path));
}

std::int32_t little_free_space(std::uint32_t* free_bytes)
{
    if (!s_mounted)
    {
        return k_fs_err_not_mounted;
    }
    if (free_bytes == nullptr)
    {
        return k_fs_err_invalid;
    }

    const lfs_ssize_t used_blocks = lfs_fs_size(&s_lfs);
    if (used_blocks < 0)
    {
        return map_error(static_cast<int>(used_blocks));
    }

    const std::uint64_t total =
        static_cast<std::uint64_t>(s_cfg.block_count) * static_cast<std::uint64_t>(k_sector_size);
    const std::uint64_t used =
        static_cast<std::uint64_t>(used_blocks) * static_cast<std::uint64_t>(k_sector_size);
    const std::uint64_t free_bytes64 = (used < total) ? (total - used) : 0;
    constexpr std::uint64_t k_uint32_max = 0xFFFFFFFFULL;
    *free_bytes = (free_bytes64 > k_uint32_max) ? static_cast<std::uint32_t>(k_uint32_max)
                                                : static_cast<std::uint32_t>(free_bytes64);
    return k_fs_ok;
}

std::int32_t little_format()
{
    if (s_dev == nullptr)
    {
        return k_fs_err_invalid;
    }
    if (s_mounted)
    {
        const std::int32_t unmounted = little_unmount();
        if (unmounted != k_fs_ok)
        {
            return unmounted;
        }
    }

    reset_files();
    std::memset(&s_lfs, 0, sizeof(s_lfs));
    return map_error(lfs_format(&s_lfs, &s_cfg));
}

std::int32_t little_opendir(const char*)
{
    return k_fs_err_invalid;
}

std::int32_t little_readdir(std::int32_t, dir_ent*)
{
    return k_fs_err_invalid;
}

std::int32_t little_closedir(std::int32_t)
{
    return k_fs_err_invalid;
}

std::int32_t little_listxattr(const char*, char*, std::uint32_t)
{
    return k_fs_err_invalid;
}

std::int32_t little_getxattr(const char*, const char*, std::uint8_t*, std::uint32_t)
{
    return k_fs_err_invalid;
}

std::int32_t little_setxattr(const char*, const char*, const std::uint8_t*, std::uint32_t)
{
    return k_fs_err_invalid;
}

std::int32_t little_removexattr(const char*, const char*)
{
    return k_fs_err_invalid;
}

std::int32_t little_symlink(const char*, const char*)
{
    return k_fs_err_invalid;
}

std::int32_t little_readlink(const char*, char*, std::uint32_t)
{
    return k_fs_err_invalid;
}

std::int32_t little_link(const char*, const char*)
{
    return k_fs_err_invalid;
}

std::int32_t little_chmod(const char*, std::uint16_t)
{
    return k_fs_err_invalid;
}

std::int32_t little_chown(const char*, std::uint32_t, std::uint32_t)
{
    return k_fs_err_invalid;
}

const volume_ops k_little_fs_ops = {
    little_bind,     little_mount,      little_unmount,  little_open,     little_close,
    little_read,     little_write,      little_seek,     little_stat,     little_mkdir,
    little_remove,   little_free_space, little_format,   little_opendir,  little_readdir,
    little_closedir, little_listxattr,  little_getxattr, little_setxattr, little_removexattr,
    little_symlink,  little_readlink,   little_link,     little_chmod,    little_chown,
};

// ── registry ─────────────────────────────────────────────────
std::int32_t register_little_fs_backend()
{
    register_backend(file_system_type::little_fs, &k_little_fs_ops);
    return 0;
}

[[maybe_unused]] const std::int32_t s_registered = register_little_fs_backend();
} // namespace
} // namespace fs
} // namespace elysium

// Named symbol so libfs.a extracts this object. Static constructors in a
// static archive are dropped unless some exported symbol is referenced.
extern "C" __attribute__((used)) void msos_fs_register_littlefs() {}
