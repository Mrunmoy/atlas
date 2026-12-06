// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#define FUSE_USE_VERSION 31

#include "atlas/adapters/fuse_mount.hpp"

#include <fuse3/fuse.h>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace atlas::adapters
{

namespace
{

[[nodiscard]] const compat::vfs_bridge* current_bridge() noexcept
{
    fuse_context* ctx = fuse_get_context();
    if (ctx == nullptr || ctx->private_data == nullptr)
    {
        return nullptr;
    }
    return static_cast<const compat::vfs_bridge*>(ctx->private_data);
}

[[nodiscard]] int to_neg_errno(core::error e) noexcept
{
    switch (e)
    {
        case core::error::ok: return 0;
        case core::error::not_found: return -ENOENT;
        case core::error::already_exists: return -EEXIST;
        case core::error::not_a_directory: return -ENOTDIR;
        case core::error::is_a_directory: return -EISDIR;
        case core::error::directory_not_empty: return -ENOTEMPTY;
        case core::error::no_space: return -ENOSPC;
        case core::error::read_only: return -EROFS;
        case core::error::invalid_argument: return -EINVAL;
        case core::error::handle_exhausted: return -EMFILE;
        case core::error::busy:
        case core::error::sharing_violation: return -EBUSY;
        case core::error::unsupported: return -ENOSYS;
        default: return -EIO;
    }
}

[[nodiscard]] uint64_t pack_handle(vfs::file_handle h) noexcept
{
    return (static_cast<uint64_t>(h.generation) << 16U) | static_cast<uint64_t>(h.slot);
}

[[nodiscard]] vfs::file_handle unpack_handle(uint64_t raw) noexcept
{
    return vfs::file_handle{
        .slot = static_cast<uint16_t>(raw & 0xFFFFU),
        .generation = static_cast<uint16_t>((raw >> 16U) & 0xFFFFU),
    };
}

[[nodiscard]] fs::open_flags decode_fuse_flags(int flags) noexcept
{
    fs::open_flags out = fs::open_flags::none;
    const int acc = flags & O_ACCMODE;
    if (acc == O_RDONLY)
    {
        out = out | fs::open_flags::read;
    }
    else if (acc == O_WRONLY)
    {
        out = out | fs::open_flags::write;
    }
    else if (acc == O_RDWR)
    {
        out = out | fs::open_flags::read | fs::open_flags::write;
    }
    if ((flags & O_CREAT) != 0)
    {
        out = out | fs::open_flags::create;
    }
    if ((flags & O_TRUNC) != 0)
    {
        out = out | fs::open_flags::truncate;
    }
    if ((flags & O_APPEND) != 0)
    {
        out = out | fs::open_flags::append;
    }
    if ((flags & O_EXCL) != 0)
    {
        out = out | fs::open_flags::exclusive;
    }
    return out;
}

int op_getattr(const char* path, struct stat* st, fuse_file_info* /*fi*/)
{
    const compat::vfs_bridge* b = current_bridge();
    if (b == nullptr || !b->valid())
    {
        return -ENODEV;
    }
    std::memset(st, 0, sizeof(*st));
    if (std::strcmp(path, "/") == 0)
    {
        st->st_mode = S_IFDIR | 0755U;
        st->st_nlink = 2;
        return 0;
    }
    auto res = b->stat_fn(b->ctx, path);
    if (!res.has_value())
    {
        return to_neg_errno(res.err());
    }
    const bool is_dir = (res.value().type == fs::file_type::directory);
    st->st_mode = is_dir ? (S_IFDIR | 0755U) : (S_IFREG | 0644U);
    st->st_nlink = is_dir ? 2 : 1;
    st->st_size = static_cast<off_t>(res.value().size);
    return 0;
}

int op_readdir(const char* path,
               void* buf,
               fuse_fill_dir_t filler,
               off_t /*offset*/,
               fuse_file_info* /*fi*/,
               fuse_readdir_flags /*flags*/)
{
    const compat::vfs_bridge* b = current_bridge();
    if (b == nullptr || !b->valid())
    {
        return -ENODEV;
    }
    auto dh = b->opendir_fn(b->ctx, path);
    if (!dh.has_value())
    {
        return to_neg_errno(dh.err());
    }
    filler(buf, ".", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
    filler(buf, "..", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
    fs::dir_entry ent{};
    while (true)
    {
        auto r = b->readdir_fn(b->ctx, dh.value(), ent);
        if (!r.has_value())
        {
            (void)b->closedir_fn(b->ctx, dh.value());
            return to_neg_errno(r.err());
        }
        if (!r.value())
        {
            break;
        }
        struct stat st{};
        const bool is_dir = (ent.type == fs::file_type::directory);
        st.st_mode = is_dir ? (S_IFDIR | 0755U) : (S_IFREG | 0644U);
        st.st_size = static_cast<off_t>(ent.size);
        filler(buf, ent.name.c_str(), &st, 0, static_cast<fuse_fill_dir_flags>(0));
    }
    (void)b->closedir_fn(b->ctx, dh.value());
    return 0;
}

int op_open(const char* path, fuse_file_info* fi)
{
    const compat::vfs_bridge* b = current_bridge();
    if (b == nullptr || !b->valid())
    {
        return -ENODEV;
    }
    auto h = b->open_fn(b->ctx, path, decode_fuse_flags(fi->flags));
    if (!h.has_value())
    {
        return to_neg_errno(h.err());
    }
    fi->fh = pack_handle(h.value());
    return 0;
}

int op_create(const char* path, mode_t /*mode*/, fuse_file_info* fi)
{
    const compat::vfs_bridge* b = current_bridge();
    if (b == nullptr || !b->valid())
    {
        return -ENODEV;
    }
    const fs::open_flags flags = decode_fuse_flags(fi->flags) | fs::open_flags::create;
    auto h = b->open_fn(b->ctx, path, flags);
    if (!h.has_value())
    {
        return to_neg_errno(h.err());
    }
    fi->fh = pack_handle(h.value());
    return 0;
}

int op_read(const char* /*path*/,
            char* buf,
            size_t size,
            off_t offset,
            fuse_file_info* fi)
{
    const compat::vfs_bridge* b = current_bridge();
    if (b == nullptr || !b->valid())
    {
        return -ENODEV;
    }
    const vfs::file_handle h = unpack_handle(fi->fh);
    auto sk = b->seek_fn(b->ctx, h, offset, fs::seek_origin::set);
    if (!sk.has_value())
    {
        return to_neg_errno(sk.err());
    }
    auto r = b->read_fn(b->ctx, h, std::span<uint8_t>(reinterpret_cast<uint8_t*>(buf), size));
    if (!r.has_value())
    {
        return to_neg_errno(r.err());
    }
    return static_cast<int>(r.value());
}

int op_write(const char* /*path*/,
             const char* buf,
             size_t size,
             off_t offset,
             fuse_file_info* fi)
{
    const compat::vfs_bridge* b = current_bridge();
    if (b == nullptr || !b->valid())
    {
        return -ENODEV;
    }
    const vfs::file_handle h = unpack_handle(fi->fh);
    auto sk = b->seek_fn(b->ctx, h, offset, fs::seek_origin::set);
    if (!sk.has_value())
    {
        return to_neg_errno(sk.err());
    }
    auto w = b->write_fn(
        b->ctx, h, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(buf), size));
    if (!w.has_value())
    {
        return to_neg_errno(w.err());
    }
    return static_cast<int>(w.value());
}

int op_truncate(const char* path, off_t size, fuse_file_info* fi)
{
    const compat::vfs_bridge* b = current_bridge();
    if (b == nullptr || !b->valid())
    {
        return -ENODEV;
    }
    if (size < 0)
    {
        return -EINVAL;
    }
    if (fi != nullptr && fi->fh != 0U)
    {
        return to_neg_errno(b->truncate_fn(b->ctx, unpack_handle(fi->fh), static_cast<uint64_t>(size)));
    }
    auto h = b->open_fn(b->ctx, path, fs::open_flags::read | fs::open_flags::write);
    if (!h.has_value())
    {
        return to_neg_errno(h.err());
    }
    const core::error terr = b->truncate_fn(b->ctx, h.value(), static_cast<uint64_t>(size));
    const core::error cerr = b->close_fn(b->ctx, h.value());
    return to_neg_errno((terr != core::error::ok) ? terr : cerr);
}

int op_flush(const char* /*path*/, fuse_file_info* fi)
{
    const compat::vfs_bridge* b = current_bridge();
    if (b == nullptr || !b->valid())
    {
        return -ENODEV;
    }
    return to_neg_errno(b->sync_fn(b->ctx, unpack_handle(fi->fh)));
}

int op_release(const char* /*path*/, fuse_file_info* fi)
{
    const compat::vfs_bridge* b = current_bridge();
    if (b == nullptr || !b->valid())
    {
        return -ENODEV;
    }
    return to_neg_errno(b->close_fn(b->ctx, unpack_handle(fi->fh)));
}

int op_fsync(const char* /*path*/, int /*datasync*/, fuse_file_info* fi)
{
    const compat::vfs_bridge* b = current_bridge();
    if (b == nullptr || !b->valid())
    {
        return -ENODEV;
    }
    return to_neg_errno(b->sync_fn(b->ctx, unpack_handle(fi->fh)));
}

int op_unlink(const char* path)
{
    const compat::vfs_bridge* b = current_bridge();
    if (b == nullptr || !b->valid())
    {
        return -ENODEV;
    }
    return to_neg_errno(b->unlink_fn(b->ctx, path));
}

int op_mkdir(const char* path, mode_t /*mode*/)
{
    const compat::vfs_bridge* b = current_bridge();
    if (b == nullptr || !b->valid())
    {
        return -ENODEV;
    }
    return to_neg_errno(b->mkdir_fn(b->ctx, path));
}

int op_rmdir(const char* path)
{
    const compat::vfs_bridge* b = current_bridge();
    if (b == nullptr || !b->valid())
    {
        return -ENODEV;
    }
    return to_neg_errno(b->rmdir_fn(b->ctx, path));
}

int op_rename(const char* from, const char* to, unsigned int /*flags*/)
{
    const compat::vfs_bridge* b = current_bridge();
    if (b == nullptr || !b->valid())
    {
        return -ENODEV;
    }
    return to_neg_errno(b->rename_fn(b->ctx, from, to));
}

int op_statfs(const char* path, struct statvfs* st)
{
    const compat::vfs_bridge* b = current_bridge();
    if (b == nullptr || !b->valid())
    {
        return -ENODEV;
    }
    std::memset(st, 0, sizeof(*st));
    auto res = b->statvfs_fn(b->ctx, path);
    if (!res.has_value())
    {
        return to_neg_errno(res.err());
    }
    const uint64_t bs = (res.value().block_size > 0U) ? res.value().block_size : 512U;
    st->f_bsize = static_cast<unsigned long>(bs);
    st->f_frsize = static_cast<unsigned long>(bs);
    st->f_blocks = static_cast<fsblkcnt_t>(res.value().capacity_bytes / bs);
    st->f_bfree = static_cast<fsblkcnt_t>(res.value().free_bytes / bs);
    st->f_bavail = static_cast<fsblkcnt_t>(res.value().available_bytes / bs);
    st->f_namemax = fs::k_max_name_len;
    return 0;
}

fuse_operations make_ops() noexcept
{
    fuse_operations ops{};
    ops.getattr = op_getattr;
    ops.readdir = op_readdir;
    ops.open = op_open;
    ops.create = op_create;
    ops.read = op_read;
    ops.write = op_write;
    ops.truncate = op_truncate;
    ops.flush = op_flush;
    ops.release = op_release;
    ops.fsync = op_fsync;
    ops.unlink = op_unlink;
    ops.mkdir = op_mkdir;
    ops.rmdir = op_rmdir;
    ops.rename = op_rename;
    ops.statfs = op_statfs;
    return ops;
}

} // namespace

const fuse_operations& atlas_fuse_operations() noexcept
{
    static const fuse_operations k_ops = make_ops();
    return k_ops;
}

fuse_mount_session::~fuse_mount_session() noexcept
{
    stop();
}

core::error fuse_mount_session::start(const compat::vfs_bridge& bridge,
                                      std::string_view mountpoint) noexcept
{
    if (m_running.load(std::memory_order_acquire) || !bridge.valid() || mountpoint.empty())
    {
        return core::error::invalid_argument;
    }
    if (m_fuse != nullptr || m_worker.joinable())
    {
        stop();
    }
    m_bridge = bridge;
    try
    {
        m_mountpoint = std::string(mountpoint);
    }
    catch (...)
    {
        return core::error::no_space;
    }

    char arg0[] = "atlas_fuse";
    char* argv[] = {arg0, nullptr};
    fuse_args args = FUSE_ARGS_INIT(1, argv);

    m_fuse = fuse_new(&args, &atlas_fuse_operations(), sizeof(fuse_operations), &m_bridge);
    fuse_opt_free_args(&args);
    if (m_fuse == nullptr)
    {
        return core::error::internal_error;
    }

    if (fuse_mount(m_fuse, m_mountpoint.c_str()) != 0)
    {
        fuse_destroy(m_fuse);
        m_fuse = nullptr;
        return core::error::io_error;
    }

    m_running.store(true, std::memory_order_release);
    m_worker = std::thread([this]() {
        (void)fuse_loop(m_fuse);
        m_running.store(false, std::memory_order_release);
    });
    return core::error::ok;
}

void fuse_mount_session::stop() noexcept
{
    if (m_fuse == nullptr)
    {
        return;
    }
    fuse_exit(m_fuse);
    fuse_unmount(m_fuse);
    if (m_worker.joinable())
    {
        m_worker.join();
    }
    fuse_destroy(m_fuse);
    m_fuse = nullptr;
    m_running.store(false, std::memory_order_release);
}

} // namespace atlas::adapters
