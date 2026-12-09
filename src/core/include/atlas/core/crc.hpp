// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file crc.hpp
/// @brief Storage checksum primitives (CRC32 IEEE 802.3, CRC32C Castagnoli, SD CRC7/CRC16).

#pragma once

#include <cstdint>
#include <span>

namespace atlas::core
{

/// Compute IEEE 802.3 CRC32 (polynomial 0xEDB88320, used by UEFI GPT and HFS+).
[[nodiscard]] uint32_t crc32_ieee_update(uint32_t crc, std::span<const uint8_t> data) noexcept;
[[nodiscard]] uint32_t crc32_ieee(std::span<const uint8_t> data) noexcept;

/// Compute Castagnoli CRC32C (polynomial 0x82F63B78, used by LittleFS and storage metadata).
[[nodiscard]] uint32_t crc32c_update(uint32_t crc, std::span<const uint8_t> data) noexcept;
[[nodiscard]] uint32_t crc32c(std::span<const uint8_t> data) noexcept;

/// Compute SD command CRC7 (SD-PHYS §4.5, polynomial x^7 + x^3 + 1), returned in bits [7:1] with
/// stop bit 1.
[[nodiscard]] uint8_t crc7_sd(std::span<const uint8_t> data) noexcept;

/// Compute CRC16-CCITT (polynomial 0x1021, init 0, used by SD data blocks).
[[nodiscard]] uint16_t crc16_ccitt(std::span<const uint8_t> data) noexcept;

} // namespace atlas::core
