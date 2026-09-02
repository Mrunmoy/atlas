#include "fs/hfsplus/Unicode.h"

#include "fs/Types.h"
#include "fs/hfsplus/Endian.h"

#include <algorithm>
#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        std::uint16_t UnicodeConverter::caseFold(std::uint16_t cu)
        {
            if (cu >= 'a' && cu <= 'z')
            {
                return static_cast<std::uint16_t>(cu - ('a' - 'A'));
            }
            return cu;
        }

        std::uint16_t UnicodeConverter::utf8ToUtf16Be(const char *utf8, std::uint16_t *outBe,
                                                      std::uint16_t maxUnits)
        {
            if (utf8 == nullptr || outBe == nullptr || maxUnits == 0)
            {
                return 0;
            }

            std::uint16_t n = 0;
            const auto *p = reinterpret_cast<const std::uint8_t *>(utf8);
            while (*p != 0 && n < maxUnits)
            {
                std::uint32_t cp = 0;
                if (*p < 0x80)
                {
                    cp = *p++;
                }
                else if ((*p & 0xE0) == 0xC0 && p[1] != 0)
                {
                    cp = (static_cast<std::uint32_t>(p[0] & 0x1F) << 6) |
                         static_cast<std::uint32_t>(p[1] & 0x3F);
                    p += 2;
                }
                else if ((*p & 0xF0) == 0xE0 && p[1] != 0 && p[2] != 0)
                {
                    cp = (static_cast<std::uint32_t>(p[0] & 0x0F) << 12) |
                         (static_cast<std::uint32_t>(p[1] & 0x3F) << 6) |
                         static_cast<std::uint32_t>(p[2] & 0x3F);
                    p += 3;
                }
                else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3])
                {
                    cp = (static_cast<std::uint32_t>(p[0] & 0x07) << 18) |
                         (static_cast<std::uint32_t>(p[1] & 0x3F) << 12) |
                         (static_cast<std::uint32_t>(p[2] & 0x3F) << 6) |
                         static_cast<std::uint32_t>(p[3] & 0x3F);
                    p += 4;
                }
                else
                {
                    return 0;
                }

                if (cp > 0xFFFF)
                {
                    // Surrogate pair
                    if (n + 1 >= maxUnits)
                    {
                        return 0;
                    }
                    const std::uint32_t v = cp - 0x10000;
                    outBe[n++] = static_cast<std::uint16_t>(0xD800 + (v >> 10));
                    outBe[n++] = static_cast<std::uint16_t>(0xDC00 + (v & 0x3FF));
                }
                else
                {
                    outBe[n++] = static_cast<std::uint16_t>(cp);
                }
            }
            return n;
        }

        std::int32_t UnicodeConverter::utf16BeToUtf8(const std::uint16_t *inBe, std::uint16_t units,
                                                     char *out, std::uint32_t outMax)
        {
            if (inBe == nullptr || out == nullptr || outMax == 0)
            {
                return kFsErrInvalid;
            }

            std::uint32_t o = 0;
            for (std::uint16_t i = 0; i < units; ++i)
            {
                std::uint32_t cp = inBe[i];
                if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < units)
                {
                    const std::uint16_t low = inBe[i + 1];
                    if (low >= 0xDC00 && low <= 0xDFFF)
                    {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                        ++i;
                    }
                }

                if (cp < 0x80)
                {
                    if (o + 1 >= outMax)
                    {
                        return kFsErrInvalid;
                    }
                    out[o++] = static_cast<char>(cp);
                }
                else if (cp < 0x800)
                {
                    if (o + 2 >= outMax)
                    {
                        return kFsErrInvalid;
                    }
                    out[o++] = static_cast<char>(0xC0 | (cp >> 6));
                    out[o++] = static_cast<char>(0x80 | (cp & 0x3F));
                }
                else if (cp < 0x10000)
                {
                    if (o + 3 >= outMax)
                    {
                        return kFsErrInvalid;
                    }
                    out[o++] = static_cast<char>(0xE0 | (cp >> 12));
                    out[o++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                    out[o++] = static_cast<char>(0x80 | (cp & 0x3F));
                }
                else
                {
                    if (o + 4 >= outMax)
                    {
                        return kFsErrInvalid;
                    }
                    out[o++] = static_cast<char>(0xF0 | (cp >> 18));
                    out[o++] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
                    out[o++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                    out[o++] = static_cast<char>(0x80 | (cp & 0x3F));
                }
            }

            if (o >= outMax)
            {
                return kFsErrInvalid;
            }
            out[o] = '\0';
            return static_cast<std::int32_t>(o);
        }

        int UnicodeConverter::compareUtf16Be(const std::uint16_t *a, std::uint16_t aLen,
                                             const std::uint16_t *b, std::uint16_t bLen,
                                             bool caseSensitive)
        {
            const std::uint16_t n = std::min(aLen, bLen);
            for (std::uint16_t i = 0; i < n; ++i)
            {
                std::uint16_t ca = a[i];
                std::uint16_t cb = b[i];
                if (!caseSensitive)
                {
                    ca = caseFold(ca);
                    cb = caseFold(cb);
                }

                if (ca < cb)
                {
                    return -1;
                }

                if (ca > cb)
                {
                    return 1;
                }
            }

            if (aLen < bLen)
            {
                return -1;
            }

            if (aLen > bLen)
            {
                return 1;
            }
            return 0;
        }

    }  // namespace hfsplus
}  // namespace fs
