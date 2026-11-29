// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "elysium/latency.hpp"
#include "fs/file_system.hpp"
#include "fs/hfsplus/hfs_plus_volume.hpp"
#include "hal/clock_us.hpp"

namespace elysium
{
namespace fs
{
namespace
{
hfsplus::hfs_plus_volume s_volume;

std::int32_t hfs_bind(block_device* dev)
{
    return s_volume.bind(dev);
}

std::int32_t hfs_mount()
{
    return s_volume.mount();
}

std::int32_t hfs_unmount()
{
    return s_volume.unmount();
}

std::int32_t hfs_open(const char* path, std::uint32_t flags)
{
    return s_volume.open(path, flags);
}

std::int32_t hfs_close(std::int32_t handle)
{
    return s_volume.close(handle);
}

std::int32_t hfs_read(std::int32_t handle, std::uint8_t* buf, std::uint32_t count)
{
    const std::uint32_t t0 = ::elysium::hal::clock_us();
    const std::int32_t rc = s_volume.read(handle, buf, count);
    ::elysium::shared_latency_stats().note(
        ::elysium::lat_tier::L2, ::elysium::lat_elapsed_us(t0, ::elysium::hal::clock_us()));
    return rc;
}

std::int32_t hfs_write(std::int32_t handle, const std::uint8_t* buf, std::uint32_t count)
{
    const std::uint32_t t0 = ::elysium::hal::clock_us();
    const std::int32_t rc = s_volume.write(handle, buf, count);
    ::elysium::shared_latency_stats().note(
        ::elysium::lat_tier::L2, ::elysium::lat_elapsed_us(t0, ::elysium::hal::clock_us()));
    return rc;
}

std::int32_t hfs_seek(std::int32_t handle, std::int32_t offset, std::uint32_t whence)
{
    return s_volume.seek(handle, offset, whence);
}

std::int32_t hfs_stat(const char* path, file_stat* out)
{
    if (out == nullptr)
    {
        return k_fs_err_invalid;
    }
    return s_volume.stat(path, *out);
}

std::int32_t hfs_mkdir(const char* path)
{
    return s_volume.mkdir(path);
}

std::int32_t hfs_remove(const char* path)
{
    return s_volume.remove(path);
}

std::int32_t hfs_free_space(std::uint32_t* free_bytes)
{
    if (free_bytes == nullptr)
    {
        return k_fs_err_invalid;
    }
    return s_volume.free_space(*free_bytes);
}

std::int32_t hfs_format()
{
    return s_volume.format();
}

std::int32_t hfs_opendir(const char* path)
{
    return s_volume.opendir(path);
}

std::int32_t hfs_readdir(std::int32_t dir_handle, dir_ent* out)
{
    if (out == nullptr)
    {
        return k_fs_err_invalid;
    }
    return s_volume.readdir(dir_handle, *out);
}

std::int32_t hfs_closedir(std::int32_t dir_handle)
{
    return s_volume.closedir(dir_handle);
}

std::int32_t hfs_listxattr(const char* path, char* buf, std::uint32_t buf_size)
{
    return s_volume.listxattr(path, buf, buf_size);
}

std::int32_t hfs_getxattr(const char* path, const char* name, std::uint8_t* buf,
                          std::uint32_t buf_size)
{
    return s_volume.getxattr(path, name, buf, buf_size);
}

std::int32_t hfs_setxattr(const char* path, const char* name, const std::uint8_t* buf,
                          std::uint32_t buf_size)
{
    return s_volume.setxattr(path, name, buf, buf_size);
}

std::int32_t hfs_removexattr(const char* path, const char* name)
{
    return s_volume.removexattr(path, name);
}

std::int32_t hfs_symlink(const char* target, const char* link_path)
{
    return s_volume.symlink(target, link_path);
}

std::int32_t hfs_readlink(const char* path, char* buf, std::uint32_t buf_size)
{
    return s_volume.readlink(path, buf, buf_size);
}

std::int32_t hfs_link(const char* existing_path, const char* new_path)
{
    return s_volume.link(existing_path, new_path);
}

std::int32_t hfs_chmod(const char* path, std::uint16_t mode)
{
    return s_volume.chmod(path, mode);
}

std::int32_t hfs_chown(const char* path, std::uint32_t uid, std::uint32_t gid)
{
    return s_volume.chown(path, uid, gid);
}

const volume_ops k_hfs_plus_ops = {
    hfs_bind,     hfs_mount,      hfs_unmount,  hfs_open,     hfs_close,
    hfs_read,     hfs_write,      hfs_seek,     hfs_stat,     hfs_mkdir,
    hfs_remove,   hfs_free_space, hfs_format,   hfs_opendir,  hfs_readdir,
    hfs_closedir, hfs_listxattr,  hfs_getxattr, hfs_setxattr, hfs_removexattr,
    hfs_symlink,  hfs_readlink,   hfs_link,     hfs_chmod,    hfs_chown,
};

std::int32_t register_hfs_plus_backend()
{
    register_backend(file_system_type::hfs_plus, &k_hfs_plus_ops);
    return 0;
}

[[maybe_unused]] const std::int32_t s_registered = register_hfs_plus_backend();
} // namespace

// ── format ───────────────────────────────────────────────────
std::int32_t format_hfs_plus(bool case_sensitive)
{
    return s_volume.format(case_sensitive);
}
} // namespace fs
} // namespace elysium

extern "C" __attribute__((used)) void msos_fs_register_hfsplus() {}
