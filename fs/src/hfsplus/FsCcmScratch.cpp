#include "fs/hfsplus/FsCcmScratch.h"

namespace fs
{
    namespace hfsplus
    {
        alignas(8) std::uint8_t g_fsCcmScratch[kFsCcmScratchSize]
            __attribute__((section(".fatfs_buf"), used));
    }
}
