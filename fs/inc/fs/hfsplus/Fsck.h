#pragma once

// TN1150 volume consistency checks (HfsPlusVolume::check implementation lives in Fsck.cpp).

#include "fs/Types.h"

#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        // Declared on HfsPlusVolume; this header exists so CMake/docs can name the module.
    }  // namespace hfsplus
}  // namespace fs
