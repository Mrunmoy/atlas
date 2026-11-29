// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file endian.hpp
/// @brief Explicit big- and little-endian loads and stores.

// Big-endian load/store for HFS+ on-disk fields (TN1150).
// Header-only, constexpr-friendly, no heap.

#include <cstdint>
#include <cstring>

namespace elysium
{
namespace fs
{
namespace hfsplus
{
/// @brief Read a big-endian 16-bit integer.
/// @param p Byte pointer.
/// @return The decoded integer.
// ── load ─────────────────────────────────────────────────────
inline std::uint16_t load_be16(const void* p)
{
    const std::uint8_t* b = static_cast<const std::uint8_t*>(p);
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(b[0]) << 8) |
                                      static_cast<std::uint16_t>(b[1]));
}

/// @brief Read a big-endian 32-bit integer.
/// @param p Byte pointer.
/// @return The decoded integer.
inline std::uint32_t load_be32(const void* p)
{
    const std::uint8_t* b = static_cast<const std::uint8_t*>(p);
    return (static_cast<std::uint32_t>(b[0]) << 24) | (static_cast<std::uint32_t>(b[1]) << 16) |
           (static_cast<std::uint32_t>(b[2]) << 8) | static_cast<std::uint32_t>(b[3]);
}

/// @brief Read a big-endian 64-bit integer.
/// @param p Byte pointer.
/// @return The decoded integer.
inline std::uint64_t load_be64(const void* p)
{
    const std::uint8_t* b = static_cast<const std::uint8_t*>(p);
    return (static_cast<std::uint64_t>(load_be32(b)) << 32) |
           static_cast<std::uint64_t>(load_be32(b + 4));
}

/// @brief Write a big-endian 16-bit integer.
/// @param p Byte pointer.
/// @param v Value to store.
// ── store ────────────────────────────────────────────────────
inline void store_be16(void* p, std::uint16_t v)
{
    std::uint8_t* b = static_cast<std::uint8_t*>(p);
    b[0] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
    b[1] = static_cast<std::uint8_t>(v & 0xffu);
}

/// @brief Write a big-endian 32-bit integer.
/// @param p Byte pointer.
/// @param v Value to store.
inline void store_be32(void* p, std::uint32_t v)
{
    std::uint8_t* b = static_cast<std::uint8_t*>(p);
    b[0] = static_cast<std::uint8_t>((v >> 24) & 0xffu);
    b[1] = static_cast<std::uint8_t>((v >> 16) & 0xffu);
    b[2] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
    b[3] = static_cast<std::uint8_t>(v & 0xffu);
}

/// @brief Write a big-endian 64-bit integer.
/// @param p Byte pointer.
/// @param v Value to store.
inline void store_be64(void* p, std::uint64_t v)
{
    std::uint8_t* b = static_cast<std::uint8_t*>(p);
    store_be32(b, static_cast<std::uint32_t>(v >> 32));
    store_be32(b + 4, static_cast<std::uint32_t>(v & 0xffffffffu));
}

/// @brief Apple's journal header is written in the byte order of the machine that created it, so
/// foreign-journal probing needs little-endian loads too.
/// @param p Byte pointer.
/// @return The decoded integer.
inline std::uint32_t load_le32(const void* p)
{
    const std::uint8_t* b = static_cast<const std::uint8_t*>(p);
    return (static_cast<std::uint32_t>(b[3]) << 24) | (static_cast<std::uint32_t>(b[2]) << 16) |
           (static_cast<std::uint32_t>(b[1]) << 8) | static_cast<std::uint32_t>(b[0]);
}

/// @brief Read a little-endian 64-bit integer.
/// @param p Byte pointer.
/// @return The decoded integer.
inline std::uint64_t load_le64(const void* p)
{
    const std::uint8_t* b = static_cast<const std::uint8_t*>(p);
    return (static_cast<std::uint64_t>(load_le32(b + 4)) << 32) |
           static_cast<std::uint64_t>(load_le32(b));
}

} // namespace hfsplus
} // namespace fs
} // namespace elysium
