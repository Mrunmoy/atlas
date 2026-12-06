// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file fatfs_diskio_bridge.cpp
/// @brief ChaN FatFs diskio C callbacks backed by atlas::block::block_device.

#include "fatfs_diskio_bridge.hpp"

extern "C" {
#include "ff.h"
#include "diskio.h"
}

#include <cstdint>
#include <span>

namespace
{
atlas::block::block_device* g_dev = nullptr;
} // namespace

namespace atlas::integrations
{

void set_fatfs_block_device(block::block_device* dev) noexcept
{
    g_dev = dev;
}

} // namespace atlas::integrations

extern "C" {

DSTATUS disk_status(BYTE pdrv)
{
    return (pdrv == 0U && g_dev != nullptr) ? 0U : STA_NOINIT;
}

DSTATUS disk_initialize(BYTE pdrv)
{
    return disk_status(pdrv);
}

DRESULT disk_read(BYTE pdrv, BYTE* buff, LBA_t sector, UINT count)
{
    if (pdrv != 0U || g_dev == nullptr || buff == nullptr)
    {
        return RES_PARERR;
    }
    const auto info = g_dev->info();
    const auto err = g_dev->read_sectors(static_cast<uint64_t>(sector),
                                         static_cast<uint32_t>(count),
                                         std::span<uint8_t>(buff, static_cast<size_t>(count) * info.sector_size));
    return (err == atlas::core::error::ok) ? RES_OK : RES_ERROR;
}

DRESULT disk_write(BYTE pdrv, const BYTE* buff, LBA_t sector, UINT count)
{
    if (pdrv != 0U || g_dev == nullptr || buff == nullptr)
    {
        return RES_PARERR;
    }
    const auto info = g_dev->info();
    const auto err = g_dev->write_sectors(static_cast<uint64_t>(sector),
                                          static_cast<uint32_t>(count),
                                          std::span<const uint8_t>(buff, static_cast<size_t>(count) * info.sector_size));
    return (err == atlas::core::error::ok) ? RES_OK : RES_ERROR;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void* buff)
{
    if (pdrv != 0U || g_dev == nullptr)
    {
        return RES_PARERR;
    }
    const auto info = g_dev->info();
    switch (cmd)
    {
        case CTRL_SYNC:
            return (g_dev->sync() == atlas::core::error::ok) ? RES_OK : RES_ERROR;
        case GET_SECTOR_COUNT:
            *static_cast<LBA_t*>(buff) = static_cast<LBA_t>(info.sector_count);
            return RES_OK;
        case GET_SECTOR_SIZE:
            *static_cast<WORD*>(buff) = static_cast<WORD>(info.sector_size);
            return RES_OK;
        case GET_BLOCK_SIZE:
            *static_cast<DWORD*>(buff) = 1U;
            return RES_OK;
        default:
            return RES_PARERR;
    }
}

} // extern "C"
