#pragma once

// Apple HFS+/APFS transparent compression attribute (`com.apple.decmpfs`).
// Codecs: type 1; type 3 zlib (+ 0xFF stored); type 4 zlib resource fork;
// type 7 LZVN inline (+ 0x06 stored); type 8 LZVN resource fork;
// type 11 LZFSE inline; type 12 LZFSE resource fork.
// Uncompressed size is capped at kDecmpfsMaxUncompressed (CCM budget).

#include "fs/Types.h"

#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        static constexpr const char *kDecmpfsXattrName = "com.apple.decmpfs";
        static constexpr const char *kAclSecurityXattrName = "com.apple.system.Security";

        // On-disk magic is LE `cmpf` (bytes `66 70 6d 63` / ASCII "fpmc").
        static constexpr std::uint32_t kDecmpfsMagic = 0x636d7066u;
        static constexpr std::uint32_t kDecmpfsHeaderSize = 16;
        static constexpr std::uint32_t kDecmpfsTypeUncompressedInline = 1;
        static constexpr std::uint32_t kDecmpfsTypeZlibInline = 3;
        static constexpr std::uint32_t kDecmpfsTypeZlibResource = 4;
        static constexpr std::uint32_t kDecmpfsTypeLzvnInline = 7;
        static constexpr std::uint32_t kDecmpfsTypeLzvnResource = 8;
        static constexpr std::uint32_t kDecmpfsTypeLzfseInline = 11;
        static constexpr std::uint32_t kDecmpfsTypeLzfseResource = 12;
        static constexpr std::uint8_t kDecmpfsStoredMarker = 0xFFu;
        static constexpr std::uint8_t kDecmpfsLzvnStoredMarker = 0x06u;
        // Per Apple chunk size for resource-fork compressed files.
        static constexpr std::uint32_t kDecmpfsChunkSize = 65536u;
        // Max logical size we expand into the volume cache (CCM / host BSS).
        // Fits in remaining .fatfs_buf after LZFSE/B-tree scratch and the Hot
        // Files node buffer (STM32F4 CCM is 64 KiB). F207 (no CCM) overrides
        // via MSOS_DECMPFS_MAX_UNCOMPRESSED.
#ifndef MSOS_DECMPFS_MAX_UNCOMPRESSED
#define MSOS_DECMPFS_MAX_UNCOMPRESSED 8192
#endif
        static constexpr std::uint32_t kDecmpfsMaxUncompressed =
            static_cast<std::uint32_t>(MSOS_DECMPFS_MAX_UNCOMPRESSED);
        static constexpr std::uint8_t kUfCompressed = 0x20;

        struct DecmpfsHeader
        {
            std::uint32_t magic = 0;
            std::uint32_t compressionType = 0;
            std::uint64_t uncompressedSize = 0;
        };

        [[nodiscard]] std::int32_t parseDecmpfsHeader(const std::uint8_t *attr,
                                                      std::uint32_t attrLen, DecmpfsHeader &out);

        [[nodiscard]] bool decmpfsTypeIsResource(std::uint32_t compressionType);
        [[nodiscard]] bool decmpfsTypeIsInline(std::uint32_t compressionType);

        // Decompress inline payload (types 1/3/7/11) into `out`.
        [[nodiscard]] std::int32_t decompressDecmpfsInline(const std::uint8_t *attr,
                                                           std::uint32_t attrLen, std::uint8_t *out,
                                                           std::uint32_t outMax);

        // Decompress resource-fork payload (types 4/8/12) into `out`.
        [[nodiscard]] std::int32_t
        decompressDecmpfsResource(std::uint32_t compressionType, std::uint64_t uncompressedSize,
                                  const std::uint8_t *rsrc, std::uint32_t rsrcLen,
                                  std::uint8_t *out, std::uint32_t outMax);

        [[nodiscard]] std::int32_t encodeDecmpfsType1(const std::uint8_t *payload,
                                                      std::uint32_t payloadLen, std::uint8_t *out,
                                                      std::uint32_t outMax, std::uint32_t &outLen);

        [[nodiscard]] std::int32_t encodeDecmpfsType3Stored(const std::uint8_t *payload,
                                                            std::uint32_t payloadLen,
                                                            std::uint8_t *out, std::uint32_t outMax,
                                                            std::uint32_t &outLen);

        // Header-only attribute for resource-fork compression types.
        [[nodiscard]] std::int32_t
        encodeDecmpfsResourceHeader(std::uint32_t compressionType, std::uint64_t uncompressedSize,
                                    std::uint8_t *out, std::uint32_t outMax, std::uint32_t &outLen);

    }  // namespace hfsplus
}  // namespace fs
