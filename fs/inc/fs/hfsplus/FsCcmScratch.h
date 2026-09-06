#pragma once

#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        // Shared FS scratch arena (.fatfs_buf on STM32F4 CCM; SRAM elsewhere).
        // B-tree split uses the first kMaxNodeSize bytes; LZFSE decode needs
        // ~47 KiB and is only practical on targets with CCM (F407).
#ifndef MSOS_FS_CCM_SCRATCH_SIZE
#define MSOS_FS_CCM_SCRATCH_SIZE 48000
#endif
        static constexpr std::uint32_t kFsCcmScratchSize =
            static_cast<std::uint32_t>(MSOS_FS_CCM_SCRATCH_SIZE);
        extern std::uint8_t g_fsCcmScratch[kFsCcmScratchSize];
    }
}
