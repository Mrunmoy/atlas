#include "fs/hfsplus/Unicode.h"

#include "fs/Types.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        namespace
        {
            // Shared scratch for utf8ToHfsPlusUtf16 (FS access is serialized).
            std::array<std::uint16_t, kMaxUtf16Name> g_utf16Scratch{};

            struct DecompEntry
            {
                std::uint16_t cp;
                std::uint8_t count;  // 1..3
                std::uint16_t d0;
                std::uint16_t d1;
                std::uint16_t d2;
            };

            // Canonical decompositions for Latin-1 + common Latin Extended-A (sorted by cp).
            // Enough for Western European Mac/HFS+ name interop without a full UCD.
            constexpr DecompEntry kDecompTable[] = {
                {0x00C0, 2, 0x0041, 0x0300, 0}, {0x00C1, 2, 0x0041, 0x0301, 0},
                {0x00C2, 2, 0x0041, 0x0302, 0}, {0x00C3, 2, 0x0041, 0x0303, 0},
                {0x00C4, 2, 0x0041, 0x0308, 0}, {0x00C5, 2, 0x0041, 0x030A, 0},
                {0x00C7, 2, 0x0043, 0x0327, 0}, {0x00C8, 2, 0x0045, 0x0300, 0},
                {0x00C9, 2, 0x0045, 0x0301, 0}, {0x00CA, 2, 0x0045, 0x0302, 0},
                {0x00CB, 2, 0x0045, 0x0308, 0}, {0x00CC, 2, 0x0049, 0x0300, 0},
                {0x00CD, 2, 0x0049, 0x0301, 0}, {0x00CE, 2, 0x0049, 0x0302, 0},
                {0x00CF, 2, 0x0049, 0x0308, 0}, {0x00D1, 2, 0x004E, 0x0303, 0},
                {0x00D2, 2, 0x004F, 0x0300, 0}, {0x00D3, 2, 0x004F, 0x0301, 0},
                {0x00D4, 2, 0x004F, 0x0302, 0}, {0x00D5, 2, 0x004F, 0x0303, 0},
                {0x00D6, 2, 0x004F, 0x0308, 0}, {0x00D9, 2, 0x0055, 0x0300, 0},
                {0x00DA, 2, 0x0055, 0x0301, 0}, {0x00DB, 2, 0x0055, 0x0302, 0},
                {0x00DC, 2, 0x0055, 0x0308, 0}, {0x00DD, 2, 0x0059, 0x0301, 0},
                {0x00E0, 2, 0x0061, 0x0300, 0}, {0x00E1, 2, 0x0061, 0x0301, 0},
                {0x00E2, 2, 0x0061, 0x0302, 0}, {0x00E3, 2, 0x0061, 0x0303, 0},
                {0x00E4, 2, 0x0061, 0x0308, 0}, {0x00E5, 2, 0x0061, 0x030A, 0},
                {0x00E7, 2, 0x0063, 0x0327, 0}, {0x00E8, 2, 0x0065, 0x0300, 0},
                {0x00E9, 2, 0x0065, 0x0301, 0}, {0x00EA, 2, 0x0065, 0x0302, 0},
                {0x00EB, 2, 0x0065, 0x0308, 0}, {0x00EC, 2, 0x0069, 0x0300, 0},
                {0x00ED, 2, 0x0069, 0x0301, 0}, {0x00EE, 2, 0x0069, 0x0302, 0},
                {0x00EF, 2, 0x0069, 0x0308, 0}, {0x00F1, 2, 0x006E, 0x0303, 0},
                {0x00F2, 2, 0x006F, 0x0300, 0}, {0x00F3, 2, 0x006F, 0x0301, 0},
                {0x00F4, 2, 0x006F, 0x0302, 0}, {0x00F5, 2, 0x006F, 0x0303, 0},
                {0x00F6, 2, 0x006F, 0x0308, 0}, {0x00F9, 2, 0x0075, 0x0300, 0},
                {0x00FA, 2, 0x0075, 0x0301, 0}, {0x00FB, 2, 0x0075, 0x0302, 0},
                {0x00FC, 2, 0x0075, 0x0308, 0}, {0x00FD, 2, 0x0079, 0x0301, 0},
                {0x00FF, 2, 0x0079, 0x0308, 0}, {0x0100, 2, 0x0041, 0x0304, 0},
                {0x0101, 2, 0x0061, 0x0304, 0}, {0x0102, 2, 0x0041, 0x0306, 0},
                {0x0103, 2, 0x0061, 0x0306, 0}, {0x0104, 2, 0x0041, 0x0328, 0},
                {0x0105, 2, 0x0061, 0x0328, 0}, {0x0106, 2, 0x0043, 0x0301, 0},
                {0x0107, 2, 0x0063, 0x0301, 0}, {0x0108, 2, 0x0043, 0x0302, 0},
                {0x0109, 2, 0x0063, 0x0302, 0}, {0x010A, 2, 0x0043, 0x0307, 0},
                {0x010B, 2, 0x0063, 0x0307, 0}, {0x010C, 2, 0x0043, 0x030C, 0},
                {0x010D, 2, 0x0063, 0x030C, 0}, {0x010E, 2, 0x0044, 0x030C, 0},
                {0x010F, 2, 0x0064, 0x030C, 0}, {0x0112, 2, 0x0045, 0x0304, 0},
                {0x0113, 2, 0x0065, 0x0304, 0}, {0x0114, 2, 0x0045, 0x0306, 0},
                {0x0115, 2, 0x0065, 0x0306, 0}, {0x0116, 2, 0x0045, 0x0307, 0},
                {0x0117, 2, 0x0065, 0x0307, 0}, {0x0118, 2, 0x0045, 0x0328, 0},
                {0x0119, 2, 0x0065, 0x0328, 0}, {0x011A, 2, 0x0045, 0x030C, 0},
                {0x011B, 2, 0x0065, 0x030C, 0}, {0x011C, 2, 0x0047, 0x0302, 0},
                {0x011D, 2, 0x0067, 0x0302, 0}, {0x011E, 2, 0x0047, 0x0306, 0},
                {0x011F, 2, 0x0067, 0x0306, 0}, {0x0120, 2, 0x0047, 0x0307, 0},
                {0x0121, 2, 0x0067, 0x0307, 0}, {0x0122, 2, 0x0047, 0x0327, 0},
                {0x0123, 2, 0x0067, 0x0327, 0}, {0x0124, 2, 0x0048, 0x0302, 0},
                {0x0125, 2, 0x0068, 0x0302, 0}, {0x0128, 2, 0x0049, 0x0303, 0},
                {0x0129, 2, 0x0069, 0x0303, 0}, {0x012A, 2, 0x0049, 0x0304, 0},
                {0x012B, 2, 0x0069, 0x0304, 0}, {0x012C, 2, 0x0049, 0x0306, 0},
                {0x012D, 2, 0x0069, 0x0306, 0}, {0x012E, 2, 0x0049, 0x0328, 0},
                {0x012F, 2, 0x0069, 0x0328, 0}, {0x0130, 2, 0x0049, 0x0307, 0},
                {0x0134, 2, 0x004A, 0x0302, 0}, {0x0135, 2, 0x006A, 0x0302, 0},
                {0x0136, 2, 0x004B, 0x0327, 0}, {0x0137, 2, 0x006B, 0x0327, 0},
                {0x0139, 2, 0x004C, 0x0301, 0}, {0x013A, 2, 0x006C, 0x0301, 0},
                {0x013B, 2, 0x004C, 0x0327, 0}, {0x013C, 2, 0x006C, 0x0327, 0},
                {0x013D, 2, 0x004C, 0x030C, 0}, {0x013E, 2, 0x006C, 0x030C, 0},
                {0x0143, 2, 0x004E, 0x0301, 0}, {0x0144, 2, 0x006E, 0x0301, 0},
                {0x0145, 2, 0x004E, 0x0327, 0}, {0x0146, 2, 0x006E, 0x0327, 0},
                {0x0147, 2, 0x004E, 0x030C, 0}, {0x0148, 2, 0x006E, 0x030C, 0},
                {0x014C, 2, 0x004F, 0x0304, 0}, {0x014D, 2, 0x006F, 0x0304, 0},
                {0x014E, 2, 0x004F, 0x0306, 0}, {0x014F, 2, 0x006F, 0x0306, 0},
                {0x0150, 2, 0x004F, 0x030B, 0}, {0x0151, 2, 0x006F, 0x030B, 0},
                {0x0154, 2, 0x0052, 0x0301, 0}, {0x0155, 2, 0x0072, 0x0301, 0},
                {0x0156, 2, 0x0052, 0x0327, 0}, {0x0157, 2, 0x0072, 0x0327, 0},
                {0x0158, 2, 0x0052, 0x030C, 0}, {0x0159, 2, 0x0072, 0x030C, 0},
                {0x015A, 2, 0x0053, 0x0301, 0}, {0x015B, 2, 0x0073, 0x0301, 0},
                {0x015C, 2, 0x0053, 0x0302, 0}, {0x015D, 2, 0x0073, 0x0302, 0},
                {0x015E, 2, 0x0053, 0x0327, 0}, {0x015F, 2, 0x0073, 0x0327, 0},
                {0x0160, 2, 0x0053, 0x030C, 0}, {0x0161, 2, 0x0073, 0x030C, 0},
                {0x0162, 2, 0x0054, 0x0327, 0}, {0x0163, 2, 0x0074, 0x0327, 0},
                {0x0164, 2, 0x0054, 0x030C, 0}, {0x0165, 2, 0x0074, 0x030C, 0},
                {0x0168, 2, 0x0055, 0x0303, 0}, {0x0169, 2, 0x0075, 0x0303, 0},
                {0x016A, 2, 0x0055, 0x0304, 0}, {0x016B, 2, 0x0075, 0x0304, 0},
                {0x016C, 2, 0x0055, 0x0306, 0}, {0x016D, 2, 0x0075, 0x0306, 0},
                {0x016E, 2, 0x0055, 0x030A, 0}, {0x016F, 2, 0x0075, 0x030A, 0},
                {0x0170, 2, 0x0055, 0x030B, 0}, {0x0171, 2, 0x0075, 0x030B, 0},
                {0x0172, 2, 0x0055, 0x0328, 0}, {0x0173, 2, 0x0075, 0x0328, 0},
                {0x0174, 2, 0x0057, 0x0302, 0}, {0x0175, 2, 0x0077, 0x0302, 0},
                {0x0176, 2, 0x0059, 0x0302, 0}, {0x0177, 2, 0x0079, 0x0302, 0},
                {0x0178, 2, 0x0059, 0x0308, 0}, {0x0179, 2, 0x005A, 0x0301, 0},
                {0x017A, 2, 0x007A, 0x0301, 0}, {0x017B, 2, 0x005A, 0x0307, 0},
                {0x017C, 2, 0x007A, 0x0307, 0}, {0x017D, 2, 0x005A, 0x030C, 0},
                {0x017E, 2, 0x007A, 0x030C, 0},
            };

            constexpr std::uint16_t kDecompCount =
                static_cast<std::uint16_t>(sizeof(kDecompTable) / sizeof(kDecompTable[0]));

            const DecompEntry *findDecomp(std::uint16_t cp)
            {
                std::uint16_t lo = 0;
                std::uint16_t hi = kDecompCount;
                while (lo < hi)
                {
                    const std::uint16_t mid = static_cast<std::uint16_t>(lo + (hi - lo) / 2);
                    if (kDecompTable[mid].cp < cp)
                    {
                        lo = static_cast<std::uint16_t>(mid + 1);
                    }
                    else
                    {
                        hi = mid;
                    }
                }
                if (lo < kDecompCount && kDecompTable[lo].cp == cp)
                {
                    return &kDecompTable[lo];
                }
                return nullptr;
            }

            // Combining class for marks we emit (0 = starter).
            std::uint8_t combiningClass(std::uint16_t cu)
            {
                if (cu >= 0x0300 && cu <= 0x0315)
                {
                    return 230;
                }
                if (cu == 0x0327 || cu == 0x0328)
                {
                    return 202;
                }
                if (cu >= 0x1100 && cu <= 0x11FF)
                {
                    // Hangul jamo: L=0, V=0, T=0 for ordering purposes in HFS+ (already ordered).
                    return 0;
                }
                return 0;
            }

            void reorderCanonical(std::uint16_t *buf, std::uint16_t len)
            {
                // Stable pairwise swaps of adjacent marks when CCC out of order.
                bool swapped = true;
                while (swapped)
                {
                    swapped = false;
                    for (std::uint16_t i = 1; i < len; ++i)
                    {
                        const std::uint8_t c0 = combiningClass(buf[i - 1]);
                        const std::uint8_t c1 = combiningClass(buf[i]);
                        if (c0 != 0 && c1 != 0 && c0 > c1)
                        {
                            const std::uint16_t tmp = buf[i - 1];
                            buf[i - 1] = buf[i];
                            buf[i] = tmp;
                            swapped = true;
                        }
                    }
                }
            }

            bool appendUnit(std::uint16_t *out, std::uint16_t &n, std::uint16_t max,
                            std::uint16_t cu)
            {
                if (n >= max)
                {
                    return false;
                }
                out[n++] = cu;
                return true;
            }

            bool decomposeOne(std::uint16_t cp, std::uint16_t *out, std::uint16_t &n,
                              std::uint16_t max)
            {
                // Hangul syllables (Unicode 3.0 algorithmic NFD).
                constexpr std::uint16_t kSBase = 0xAC00;
                constexpr std::uint16_t kLBase = 0x1100;
                constexpr std::uint16_t kVBase = 0x1161;
                constexpr std::uint16_t kTBase = 0x11A7;
                constexpr int kVCount = 21;
                constexpr int kTCount = 28;
                constexpr int kNCount = kVCount * kTCount;
                constexpr int kSCount = 19 * kNCount;

                if (cp >= kSBase && cp < kSBase + kSCount)
                {
                    const int sIndex = cp - kSBase;
                    const std::uint16_t l = static_cast<std::uint16_t>(kLBase + sIndex / kNCount);
                    const std::uint16_t v =
                        static_cast<std::uint16_t>(kVBase + (sIndex % kNCount) / kTCount);
                    const int tIndex = sIndex % kTCount;
                    if (!appendUnit(out, n, max, l) || !appendUnit(out, n, max, v))
                    {
                        return false;
                    }
                    if (tIndex != 0)
                    {
                        return appendUnit(out, n, max,
                                          static_cast<std::uint16_t>(kTBase + tIndex));
                    }
                    return true;
                }

                const DecompEntry *e = findDecomp(cp);
                if (e == nullptr)
                {
                    return appendUnit(out, n, max, cp);
                }
                if (!appendUnit(out, n, max, e->d0))
                {
                    return false;
                }
                if (e->count >= 2 && !appendUnit(out, n, max, e->d1))
                {
                    return false;
                }
                if (e->count >= 3 && !appendUnit(out, n, max, e->d2))
                {
                    return false;
                }
                return true;
            }
        }  // namespace

        std::uint16_t UnicodeConverter::caseFold(std::uint16_t cu)
        {
            if (cu >= 'a' && cu <= 'z')
            {
                return static_cast<std::uint16_t>(cu - ('a' - 'A'));
            }
            // Latin-1 lowercase -> uppercase (FastUnicodeCompare subset).
            if (cu >= 0x00E0 && cu <= 0x00F6)
            {
                return static_cast<std::uint16_t>(cu - 0x20);
            }
            if (cu >= 0x00F8 && cu <= 0x00FE)
            {
                return static_cast<std::uint16_t>(cu - 0x20);
            }
            if (cu == 0x00FF)
            {
                return 0x0178;
            }
            // Latin Extended-A lowercase pairs (even/odd pattern for many).
            if (cu >= 0x0101 && cu <= 0x0137 && (cu & 1u) != 0)
            {
                return static_cast<std::uint16_t>(cu - 1);
            }
            if (cu >= 0x013A && cu <= 0x0148 && (cu & 1u) == 0)
            {
                return static_cast<std::uint16_t>(cu - 1);
            }
            if (cu >= 0x014B && cu <= 0x0177 && (cu & 1u) != 0)
            {
                return static_cast<std::uint16_t>(cu - 1);
            }
            if (cu >= 0x017A && cu <= 0x017E && (cu & 1u) == 0)
            {
                return static_cast<std::uint16_t>(cu - 1);
            }
            return cu;
        }

        std::uint16_t UnicodeConverter::toHfsPlusNfd(const std::uint16_t *in, std::uint16_t inLen,
                                                     std::uint16_t *out, std::uint16_t maxOut)
        {
            if (in == nullptr || out == nullptr || maxOut == 0)
            {
                return 0;
            }

            std::uint16_t n = 0;
            for (std::uint16_t i = 0; i < inLen; ++i)
            {
                if (!decomposeOne(in[i], out, n, maxOut))
                {
                    return 0;
                }
            }
            reorderCanonical(out, n);
            return n;
        }

        std::uint16_t UnicodeConverter::utf8ToHfsPlusUtf16(const char *utf8, std::uint16_t *out,
                                                           std::uint16_t maxUnits)
        {
            if (out == nullptr || maxUnits == 0)
            {
                return 0;
            }
            const std::uint16_t raw = utf8ToUtf16Be(utf8, g_utf16Scratch.data(),
                                                    static_cast<std::uint16_t>(g_utf16Scratch.size()));
            if (raw == 0 && (utf8 == nullptr || utf8[0] != '\0'))
            {
                return 0;
            }
            if (raw == 0)
            {
                return 0;
            }
            return toHfsPlusNfd(g_utf16Scratch.data(), raw, out, maxUnits);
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
