// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/core/crc.hpp"

namespace atlas::core
{

namespace
{

constexpr uint32_t k_crc32_ieee_poly = 0xEDB88320U;
constexpr uint32_t k_crc32c_poly = 0x82F63B78U;
constexpr uint16_t k_crc16_ccitt_poly = 0x1021U;

} // namespace

uint32_t crc32_ieee_update(uint32_t crc, std::span<const uint8_t> data) noexcept
{
    uint32_t state = ~crc;
    for (uint8_t byte : data)
    {
        state ^= static_cast<uint32_t>(byte);
        for (uint8_t bit = 0; bit < 8U; ++bit)
        {
            const uint32_t mask = static_cast<uint32_t>(-(static_cast<int32_t>(state & 1U)));
            state = (state >> 1U) ^ (k_crc32_ieee_poly & mask);
        }
    }
    return ~state;
}

uint32_t crc32_ieee(std::span<const uint8_t> data) noexcept
{
    return crc32_ieee_update(0U, data);
}

uint32_t crc32c_update(uint32_t crc, std::span<const uint8_t> data) noexcept
{
    uint32_t state = ~crc;
    for (uint8_t byte : data)
    {
        state ^= static_cast<uint32_t>(byte);
        for (uint8_t bit = 0; bit < 8U; ++bit)
        {
            const uint32_t mask = static_cast<uint32_t>(-(static_cast<int32_t>(state & 1U)));
            state = (state >> 1U) ^ (k_crc32c_poly & mask);
        }
    }
    return ~state;
}

uint32_t crc32c(std::span<const uint8_t> data) noexcept
{
    return crc32c_update(0U, data);
}

uint8_t crc7_sd(std::span<const uint8_t> data) noexcept
{
    // SD-PHYS §4.5: G(x) = x^7 + x^3 + 1 (0x09), returned shifted left by 1 with stop bit 1.
    uint8_t crc = 0U;
    for (uint8_t byte : data)
    {
        for (int bit = 7; bit >= 0; --bit)
        {
            crc = static_cast<uint8_t>(crc << 1U);
            const uint8_t in_bit = static_cast<uint8_t>(
                (static_cast<unsigned>(byte) >> static_cast<unsigned>(bit)) & 1U);
            if (((in_bit ^ ((crc >> 7U) & 1U)) != 0U))
            {
                crc ^= 0x09U;
            }
        }
    }
    return static_cast<uint8_t>(((crc & 0x7FU) << 1U) | 1U);
}

uint16_t crc16_ccitt(std::span<const uint8_t> data) noexcept
{
    uint16_t crc = 0U;
    for (uint8_t byte : data)
    {
        crc = static_cast<uint16_t>(crc ^ (static_cast<uint16_t>(byte) << 8U));
        for (uint8_t bit = 0; bit < 8U; ++bit)
        {
            if ((crc & 0x8000U) != 0U)
            {
                crc = static_cast<uint16_t>((crc << 1U) ^ k_crc16_ccitt_poly);
            }
            else
            {
                crc = static_cast<uint16_t>(crc << 1U);
            }
        }
    }
    return crc;
}

} // namespace atlas::core
