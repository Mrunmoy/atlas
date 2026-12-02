// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file types.hpp
/// @brief Portable SD protocol status and card identity (no HAL / kernel).

#include <cstdint>

namespace elysium::sd
{

/// @brief Protocol / transfer status (numeric values match historical HAL sdio_error).
enum class error : std::int32_t
{
    ok = 0,
    timeout = -1,
    crc_fail = -2,
    no_card = -3,
    unsupported = -4,
    write_error = -5,
    read_error = -6,
    bus_error = -7,
};

/// @brief Card capacity and addressing mode discovered during identification.
struct card_info
{
    std::uint32_t rca = 0;
    std::uint32_t block_count = 0;
    std::uint32_t block_size = 0;
    bool high_capacity = false;
};

} // namespace elysium::sd
