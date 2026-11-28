// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// TN1150 volume consistency checks (HfsPlusVolume::check implementation lives in fsck.cpp).

#include "fs/types.hpp"

#include <cstdint>

namespace fs
{
namespace hfsplus
{
// Declared on HfsPlusVolume; this header exists so CMake/docs can name the module.
} // namespace hfsplus
} // namespace fs
