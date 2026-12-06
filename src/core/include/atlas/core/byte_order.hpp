// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file byte_order.hpp
/// @brief Bounds-checked little-endian and big-endian load/store helpers.

#pragma once

#include "atlas/core/error.hpp"
#include "atlas/core/result.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace atlas::core
{

[[nodiscard]] constexpr uint16_t read_le16_unchecked(const uint8_t* p) noexcept
{
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 (static_cast<uint16_t>(p[1]) << 8U));
}

[[nodiscard]] constexpr uint32_t read_le32_unchecked(const uint8_t* p) noexcept
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
           (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
}

[[nodiscard]] constexpr uint64_t read_le64_unchecked(const uint8_t* p) noexcept
{
    return static_cast<uint64_t>(read_le32_unchecked(p)) |
           (static_cast<uint64_t>(read_le32_unchecked(p + 4U)) << 32U);
}

[[nodiscard]] constexpr uint16_t read_be16_unchecked(const uint8_t* p) noexcept
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8U) |
                                 static_cast<uint16_t>(p[1]));
}

[[nodiscard]] constexpr uint32_t read_be32_unchecked(const uint8_t* p) noexcept
{
    return (static_cast<uint32_t>(p[0]) << 24U) | (static_cast<uint32_t>(p[1]) << 16U) |
           (static_cast<uint32_t>(p[2]) << 8U) | static_cast<uint32_t>(p[3]);
}

[[nodiscard]] constexpr uint64_t read_be64_unchecked(const uint8_t* p) noexcept
{
    return (static_cast<uint64_t>(read_be32_unchecked(p)) << 32U) |
           static_cast<uint64_t>(read_be32_unchecked(p + 4U));
}

[[nodiscard]] inline result<uint16_t> load_le16(std::span<const uint8_t> buf,
                                                std::size_t offset) noexcept
{
    if (offset > buf.size() || buf.size() - offset < 2U)
    {
        return error::out_of_range;
    }
    return read_le16_unchecked(buf.data() + offset);
}

[[nodiscard]] inline result<uint32_t> load_le32(std::span<const uint8_t> buf,
                                                std::size_t offset) noexcept
{
    if (offset > buf.size() || buf.size() - offset < 4U)
    {
        return error::out_of_range;
    }
    return read_le32_unchecked(buf.data() + offset);
}

[[nodiscard]] inline result<uint64_t> load_le64(std::span<const uint8_t> buf,
                                                std::size_t offset) noexcept
{
    if (offset > buf.size() || buf.size() - offset < 8U)
    {
        return error::out_of_range;
    }
    return read_le64_unchecked(buf.data() + offset);
}

[[nodiscard]] inline result<uint16_t> load_be16(std::span<const uint8_t> buf,
                                                std::size_t offset) noexcept
{
    if (offset > buf.size() || buf.size() - offset < 2U)
    {
        return error::out_of_range;
    }
    return read_be16_unchecked(buf.data() + offset);
}

[[nodiscard]] inline result<uint32_t> load_be32(std::span<const uint8_t> buf,
                                                std::size_t offset) noexcept
{
    if (offset > buf.size() || buf.size() - offset < 4U)
    {
        return error::out_of_range;
    }
    return read_be32_unchecked(buf.data() + offset);
}

[[nodiscard]] inline result<uint64_t> load_be64(std::span<const uint8_t> buf,
                                                std::size_t offset) noexcept
{
    if (offset > buf.size() || buf.size() - offset < 8U)
    {
        return error::out_of_range;
    }
    return read_be64_unchecked(buf.data() + offset);
}

[[nodiscard]] inline error store_le16(std::span<uint8_t> buf,
                                      std::size_t offset,
                                      uint16_t val) noexcept
{
    if (offset > buf.size() || buf.size() - offset < 2U)
    {
        return error::out_of_range;
    }
    buf[offset] = static_cast<uint8_t>(val & 0xFFU);
    buf[offset + 1U] = static_cast<uint8_t>((val >> 8U) & 0xFFU);
    return error::ok;
}

[[nodiscard]] inline error store_le32(std::span<uint8_t> buf,
                                      std::size_t offset,
                                      uint32_t val) noexcept
{
    if (offset > buf.size() || buf.size() - offset < 4U)
    {
        return error::out_of_range;
    }
    buf[offset] = static_cast<uint8_t>(val & 0xFFU);
    buf[offset + 1U] = static_cast<uint8_t>((val >> 8U) & 0xFFU);
    buf[offset + 2U] = static_cast<uint8_t>((val >> 16U) & 0xFFU);
    buf[offset + 3U] = static_cast<uint8_t>((val >> 24U) & 0xFFU);
    return error::ok;
}

[[nodiscard]] inline error store_le64(std::span<uint8_t> buf,
                                      std::size_t offset,
                                      uint64_t val) noexcept
{
    if (offset > buf.size() || buf.size() - offset < 8U)
    {
        return error::out_of_range;
    }
    for (std::size_t i = 0; i < 8U; ++i)
    {
        buf[offset + i] = static_cast<uint8_t>((val >> (i * 8U)) & 0xFFU);
    }
    return error::ok;
}

[[nodiscard]] inline error store_be16(std::span<uint8_t> buf,
                                      std::size_t offset,
                                      uint16_t val) noexcept
{
    if (offset > buf.size() || buf.size() - offset < 2U)
    {
        return error::out_of_range;
    }
    buf[offset] = static_cast<uint8_t>((val >> 8U) & 0xFFU);
    buf[offset + 1U] = static_cast<uint8_t>(val & 0xFFU);
    return error::ok;
}

[[nodiscard]] inline error store_be32(std::span<uint8_t> buf,
                                      std::size_t offset,
                                      uint32_t val) noexcept
{
    if (offset > buf.size() || buf.size() - offset < 4U)
    {
        return error::out_of_range;
    }
    buf[offset] = static_cast<uint8_t>((val >> 24U) & 0xFFU);
    buf[offset + 1U] = static_cast<uint8_t>((val >> 16U) & 0xFFU);
    buf[offset + 2U] = static_cast<uint8_t>((val >> 8U) & 0xFFU);
    buf[offset + 3U] = static_cast<uint8_t>(val & 0xFFU);
    return error::ok;
}

[[nodiscard]] inline error store_be64(std::span<uint8_t> buf,
                                      std::size_t offset,
                                      uint64_t val) noexcept
{
    if (offset > buf.size() || buf.size() - offset < 8U)
    {
        return error::out_of_range;
    }
    for (std::size_t i = 0; i < 8U; ++i)
    {
        buf[offset + i] = static_cast<uint8_t>((val >> ((7U - i) * 8U)) & 0xFFU);
    }
    return error::ok;
}

} // namespace atlas::core
