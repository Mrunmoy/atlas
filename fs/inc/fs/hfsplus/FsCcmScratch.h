#pragma once

#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        // Shared CCM arena (.fatfs_buf on STM32F4). B-tree split uses the first
        // kMaxNodeSize bytes; LZFSE decode reuses the whole buffer only while
        // no split is in progress (decode runs after catalog/attr lookups).
        static constexpr std::uint32_t kFsCcmScratchSize = 48000;
        extern std::uint8_t g_fsCcmScratch[kFsCcmScratchSize];
    }
}
