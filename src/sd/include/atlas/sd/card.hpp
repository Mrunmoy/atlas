// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file card.hpp
/// @brief Portable SD card protocol over @ref host_controller.

#include "atlas/sd/host_controller.hpp"
#include "atlas/sd/types.hpp"

#include <cstdint>

namespace atlas::sd
{

/// @brief Runtime card identity filled by @ref initialize_card.
struct card_state
{
    card_info info{};
    bool present = false;
};

/// @brief Run SD 2.0 identification and select (CMD0…CMD16 as applicable).
/// @note Host must already be powered with an identification clock (≤400 kHz).
[[nodiscard]] error initialize_card(host_controller& host, card_state& state) noexcept;

/// @brief READ_SINGLE_BLOCK (CMD17).
[[nodiscard]] error read_block(host_controller& host, const card_state& state, std::uint32_t block,
                               std::uint8_t* buf) noexcept;

/// @brief WRITE_BLOCK (CMD24) then wait for Transfer state.
[[nodiscard]] error write_block(host_controller& host, const card_state& state, std::uint32_t block,
                                const std::uint8_t* buf) noexcept;

/// @brief READ_MULTIPLE_BLOCK (CMD18) + STOP_TRANSMISSION (CMD12).
[[nodiscard]] error read_blocks(host_controller& host, const card_state& state, std::uint32_t block,
                                std::uint8_t* buf, std::uint32_t count) noexcept;

/// @brief WRITE_MULTIPLE_BLOCK (CMD25) + STOP_TRANSMISSION (CMD12).
[[nodiscard]] error write_blocks(host_controller& host, const card_state& state,
                                 std::uint32_t block, const std::uint8_t* buf,
                                 std::uint32_t count) noexcept;

} // namespace atlas::sd
