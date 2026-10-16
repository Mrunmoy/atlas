#pragma once

// Big-endian load/store for HFS+ on-disk fields (TN1150).
// Header-only, constexpr-friendly, no heap.

#include <cstdint>
#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        inline std::uint16_t loadBe16(const void *p)
        {
            const auto *b = static_cast<const std::uint8_t *>(p);
            return static_cast<std::uint16_t>((static_cast<std::uint16_t>(b[0]) << 8) |
                                              static_cast<std::uint16_t>(b[1]));
        }

        inline std::uint32_t loadBe32(const void *p)
        {
            const auto *b = static_cast<const std::uint8_t *>(p);
            return (static_cast<std::uint32_t>(b[0]) << 24) |
                   (static_cast<std::uint32_t>(b[1]) << 16) |
                   (static_cast<std::uint32_t>(b[2]) << 8) | static_cast<std::uint32_t>(b[3]);
        }

        inline std::uint64_t loadBe64(const void *p)
        {
            const auto *b = static_cast<const std::uint8_t *>(p);
            return (static_cast<std::uint64_t>(loadBe32(b)) << 32) |
                   static_cast<std::uint64_t>(loadBe32(b + 4));
        }

        inline void storeBe16(void *p, std::uint16_t v)
        {
            auto *b = static_cast<std::uint8_t *>(p);
            b[0] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
            b[1] = static_cast<std::uint8_t>(v & 0xffu);
        }

        inline void storeBe32(void *p, std::uint32_t v)
        {
            auto *b = static_cast<std::uint8_t *>(p);
            b[0] = static_cast<std::uint8_t>((v >> 24) & 0xffu);
            b[1] = static_cast<std::uint8_t>((v >> 16) & 0xffu);
            b[2] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
            b[3] = static_cast<std::uint8_t>(v & 0xffu);
        }

        inline void storeBe64(void *p, std::uint64_t v)
        {
            auto *b = static_cast<std::uint8_t *>(p);
            storeBe32(b, static_cast<std::uint32_t>(v >> 32));
            storeBe32(b + 4, static_cast<std::uint32_t>(v & 0xffffffffu));
        }

        // Apple's journal header is written in the byte order of the machine that
        // created it, so foreign-journal probing needs little-endian loads too.
        inline std::uint32_t loadLe32(const void *p)
        {
            const auto *b = static_cast<const std::uint8_t *>(p);
            return (static_cast<std::uint32_t>(b[3]) << 24) |
                   (static_cast<std::uint32_t>(b[2]) << 16) |
                   (static_cast<std::uint32_t>(b[1]) << 8) | static_cast<std::uint32_t>(b[0]);
        }

        inline std::uint64_t loadLe64(const void *p)
        {
            const auto *b = static_cast<const std::uint8_t *>(p);
            return (static_cast<std::uint64_t>(loadLe32(b + 4)) << 32) |
                   static_cast<std::uint64_t>(loadLe32(b));
        }

    }  // namespace hfsplus
}  // namespace fs
