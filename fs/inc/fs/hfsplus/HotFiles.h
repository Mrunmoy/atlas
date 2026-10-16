#pragma once

// Hot Files B-tree helpers (TN1150 / Apple HotFileKey + HotFilesInfo).

#include "fs/Types.h"
#include "fs/hfsplus/OnDisk.h"

#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        // Encode HotFileKey bytes after the B-tree keyLength field.
        void encodeHotFileKey(std::uint8_t forkType, std::uint32_t temperature,
                              std::uint32_t fileId, std::uint8_t *out10);

        int hotFileKeyCompare(const std::uint8_t *a, std::uint16_t aLen, const std::uint8_t *b,
                              std::uint16_t bLen, void *ctx);

        void encodeHotFilesInfo(const HotFilesInfo &info, std::uint8_t *out32);
        void decodeHotFilesInfo(const std::uint8_t *in32, HotFilesInfo &out);

    }  // namespace hfsplus
}  // namespace fs
