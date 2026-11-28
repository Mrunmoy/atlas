// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

#include "fs/types.hpp"

#include <cstdint>

namespace fs
{
// Fixed table of files. One thread uses it. The filesystem service
// is that thread; applications reach the bytes only by message.
class ram_files
{
public:
    static constexpr std::uint32_t k_max_files = 4;
    static constexpr std::uint32_t k_max_name = 16;
    static constexpr std::uint32_t k_max_bytes = 64;

    void reset();

    std::int32_t open(const char* path, std::uint32_t flags, std::uint32_t* out_handle);
    std::int32_t close(std::uint32_t handle);
    std::int32_t read(std::uint32_t handle, std::uint8_t* out, std::uint32_t max_len,
                      std::uint32_t* bytes_read);
    std::int32_t write(std::uint32_t handle, const std::uint8_t* data, std::uint16_t len,
                       std::uint32_t* bytes_written);
    std::int32_t seek(std::uint32_t handle, std::int32_t offset, std::uint32_t whence,
                      std::uint32_t* out_position);
    std::int32_t stat(const char* path, std::uint32_t* out_size, std::uint32_t* out_attributes);
    std::int32_t remove(const char* path);

private:
    struct file
    {
        bool used = false;
        char name[k_max_name]{};
        std::uint8_t data[k_max_bytes]{};
        std::uint32_t size = 0;
    };

    struct handle
    {
        bool used = false;
        std::uint32_t file = 0;
        std::uint32_t offset = 0;
        bool writable = false;
    };

    std::int32_t find_file(const char* path) const;
    std::int32_t check_path(const char* path) const;
    handle* handle_at(std::uint32_t handle);

    file m_files[k_max_files]{};
    handle m_handles[k_max_open_files]{};
};
} // namespace fs
