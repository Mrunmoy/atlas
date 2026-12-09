// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

/// @file spi_card_protocol.cpp
/// @brief SPI-mode SD init and single-block R/W (extracted from F407/F207 HAL).

#include "atlas/sd/spi_card.hpp"

namespace atlas::sd
{
namespace
{

constexpr std::uint8_t k_cmd0 = 0;
constexpr std::uint8_t k_cmd8 = 8;
constexpr std::uint8_t k_cmd9 = 9;
constexpr std::uint8_t k_cmd16 = 16;
constexpr std::uint8_t k_cmd17 = 17;
constexpr std::uint8_t k_cmd24 = 24;
constexpr std::uint8_t k_cmd55 = 55;
constexpr std::uint8_t k_cmd58 = 58;
constexpr std::uint8_t k_acmd41 = 41;
constexpr std::uint8_t k_token_data = 0xFE;
constexpr std::uint32_t k_init_retries = 1000;
constexpr std::uint32_t k_ready_retries = 100000;
constexpr std::uint32_t k_token_retries = 200000;

[[nodiscard]] bool wait_not_busy(spi_host& host) noexcept
{
    for (std::uint32_t i = 0; i < k_ready_retries; ++i)
    {
        if (host.transfer(0xFF) == 0xFF)
        {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::uint8_t send_command(spi_host& host, const std::uint8_t cmd,
                                        const std::uint32_t arg, const std::uint8_t crc) noexcept
{
    if (cmd != k_cmd0)
    {
        if (!wait_not_busy(host))
        {
            return 0xFF;
        }
    }

    (void)host.transfer(static_cast<std::uint8_t>(0x40u | cmd));
    (void)host.transfer(static_cast<std::uint8_t>((arg >> 24) & 0xFF));
    (void)host.transfer(static_cast<std::uint8_t>((arg >> 16) & 0xFF));
    (void)host.transfer(static_cast<std::uint8_t>((arg >> 8) & 0xFF));
    (void)host.transfer(static_cast<std::uint8_t>(arg & 0xFF));
    (void)host.transfer(crc);

    for (std::uint32_t i = 0; i < 16; ++i)
    {
        const std::uint8_t r = host.transfer(0xFF);
        if ((r & 0x80u) == 0)
        {
            return r;
        }
    }
    return 0xFF;
}

[[nodiscard]] std::uint32_t block_addr(const spi_card_state& state,
                                       const std::uint32_t block) noexcept
{
    return state.info.high_capacity ? block : (block * 512u);
}

[[nodiscard]] std::uint32_t parse_spi_csd_blocks(const std::uint8_t csd[16]) noexcept
{
    const std::uint8_t structure = static_cast<std::uint8_t>((csd[0] >> 6) & 0x3);
    if (structure == 1)
    {
        const std::uint32_t c_size = (static_cast<std::uint32_t>(csd[7] & 0x3F) << 16) |
                                     (static_cast<std::uint32_t>(csd[8]) << 8) |
                                     static_cast<std::uint32_t>(csd[9]);
        return (c_size + 1u) * 1024u;
    }
    if (structure == 0)
    {
        const std::uint32_t c_size = (static_cast<std::uint32_t>(csd[6] & 0x03) << 10) |
                                     (static_cast<std::uint32_t>(csd[7]) << 2) |
                                     (static_cast<std::uint32_t>(csd[8] >> 6) & 0x03);
        const std::uint32_t c_size_mult = (static_cast<std::uint32_t>(csd[9] & 0x03) << 1) |
                                          (static_cast<std::uint32_t>(csd[10] >> 7) & 0x01);
        const std::uint32_t read_bl_len = static_cast<std::uint32_t>(csd[5] & 0x0F);
        const std::uint32_t mult = 1u << (c_size_mult + 2);
        const std::uint32_t block_len = 1u << read_bl_len;
        const std::uint32_t bytes = (c_size + 1u) * mult * block_len;
        return bytes / 512u;
    }
    return 0;
}

} // namespace

error initialize_spi_card(spi_host& host, spi_card_state& state) noexcept
{
    state = spi_card_state{};

    const error clk_err = host.set_init_clock();
    if (clk_err != error::ok)
    {
        return clk_err;
    }
    host.settle_after_power();

    std::uint8_t r1 = 0xFF;
    bool got_idle = false;
    host.deselect();
    host.idle_clocks(80);

    for (std::uint32_t i = 0; i < k_init_retries; ++i)
    {
        host.select();
        r1 = send_command(host, k_cmd0, 0, 0x95);
        state.last_cmd0_r1 = r1;
        host.deselect();
        host.idle_clocks(8);
        if (r1 == 0x01)
        {
            got_idle = true;
            break;
        }
    }
    if (!got_idle)
    {
        return error::no_card;
    }

    host.select();
    r1 = send_command(host, k_cmd8, 0x1AAu, 0x87);
    if (r1 == 0x05)
    {
        host.deselect();
        host.idle_clocks(8);
        return error::unsupported;
    }
    if (r1 != 0x01)
    {
        host.deselect();
        host.idle_clocks(8);
        return error::timeout;
    }
    std::uint8_t r7[4];
    for (std::uint8_t& b : r7)
    {
        b = host.transfer(0xFF);
    }
    if (r7[2] != 0x01 || r7[3] != 0xAA)
    {
        host.deselect();
        host.idle_clocks(8);
        return error::unsupported;
    }

    bool ready = false;
    for (std::uint32_t i = 0; i < k_init_retries; ++i)
    {
        r1 = send_command(host, k_cmd55, 0, 0x01);
        if ((r1 & 0xFEu) != 0)
        {
            host.deselect();
            host.idle_clocks(8);
            return error::bus_error;
        }
        r1 = send_command(host, k_acmd41, 0x40000000u, 0x01);
        if (r1 == 0x00)
        {
            ready = true;
            break;
        }
        if (r1 != 0x01)
        {
            host.deselect();
            host.idle_clocks(8);
            return error::timeout;
        }
    }
    if (!ready)
    {
        host.deselect();
        host.idle_clocks(8);
        return error::timeout;
    }

    r1 = send_command(host, k_cmd58, 0, 0x01);
    if (r1 != 0x00)
    {
        host.deselect();
        host.idle_clocks(8);
        return error::bus_error;
    }
    std::uint8_t ocr[4];
    for (std::uint8_t& b : ocr)
    {
        b = host.transfer(0xFF);
    }
    const bool high_capacity = (ocr[0] & 0x40u) != 0;

    if (!high_capacity)
    {
        r1 = send_command(host, k_cmd16, 512, 0x01);
        if (r1 != 0x00)
        {
            host.deselect();
            host.idle_clocks(8);
            return error::bus_error;
        }
    }

    host.deselect();
    host.idle_clocks(8);
    const error data_clk = host.set_data_clock();
    if (data_clk != error::ok)
    {
        return data_clk;
    }

    std::uint32_t block_count = 0;
    host.select();
    r1 = send_command(host, k_cmd9, 0, 0x01);
    if (r1 == 0x00)
    {
        bool got_token = false;
        for (std::uint32_t i = 0; i < k_token_retries; ++i)
        {
            const std::uint8_t t = host.transfer(0xFF);
            if (t == k_token_data)
            {
                got_token = true;
                break;
            }
        }
        if (got_token)
        {
            std::uint8_t csd[16];
            for (std::uint8_t& b : csd)
            {
                b = host.transfer(0xFF);
            }
            (void)host.transfer(0xFF);
            (void)host.transfer(0xFF);
            block_count = parse_spi_csd_blocks(csd);
        }
    }
    host.deselect();
    host.idle_clocks(8);

    if (block_count == 0)
    {
        // Same fallback as the prior F407/F207 SPI driver.
        block_count = 1024u * 1024u;
    }

    state.info.rca = 0;
    state.info.block_size = 512;
    state.info.high_capacity = high_capacity;
    state.info.block_count = block_count;
    state.present = true;
    return error::ok;
}

error spi_read_block(spi_host& host, const spi_card_state& state, const std::uint32_t block,
                     std::uint8_t* buf) noexcept
{
    if (!state.present || buf == nullptr)
    {
        return error::no_card;
    }

    host.select();
    const std::uint8_t r1 = send_command(host, k_cmd17, block_addr(state, block), 0x01);
    if (r1 != 0x00)
    {
        host.deselect();
        host.idle_clocks(8);
        return error::read_error;
    }

    bool got_token = false;
    for (std::uint32_t i = 0; i < k_token_retries; ++i)
    {
        const std::uint8_t t = host.transfer(0xFF);
        if (t == k_token_data)
        {
            got_token = true;
            break;
        }
        if (t != 0xFF && (t & 0xE0u) == 0x00)
        {
            host.deselect();
            host.idle_clocks(8);
            return error::read_error;
        }
    }
    if (!got_token)
    {
        host.deselect();
        host.idle_clocks(8);
        return error::timeout;
    }

    for (std::uint32_t i = 0; i < 512; ++i)
    {
        buf[i] = host.transfer(0xFF);
    }
    (void)host.transfer(0xFF);
    (void)host.transfer(0xFF);

    host.deselect();
    host.idle_clocks(8);
    return error::ok;
}

error spi_write_block(spi_host& host, const spi_card_state& state, const std::uint32_t block,
                      const std::uint8_t* buf) noexcept
{
    if (!state.present || buf == nullptr)
    {
        return error::no_card;
    }

    host.select();
    const std::uint8_t r1 = send_command(host, k_cmd24, block_addr(state, block), 0x01);
    if (r1 != 0x00)
    {
        host.deselect();
        host.idle_clocks(8);
        return error::write_error;
    }

    (void)host.transfer(k_token_data);
    for (std::uint32_t i = 0; i < 512; ++i)
    {
        (void)host.transfer(buf[i]);
    }
    (void)host.transfer(0xFF);
    (void)host.transfer(0xFF);

    const std::uint8_t resp = host.transfer(0xFF);
    if ((resp & 0x1Fu) != 0x05u)
    {
        host.deselect();
        host.idle_clocks(8);
        return error::write_error;
    }

    if (!wait_not_busy(host))
    {
        host.deselect();
        host.idle_clocks(8);
        return error::timeout;
    }

    host.deselect();
    host.idle_clocks(8);
    return error::ok;
}

error spi_read_blocks(spi_host& host, const spi_card_state& state, const std::uint32_t block,
                      std::uint8_t* buf, const std::uint32_t count) noexcept
{
    if (count == 0)
    {
        return error::ok;
    }
    if (buf == nullptr)
    {
        return error::read_error;
    }
    for (std::uint32_t i = 0; i < count; ++i)
    {
        const error err = spi_read_block(host, state, block + i, buf + (i * 512u));
        if (err != error::ok)
        {
            return err;
        }
    }
    return error::ok;
}

error spi_write_blocks(spi_host& host, const spi_card_state& state, const std::uint32_t block,
                       const std::uint8_t* buf, const std::uint32_t count) noexcept
{
    if (count == 0)
    {
        return error::ok;
    }
    if (buf == nullptr)
    {
        return error::write_error;
    }
    for (std::uint32_t i = 0; i < count; ++i)
    {
        const error err = spi_write_block(host, state, block + i, buf + (i * 512u));
        if (err != error::ok)
        {
            return err;
        }
    }
    return error::ok;
}

} // namespace atlas::sd
