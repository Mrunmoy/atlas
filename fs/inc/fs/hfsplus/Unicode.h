#pragma once

// UTF-8 <-> UTF-16 helpers with Apple HFS+ NFD subset + FastUnicodeCompare fold.
// Flash-resident tables; static scratch for normalize. No heap.
// Thread safety: FS layer serializes access (shared NFD scratch).

#include "fs/hfsplus/OnDisk.h"

#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        class UnicodeConverter
        {
        public:
            // Returns UTF-16 length, or 0 on failure. out holds host-endian code units
            // (catalog encode stores them big-endian on disk).
            static std::uint16_t utf8ToUtf16Be(const char *utf8, std::uint16_t *outBe,
                                               std::uint16_t maxUnits);

            // UTF-8 -> UTF-16 -> HFS+ NFD (subset). Rejects results longer than maxUnits.
            static std::uint16_t utf8ToHfsPlusUtf16(const char *utf8, std::uint16_t *out,
                                                    std::uint16_t maxUnits);

            // Canonical decompose + reorder (HFS+ subset). Returns length or 0 on failure.
            static std::uint16_t toHfsPlusNfd(const std::uint16_t *in, std::uint16_t inLen,
                                              std::uint16_t *out, std::uint16_t maxOut);

            // Returns bytes written excluding NUL, or negative error.
            static std::int32_t utf16BeToUtf8(const std::uint16_t *inBe, std::uint16_t units,
                                              char *out, std::uint32_t outMax);

            // Case-insensitive compare using FastUnicodeCompare-style fold.
            static int compareUtf16Be(const std::uint16_t *a, std::uint16_t aLen,
                                      const std::uint16_t *b, std::uint16_t bLen,
                                      bool caseSensitive);

            // Apple-style case fold for HFS+ case-insensitive volumes (ASCII + Latin-1).
            static std::uint16_t caseFold(std::uint16_t cu);
        };

    }  // namespace hfsplus
}  // namespace fs
