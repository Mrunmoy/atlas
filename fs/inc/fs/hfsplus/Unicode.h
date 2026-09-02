#pragma once

// UTF-8 <-> UTF-16BE helpers with Apple HFS+ NFD-variant rules (subset).
// Static scratch only; no heap.

#include "fs/hfsplus/OnDisk.h"

#include <array>
#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        class UnicodeConverter
        {
        public:
            // Returns UTF-16 length, or 0 on failure. out holds big-endian code units.
            static std::uint16_t utf8ToUtf16Be(const char *utf8, std::uint16_t *outBe,
                                               std::uint16_t maxUnits);

            // Returns bytes written excluding NUL, or negative error.
            static std::int32_t utf16BeToUtf8(const std::uint16_t *inBe, std::uint16_t units,
                                              char *out, std::uint32_t outMax);

            // Case-insensitive compare of two UTF-16BE strings (ASCII fold + binary).
            static int compareUtf16Be(const std::uint16_t *a, std::uint16_t aLen,
                                      const std::uint16_t *b, std::uint16_t bLen,
                                      bool caseSensitive);

            // HFS+ fold: uppercase ASCII a-z only for case-insensitive volumes.
            static std::uint16_t caseFold(std::uint16_t cu);
        };

    }  // namespace hfsplus
}  // namespace fs
