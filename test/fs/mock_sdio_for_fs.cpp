// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

// Mock SDIO implementation for fs tests (crash_dump_storage).
// This replaces hal/src/stm32f407zgt6/sdio.cpp for the fs test binary.

#include "hal/sdio.hpp"

#include <cstring>
#include <vector>

// ── file-local ───────────────────────────────────────────────
namespace
{
namespace
{
constexpr std::uint32_t k_sector_size = 512;
constexpr std::uint32_t k_mock_sectors = 4096;
} // namespace

std::vector<std::uint8_t>& disk_storage()
{
    static std::vector<std::uint8_t> storage(k_mock_sectors * k_sector_size, 0);
    return storage;
}

bool g_init_done = false;
std::int32_t g_read_error_at = -1;
std::int32_t g_write_error_at = -1;
::elysium::hal::sdio_transfer_mode g_mode = ::elysium::hal::sdio_transfer_mode::poll;
std::uint32_t g_dma_fallback = 0;
} // namespace

namespace elysium
{
namespace test
{
void set_mock_sdio_read_error_at(std::int32_t block)
{
    g_read_error_at = block;
}

void set_mock_sdio_write_error_at(std::int32_t block)
{
    g_write_error_at = block;
}
} // namespace test
} // namespace elysium

namespace elysium
{
namespace hal
{
sdio_error sdio_init()
{
    disk_storage().assign(k_mock_sectors * k_sector_size, 0);
    g_init_done = true;
    g_read_error_at = -1;
    g_write_error_at = -1;
    return sdio_error::ok;
}

sdio_error sdio_read_block(std::uint32_t block, std::uint8_t* buf)
{
    if (!g_init_done || block >= k_mock_sectors || buf == nullptr ||
        static_cast<std::int32_t>(block) == g_read_error_at)
    {
        return sdio_error::read_error;
    }
    std::memcpy(buf, disk_storage().data() + block * k_sector_size, k_sector_size);
    return sdio_error::ok;
}

sdio_error sdio_write_block(std::uint32_t block, const std::uint8_t* buf)
{
    if (!g_init_done || block >= k_mock_sectors || buf == nullptr ||
        static_cast<std::int32_t>(block) == g_write_error_at)
    {
        return sdio_error::write_error;
    }
    std::memcpy(disk_storage().data() + block * k_sector_size, buf, k_sector_size);
    return sdio_error::ok;
}

sdio_error sdio_read_blocks(std::uint32_t block, std::uint8_t* buf, std::uint32_t count)
{
    if (buf == nullptr && count > 0)
    {
        return sdio_error::read_error;
    }

    for (std::uint32_t i = 0; i < count; ++i)
    {
        sdio_error err = sdio_read_block(block + i, buf + i * k_sector_size);
        if (err != sdio_error::ok)
        {
            return err;
        }
    }
    return sdio_error::ok;
}

sdio_error sdio_write_blocks(std::uint32_t block, const std::uint8_t* buf, std::uint32_t count)
{
    if (buf == nullptr && count > 0)
    {
        return sdio_error::write_error;
    }

    for (std::uint32_t i = 0; i < count; ++i)
    {
        sdio_error err = sdio_write_block(block + i, buf + i * k_sector_size);
        if (err != sdio_error::ok)
        {
            return err;
        }
    }
    return sdio_error::ok;
}

sdio_error sdio_get_card_info(sdio_card_info& info)
{
    info.rca = 0x1234;
    info.block_count = k_mock_sectors;
    info.block_size = k_sector_size;
    info.high_capacity = true;
    return sdio_error::ok;
}

bool sdio_is_card_present()
{
    return true;
}

void sdio_set_transfer_mode(sdio_transfer_mode mode)
{
    g_mode = mode;
}

sdio_transfer_mode sdio_get_transfer_mode()
{
    return g_mode;
}

std::uint32_t sdio_dma_fallback_count()
{
    return g_dma_fallback;
}

} // namespace hal
} // namespace elysium

#include "hal/sd_spi.hpp"

namespace elysium
{
namespace hal
{
sdio_error sd_spi_init()
{
    return sdio_init();
}

sdio_error sd_spi_read_block(std::uint32_t block, std::uint8_t* buf)
{
    return sdio_read_block(block, buf);
}

sdio_error sd_spi_write_block(std::uint32_t block, const std::uint8_t* buf)
{
    return sdio_write_block(block, buf);
}

sdio_error sd_spi_read_blocks(std::uint32_t block, std::uint8_t* buf, std::uint32_t count)
{
    return sdio_read_blocks(block, buf, count);
}

sdio_error sd_spi_write_blocks(std::uint32_t block, const std::uint8_t* buf, std::uint32_t count)
{
    return sdio_write_blocks(block, buf, count);
}

sdio_error sd_spi_get_card_info(sdio_card_info& info)
{
    return sdio_get_card_info(info);
}

bool sd_spi_is_card_present()
{
    return sdio_is_card_present();
}

std::uint8_t sd_spi_debug_last_cmd0_r1()
{
    return 0x01;
}

} // namespace hal
} // namespace elysium
