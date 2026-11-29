// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/ram_files.hpp"

#include <cstdint>
#include <cstring>

namespace elysium
{
namespace fs
{
// ── lifetime ─────────────────────────────────────────────────
void ram_files::reset()
{
    for (std::uint32_t i = 0; i < k_max_files; ++i)
    {
        m_files[i] = file{};
    }
    for (std::uint32_t i = 0; i < k_max_open_files; ++i)
    {
        m_handles[i] = handle{};
    }
}

std::int32_t ram_files::check_path(const char* path) const
{
    if (require_absolute_path(path) != k_fs_ok)
    {
        return k_fs_err_invalid;
    }
    std::uint32_t len = 0;
    while (path[len] != '\0')
    {
        ++len;
        if (len >= k_max_name)
        {
            return k_fs_err_invalid;
        }
    }
    return k_fs_ok;
}

std::int32_t ram_files::find_file(const char* path) const
{
    for (std::uint32_t i = 0; i < k_max_files; ++i)
    {
        if (m_files[i].used && std::strcmp(m_files[i].name, path) == 0)
        {
            return static_cast<std::int32_t>(i);
        }
    }
    return -1;
}

ram_files::handle* ram_files::handle_at(std::uint32_t open_id)
{
    if (open_id == 0 || open_id > k_max_open_files)
    {
        return nullptr;
    }
    ram_files::handle* slot = &m_handles[open_id - 1u];
    if (!slot->used)
    {
        return nullptr;
    }
    return slot;
}

// ── files ────────────────────────────────────────────────────
std::int32_t ram_files::open(const char* path, std::uint32_t flags, std::uint32_t* out_handle)
{
    if (out_handle == nullptr)
    {
        return k_fs_err_invalid;
    }
    *out_handle = 0;
    const std::int32_t path_rc = check_path(path);
    if (path_rc != k_fs_ok)
    {
        return path_rc;
    }

    std::int32_t free_handle = -1;
    for (std::uint32_t i = 0; i < k_max_open_files; ++i)
    {
        if (!m_handles[i].used)
        {
            free_handle = static_cast<std::int32_t>(i);
            break;
        }
    }
    if (free_handle < 0)
    {
        return k_fs_err_no_handle;
    }

    std::int32_t index = find_file(path);
    if (index < 0)
    {
        if ((flags & k_fs_create) == 0u)
        {
            return k_fs_err_not_found;
        }
        index = -1;
        for (std::uint32_t i = 0; i < k_max_files; ++i)
        {
            if (!m_files[i].used)
            {
                index = static_cast<std::int32_t>(i);
                break;
            }
        }
        if (index < 0)
        {
            return k_fs_err_no_space;
        }
        file& created = m_files[index];
        created = file{};
        created.used = true;
        std::strncpy(created.name, path, k_max_name - 1u);
    }

    if ((flags & k_fs_trunc) != 0u && (flags & k_fs_write) != 0u)
    {
        m_files[index].size = 0;
        std::memset(m_files[index].data, 0, k_max_bytes);
    }

    m_handles[free_handle].used = true;
    m_handles[free_handle].file = static_cast<std::uint32_t>(index);
    m_handles[free_handle].offset = ((flags & k_fs_append) != 0u) ? m_files[index].size : 0u;
    m_handles[free_handle].writable = (flags & k_fs_write) != 0u;
    *out_handle = static_cast<std::uint32_t>(free_handle) + 1u;
    return k_fs_ok;
}

std::int32_t ram_files::close(std::uint32_t open_id)
{
    ram_files::handle* slot = handle_at(open_id);
    if (slot == nullptr)
    {
        return k_fs_err_no_handle;
    }
    *slot = ram_files::handle{};
    return k_fs_ok;
}

std::int32_t ram_files::read(std::uint32_t open_id, std::uint8_t* out, std::uint32_t max_len,
                             std::uint32_t* bytes_read)
{
    if (bytes_read == nullptr || (out == nullptr && max_len > 0u))
    {
        return k_fs_err_invalid;
    }
    *bytes_read = 0;
    ram_files::handle* slot = handle_at(open_id);
    if (slot == nullptr)
    {
        return k_fs_err_no_handle;
    }
    file& stored = m_files[slot->file];
    if (slot->offset >= stored.size || max_len == 0u)
    {
        return k_fs_ok;
    }
    std::uint32_t n = stored.size - slot->offset;
    if (n > max_len)
    {
        n = max_len;
    }
    std::memcpy(out, stored.data + slot->offset, n);
    slot->offset += n;
    *bytes_read = n;
    return k_fs_ok;
}

std::int32_t ram_files::write(std::uint32_t open_id, const std::uint8_t* data, std::uint16_t len,
                              std::uint32_t* bytes_written)
{
    if (bytes_written == nullptr || (data == nullptr && len > 0u))
    {
        return k_fs_err_invalid;
    }
    *bytes_written = 0;
    ram_files::handle* slot = handle_at(open_id);
    if (slot == nullptr)
    {
        return k_fs_err_no_handle;
    }
    if (!slot->writable)
    {
        return k_fs_err_read_only;
    }
    file& stored = m_files[slot->file];
    if (slot->offset > k_max_bytes)
    {
        return k_fs_err_no_space;
    }
    std::uint32_t room = k_max_bytes - slot->offset;
    std::uint32_t n = len;
    if (n > room)
    {
        n = room;
    }
    if (slot->offset > stored.size)
    {
        std::memset(stored.data + stored.size, 0, slot->offset - stored.size);
    }
    if (n > 0u)
    {
        std::memcpy(stored.data + slot->offset, data, n);
    }
    slot->offset += n;
    if (slot->offset > stored.size)
    {
        stored.size = slot->offset;
    }
    *bytes_written = n;
    return k_fs_ok;
}

std::int32_t ram_files::seek(std::uint32_t open_id, std::int32_t offset, std::uint32_t whence,
                             std::uint32_t* out_position)
{
    if (out_position == nullptr)
    {
        return k_fs_err_invalid;
    }
    ram_files::handle* slot = handle_at(open_id);
    if (slot == nullptr)
    {
        return k_fs_err_no_handle;
    }
    const std::int64_t size = m_files[slot->file].size;
    std::int64_t next = 0;
    if (whence == k_seek_set)
    {
        next = offset;
    }
    else if (whence == k_seek_cur)
    {
        next = static_cast<std::int64_t>(slot->offset) + offset;
    }
    else if (whence == k_seek_end)
    {
        next = size + offset;
    }
    else
    {
        return k_fs_err_invalid;
    }
    if (next < 0 || next > static_cast<std::int64_t>(k_max_bytes))
    {
        return k_fs_err_invalid;
    }
    slot->offset = static_cast<std::uint32_t>(next);
    *out_position = slot->offset;
    return k_fs_ok;
}

std::int32_t ram_files::stat(const char* path, std::uint32_t* out_size,
                             std::uint32_t* out_attributes)
{
    if (out_size == nullptr || out_attributes == nullptr)
    {
        return k_fs_err_invalid;
    }
    const std::int32_t path_rc = check_path(path);
    if (path_rc != k_fs_ok)
    {
        return path_rc;
    }
    const std::int32_t index = find_file(path);
    if (index < 0)
    {
        return k_fs_err_not_found;
    }
    *out_size = m_files[index].size;
    *out_attributes = k_attr_archive;
    return k_fs_ok;
}

std::int32_t ram_files::remove(const char* path)
{
    const std::int32_t path_rc = check_path(path);
    if (path_rc != k_fs_ok)
    {
        return path_rc;
    }
    const std::int32_t index = find_file(path);
    if (index < 0)
    {
        return k_fs_err_not_found;
    }
    for (std::uint32_t i = 0; i < k_max_open_files; ++i)
    {
        if (m_handles[i].used && m_handles[i].file == static_cast<std::uint32_t>(index))
        {
            return k_fs_err_busy;
        }
    }
    m_files[index] = file{};
    return k_fs_ok;
}
} // namespace fs
} // namespace elysium
