// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file sd_block_device.hpp
/// @brief Block-device adapters bridging native SD and SPI SD protocols to atlas::block::block_device.

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/error.hpp"
#include "atlas/sd/card.hpp"
#include "atlas/sd/spi_card.hpp"

#include <cstdint>
#include <span>

namespace atlas::sd
{

[[nodiscard]] constexpr core::error to_core_error(error err) noexcept
{
    switch (err)
    {
        case error::ok: return core::error::ok;
        case error::timeout: return core::error::timeout;
        case error::crc_fail: return core::error::corrupt_data;
        case error::no_card: return core::error::device_removed;
        case error::unsupported: return core::error::unsupported;
        case error::write_error:
        case error::read_error:
        case error::bus_error: return core::error::io_error;
    }
    return core::error::io_error;
}

/// Caller-owned block_device adapter over native SD (SDIO/SDHCI) card protocol.
class native_sd_block_device final : public block::block_device
{
public:
    native_sd_block_device(host_controller& host, card_state& state) noexcept
        : m_host(host)
        , m_state(state)
    {
    }

    [[nodiscard]] core::error init() noexcept
    {
        return to_core_error(initialize_card(m_host, m_state));
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        return block::block_device_info{
            .sector_count = m_state.info.block_count,
            .sector_size = m_state.info.block_size == 0U ? 512U : m_state.info.block_size,
            .read_only = false,
            .supports_trim = false,
            .has_volatile_write_cache = false,
            .removable = true,
        };
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_state.present;
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba,
                                           uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        if (!m_state.present)
        {
            return core::error::device_removed;
        }
        if (lba > 0xFFFFFFFFULL || count == 0U)
        {
            return count == 0U ? core::error::ok : core::error::out_of_range;
        }
        const uint32_t sec_sz = info().sector_size;
        if (out.size() < static_cast<std::size_t>(count) * static_cast<std::size_t>(sec_sz))
        {
            return core::error::invalid_argument;
        }
        if (count == 1U)
        {
            return to_core_error(
                read_block(m_host, m_state, static_cast<uint32_t>(lba), out.data()));
        }
        return to_core_error(
            read_blocks(m_host, m_state, static_cast<uint32_t>(lba), out.data(), count));
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba,
                                            uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        if (!m_state.present)
        {
            return core::error::device_removed;
        }
        if (lba > 0xFFFFFFFFULL || count == 0U)
        {
            return count == 0U ? core::error::ok : core::error::out_of_range;
        }
        const uint32_t sec_sz = info().sector_size;
        if (data.size() < static_cast<std::size_t>(count) * static_cast<std::size_t>(sec_sz))
        {
            return core::error::invalid_argument;
        }
        if (count == 1U)
        {
            return to_core_error(
                write_block(m_host, m_state, static_cast<uint32_t>(lba), data.data()));
        }
        return to_core_error(
            write_blocks(m_host, m_state, static_cast<uint32_t>(lba), data.data(), count));
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        return m_state.present ? core::error::ok : core::error::device_removed;
    }

private:
    host_controller& m_host;
    card_state& m_state;
};

/// Caller-owned block_device adapter over SPI-mode SD card protocol.
class spi_sd_block_device final : public block::block_device
{
public:
    spi_sd_block_device(spi_host& host, spi_card_state& state) noexcept
        : m_host(host)
        , m_state(state)
    {
    }

    [[nodiscard]] core::error init() noexcept
    {
        return to_core_error(initialize_spi_card(m_host, m_state));
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        return block::block_device_info{
            .sector_count = m_state.info.block_count,
            .sector_size = m_state.info.block_size == 0U ? 512U : m_state.info.block_size,
            .read_only = false,
            .supports_trim = false,
            .has_volatile_write_cache = false,
            .removable = true,
        };
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_state.present;
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba,
                                           uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        if (!m_state.present)
        {
            return core::error::device_removed;
        }
        if (lba > 0xFFFFFFFFULL || count == 0U)
        {
            return count == 0U ? core::error::ok : core::error::out_of_range;
        }
        const uint32_t sec_sz = info().sector_size;
        if (out.size() < static_cast<std::size_t>(count) * static_cast<std::size_t>(sec_sz))
        {
            return core::error::invalid_argument;
        }
        if (count == 1U)
        {
            return to_core_error(
                spi_read_block(m_host, m_state, static_cast<uint32_t>(lba), out.data()));
        }
        return to_core_error(
            spi_read_blocks(m_host, m_state, static_cast<uint32_t>(lba), out.data(), count));
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba,
                                            uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        if (!m_state.present)
        {
            return core::error::device_removed;
        }
        if (lba > 0xFFFFFFFFULL || count == 0U)
        {
            return count == 0U ? core::error::ok : core::error::out_of_range;
        }
        const uint32_t sec_sz = info().sector_size;
        if (data.size() < static_cast<std::size_t>(count) * static_cast<std::size_t>(sec_sz))
        {
            return core::error::invalid_argument;
        }
        if (count == 1U)
        {
            return to_core_error(
                spi_write_block(m_host, m_state, static_cast<uint32_t>(lba), data.data()));
        }
        return to_core_error(
            spi_write_blocks(m_host, m_state, static_cast<uint32_t>(lba), data.data(), count));
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        return m_state.present ? core::error::ok : core::error::device_removed;
    }

private:
    spi_host& m_host;
    spi_card_state& m_state;
};

} // namespace atlas::sd
