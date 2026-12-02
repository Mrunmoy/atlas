// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

/// @file card_protocol.cpp
/// @brief SD 2.0 card init and block I/O sequencing (SD Physical Layer Simplified Spec v2.0).

#include "elysium/sd/card.hpp"

#include "elysium/sd/csd.hpp"

namespace elysium::sd
{
namespace
{

constexpr std::uint8_t k_cmd0 = 0;
constexpr std::uint8_t k_cmd2 = 2;
constexpr std::uint8_t k_cmd3 = 3;
constexpr std::uint8_t k_cmd7 = 7;
constexpr std::uint8_t k_cmd8 = 8;
constexpr std::uint8_t k_cmd9 = 9;
constexpr std::uint8_t k_cmd12 = 12;
constexpr std::uint8_t k_cmd13 = 13;
constexpr std::uint8_t k_cmd16 = 16;
constexpr std::uint8_t k_cmd17 = 17;
constexpr std::uint8_t k_cmd18 = 18;
constexpr std::uint8_t k_cmd24 = 24;
constexpr std::uint8_t k_cmd25 = 25;
constexpr std::uint8_t k_cmd55 = 55;
constexpr std::uint8_t k_acmd41 = 41;

// Matches the proven F407 host polling budget (not a wall-clock ms timeout).
constexpr std::uint32_t k_cmd_timeout = 500000;

[[nodiscard]] std::uint32_t block_to_addr(const card_state& state, const std::uint32_t block) noexcept
{
    if (state.info.high_capacity)
    {
        return block;
    }
    return block * 512u;
}

[[nodiscard]] error send_app_command(host_controller& host, const std::uint32_t rca,
                                          const std::uint8_t acmd_index, const std::uint32_t arg,
                                          const response_type resp) noexcept
{
    const error err = host.send_command(k_cmd55, rca << 16, response_type::short_r);
    if (err != error::ok)
    {
        return err;
    }
    return host.send_command(acmd_index, arg, resp);
}

/// @brief Poll CMD13 until CURRENT_STATE == Tran (4) or an R1 error bit is set.
[[nodiscard]] error wait_card_ready(host_controller& host, const card_state& state) noexcept
{
    for (std::uint32_t attempt = 0; attempt < k_cmd_timeout; ++attempt)
    {
        const error err =
            host.send_command(k_cmd13, state.info.rca << 16, response_type::short_r);
        if (err != error::ok)
        {
            return err;
        }

        const std::uint32_t r1 = host.response(0);
        const std::uint32_t card_state_bits = (r1 >> 9) & 0xFu;
        if (card_state_bits == 4u)
        {
            return error::ok;
        }
        // Same R1 error mask as the prior F407 monolithic driver.
        if ((r1 & 0xFDF98008u) != 0u)
        {
            return error::bus_error;
        }
    }
    return error::timeout;
}

} // namespace

error initialize_card(host_controller& host, card_state& state) noexcept
{
    state = card_state{};

    // CMD0 GO_IDLE_STATE — SD PLS §4.2.1 / §4.7.4
    error err = host.send_command(k_cmd0, 0, response_type::none);
    if (err != error::ok)
    {
        return err;
    }
    // CMD8 SEND_IF_COND — voltage check; expect R7 echo of check pattern 0x1AA.
    err = host.send_command(k_cmd8, 0x000001AAu, response_type::short_r);
    if (err != error::ok)
    {
        return error::unsupported;
    }
    if ((host.response(0) & 0xFFFu) != 0x1AAu)
    {
        return error::unsupported;
    }
    // ACMD41 SD_SEND_OP_COND — HCS=1, 3.2–3.4 V window (proven F407 arg).
    constexpr std::uint32_t k_acmd41_arg = 0x40300000u;
    bool card_ready = false;
    bool high_capacity = false;
    for (std::uint32_t attempt = 0; attempt < 1000u; ++attempt)
    {
        err = send_app_command(host, 0, k_acmd41, k_acmd41_arg, response_type::r3);
        if (err != error::ok)
        {
            return err;
        }
        const std::uint32_t ocr = host.response(0);
        if ((ocr & (1u << 31)) != 0u)
        {
            card_ready = true;
            high_capacity = (ocr & (1u << 30)) != 0u;
            break;
        }
    }
    if (!card_ready)
    {
        return error::timeout;
    }
    err = host.send_command(k_cmd2, 0, response_type::long_r);
    if (err != error::ok)
    {
        return err;
    }

    err = host.send_command(k_cmd3, 0, response_type::short_r);
    if (err != error::ok)
    {
        return err;
    }
    const std::uint32_t rca = (host.response(0) >> 16) & 0xFFFFu;
    err = host.send_command(k_cmd9, rca << 16, response_type::long_r);
    if (err != error::ok)
    {
        return err;
    }
    const std::uint32_t csd[4] = {host.response(0), host.response(1), host.response(2),
                                  host.response(3)};
    std::uint32_t block_count = 0;
    if (!parse_csd_capacity(csd, high_capacity, &block_count))
    {
        return error::unsupported;
    }

    err = host.send_command(k_cmd7, rca << 16, response_type::short_r);
    if (err != error::ok)
    {
        return err;
    }

    // F407 board keeps 1-bit data bus (4-bit DCRCFAIL on this hardware).
    err = host.set_data_clock();
    if (err != error::ok)
    {
        return err;
    }

    if (!high_capacity)
    {
        err = host.send_command(k_cmd16, 512u, response_type::short_r);
        if (err != error::ok)
        {
            return err;
        }
    }

    state.info.rca = rca;
    state.info.block_size = 512u;
    state.info.high_capacity = high_capacity;
    state.info.block_count = block_count;
    state.present = true;
    return error::ok;
}

error read_block(host_controller& host, const card_state& state, const std::uint32_t block,
                      std::uint8_t* buf) noexcept
{
    if (!state.present || buf == nullptr)
    {
        return error::no_card;
    }

    host.abort_transfer();
    error err = host.begin_read_transfer(512u);
    if (err != error::ok)
    {
        host.abort_transfer();
        return err;
    }

    err = host.send_command(k_cmd17, block_to_addr(state, block), response_type::short_r);
    if (err != error::ok)
    {
        host.abort_transfer();
        return err;
    }

    err = host.complete_read_transfer(buf, 1u);
    if (err != error::ok)
    {
        return err;
    }
    host.finish_transfer();
    return error::ok;
}

error write_block(host_controller& host, const card_state& state, const std::uint32_t block,
                       const std::uint8_t* buf) noexcept
{
    if (!state.present || buf == nullptr)
    {
        return error::no_card;
    }

    // Arm before CMD24 (H7 CMDTRANS / shared host seam; same shape as reads).
    host.abort_transfer();
    error err = host.begin_write_transfer(512u);
    if (err != error::ok)
    {
        host.abort_transfer();
        return err;
    }

    err = host.send_command(k_cmd24, block_to_addr(state, block), response_type::short_r);
    if (err != error::ok)
    {
        host.abort_transfer();
        return err;
    }

    err = host.complete_write_transfer(buf, 1u);
    if (err != error::ok)
    {
        return err;
    }
    host.finish_transfer();
    return wait_card_ready(host, state);
}

error read_blocks(host_controller& host, const card_state& state, const std::uint32_t block,
                       std::uint8_t* buf, const std::uint32_t count) noexcept
{
    if (!state.present || buf == nullptr)
    {
        return error::no_card;
    }
    if (count == 0u)
    {
        return error::ok;
    }

    host.abort_transfer();
    error err = host.begin_read_transfer(512u * count);
    if (err != error::ok)
    {
        host.abort_transfer();
        return err;
    }

    err = host.send_command(k_cmd18, block_to_addr(state, block), response_type::short_r);
    if (err != error::ok)
    {
        host.abort_transfer();
        return err;
    }

    err = host.complete_read_transfer(buf, count);
    if (err != error::ok)
    {
        (void)host.send_command(k_cmd12, 0, response_type::short_r);
        return err;
    }

    (void)host.send_command(k_cmd12, 0, response_type::short_r);
    host.finish_transfer();
    return wait_card_ready(host, state);
}

error write_blocks(host_controller& host, const card_state& state, const std::uint32_t block,
                        const std::uint8_t* buf, const std::uint32_t count) noexcept
{
    if (!state.present || buf == nullptr)
    {
        return error::no_card;
    }
    if (count == 0u)
    {
        return error::ok;
    }

    host.abort_transfer();
    error err = host.begin_write_transfer(512u * count);
    if (err != error::ok)
    {
        host.abort_transfer();
        return err;
    }

    err = host.send_command(k_cmd25, block_to_addr(state, block), response_type::short_r);
    if (err != error::ok)
    {
        host.abort_transfer();
        return err;
    }

    err = host.complete_write_transfer(buf, count);
    if (err != error::ok)
    {
        (void)host.send_command(k_cmd12, 0, response_type::short_r);
        return err;
    }

    (void)host.send_command(k_cmd12, 0, response_type::short_r);
    host.finish_transfer();
    return wait_card_ready(host, state);
}

} // namespace elysium::sd
