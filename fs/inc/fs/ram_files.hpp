// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file ram_files.hpp
/// @brief In-memory files for host tests.

#include "fs/types.hpp"

#include <cstdint>

namespace elysium
{
namespace fs
{
/// @brief Fixed table of files. One thread uses it. The filesystem service is that thread;
/// applications reach the bytes only by message.
class ram_files
{
public:
    /// @brief Max files.
    static constexpr std::uint32_t k_max_files = 4;
    /// @brief Max name.
    static constexpr std::uint32_t k_max_name = 16;
    /// @brief Max bytes.
    static constexpr std::uint32_t k_max_bytes = 64;

    /// @brief Discard every in-memory file.
    // ── lifetime ─────────────────────────────────────────────
    void reset();

    /// @brief Open or create an in-memory file.
    /// @param path Absolute path.
    /// @param flags Open flags.
    /// @param out_handle Handle written on success.
    /// @return k_ok on success, or a negative error code.
    // ── files ────────────────────────────────────────────────
    [[nodiscard]] std::int32_t open(const char* path, std::uint32_t flags,
                                    std::uint32_t* out_handle);
    /// @brief Close an in-memory file.
    /// @param handle Open handle.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t close(std::uint32_t handle);
    /// @brief Read bytes from an in-memory file.
    /// @param handle Open handle.
    /// @param out Result written on success.
    /// @param max_len Buffer capacity in bytes.
    /// @param bytes_read Number of bytes read.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t read(std::uint32_t handle, std::uint8_t* out, std::uint32_t max_len,
                                    std::uint32_t* bytes_read);
    /// @brief Write bytes to an in-memory file.
    /// @param handle Open handle.
    /// @param data Byte buffer.
    /// @param len Number of bytes.
    /// @param bytes_written Number of bytes written.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write(std::uint32_t handle, const std::uint8_t* data,
                                     std::uint16_t len, std::uint32_t* bytes_written);
    /// @brief Move the in-memory file position.
    /// @param handle Open handle.
    /// @param offset Byte offset.
    /// @param whence Seek origin.
    /// @param out_position File position written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t seek(std::uint32_t handle, std::int32_t offset, std::uint32_t whence,
                                    std::uint32_t* out_position);
    /// @brief Read the size of an in-memory file.
    /// @param path Absolute path.
    /// @param out_size Size written on success.
    /// @param out_attributes Attributes written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t stat(const char* path, std::uint32_t* out_size,
                                    std::uint32_t* out_attributes);
    /// @brief Delete an in-memory file.
    /// @param path Absolute path.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t remove(const char* path);

private:
    /// @brief One in-memory file.
    struct file
    {
        bool used = false;
        char name[k_max_name]{};
        std::uint8_t data[k_max_bytes]{};
        std::uint32_t size = 0;
    };

    /// @brief One open in-memory file.
    struct handle
    {
        bool used = false;
        std::uint32_t file = 0;
        std::uint32_t offset = 0;
        bool writable = false;
    };

    /// @brief Find an in-memory file by path.
    /// @param path Absolute path.
    /// @return k_ok on success, or a negative error code.
    // ── helpers ──────────────────────────────────────────────
    [[nodiscard]] std::int32_t find_file(const char* path) const;
    /// @brief Reject a path the RAM volume cannot store.
    /// @param path Absolute path.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t check_path(const char* path) const;
    /// @brief Return the open handle at an index.
    /// @param handle Open handle.
    /// @return The open handle, or nullptr when the handle is invalid.
    handle* handle_at(std::uint32_t handle);

    file m_files[k_max_files]{};
    handle m_handles[k_max_open_files]{};
};
} // namespace fs
} // namespace elysium
