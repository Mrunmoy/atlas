// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file fsck.hpp
/// @brief HFS+ volume consistency check.

// TN1150 volume consistency checks (hfs_plus_volume::check implementation lives in fsck.cpp).

#include "fs/types.hpp"

#include <cstdint>

namespace elysium
{
namespace fs
{
// ── module ───────────────────────────────────────────────────
namespace hfsplus
{
// Declared on hfs_plus_volume; this header exists so CMake/docs can name the module.
} // namespace hfsplus
} // namespace fs
} // namespace elysium
