// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/file_system.hpp"

#include <cstring>

namespace elysium
{
namespace fs
{
// ── file-local ───────────────────────────────────────────────
namespace
{
const volume_ops* s_backends[k_file_system_type_count] = {};
}

// ── registry ─────────────────────────────────────────────────
void register_backend(file_system_type type, const volume_ops* ops)
{
    const std::uint32_t index = static_cast<std::uint32_t>(type);
    if (index >= k_file_system_type_count || ops == nullptr)
    {
        return;
    }

    s_backends[index] = ops;
}

const volume_ops* backend(file_system_type type)
{
    const std::uint32_t index = static_cast<std::uint32_t>(type);
    if (index >= k_file_system_type_count)
    {
        return nullptr;
    }

    return s_backends[index];
}

std::int32_t parse_file_system_type(const char* name, file_system_type* out)
{
    if (name == nullptr || out == nullptr)
    {
        return k_fs_err_invalid;
    }

    if (std::strcmp(name, "fat") == 0)
    {
        *out = file_system_type::fat;
        return k_fs_ok;
    }

    if (std::strcmp(name, "littlefs") == 0)
    {
        *out = file_system_type::little_fs;
        return k_fs_ok;
    }

    if (std::strcmp(name, "hfsplus") == 0)
    {
        *out = file_system_type::hfs_plus;
        return k_fs_ok;
    }

    return k_fs_err_invalid;
}

} // namespace fs
} // namespace elysium
