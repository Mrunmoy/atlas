// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/fat.hpp"
#include "fs/file_system.hpp"

namespace elysium
{
namespace fs
{
namespace
{
// ── volume ───────────────────────────────────────────────────
std::int32_t fat_bind(block_device* dev)
{
    if (dev == nullptr || dev->read == nullptr || dev->write == nullptr ||
        dev->sector_count == nullptr)
    {
        return k_fs_err_invalid;
    }

    init(dev);
    return k_fs_ok;
}

const volume_ops k_fat_ops = {
    fat_bind,
    mount,
    unmount,
    open,
    close,
    read,
    write,
    seek,
    stat,
    mkdir,
    remove,
    free_space,
    format,
    // Directory listing / xattrs / links not implemented for FAT.
    [](const char*) -> std::int32_t { return k_fs_err_invalid; },
    [](std::int32_t, dir_ent*) -> std::int32_t { return k_fs_err_invalid; },
    [](std::int32_t) -> std::int32_t { return k_fs_err_invalid; },
    [](const char*, char*, std::uint32_t) -> std::int32_t { return k_fs_err_invalid; },
    [](const char*, const char*, std::uint8_t*, std::uint32_t) -> std::int32_t
    { return k_fs_err_invalid; },
    [](const char*, const char*, const std::uint8_t*, std::uint32_t) -> std::int32_t
    { return k_fs_err_invalid; },
    [](const char*, const char*) -> std::int32_t { return k_fs_err_invalid; },
    [](const char*, const char*) -> std::int32_t { return k_fs_err_invalid; },
    [](const char*, char*, std::uint32_t) -> std::int32_t { return k_fs_err_invalid; },
    [](const char*, const char*) -> std::int32_t { return k_fs_err_invalid; },
    [](const char*, std::uint16_t) -> std::int32_t { return k_fs_err_invalid; },
    [](const char*, std::uint32_t, std::uint32_t) -> std::int32_t { return k_fs_err_invalid; },
};

// ── registry ─────────────────────────────────────────────────
std::int32_t register_fat_backend()
{
    register_backend(file_system_type::fat, &k_fat_ops);
    return 0;
}

[[maybe_unused]] const std::int32_t s_registered = register_fat_backend();
} // namespace
} // namespace fs
} // namespace elysium

// Named symbol so libfs.a extracts this object. Static constructors in a
// static archive are dropped unless some exported symbol is referenced.
extern "C" __attribute__((used)) void msos_fs_register_fat() {}
