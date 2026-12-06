// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file fatfs_diskio_bridge.hpp
/// @brief Bridges ChaN FatFs diskio C callbacks to an atlas::block::block_device.

#pragma once

#include "atlas/block/block_device.hpp"

namespace atlas::integrations
{

void set_fatfs_block_device(block::block_device* dev) noexcept;

} // namespace atlas::integrations
