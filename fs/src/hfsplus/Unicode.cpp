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

#include "UnicodeCaseFold.inc"
#include "UnicodeNfd.inc"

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

            // Combining class for marks we emit (0 = starter). Subset of UCD CCC.
            std::uint8_t combiningClass(std::uint16_t cu)
            {
                if (cu >= 0x0300 && cu <= 0x0315)
                {
                    return 230;
                }
                if (cu >= 0x0316 && cu <= 0x031A)
                {
                    return 220;
                }
                if (cu == 0x031B || (cu >= 0x0323 && cu <= 0x0326))
                {
                    return 220;
                }
                if (cu == 0x0327 || cu == 0x0328)
                {
                    return 202;
                }
                if (cu >= 0x0329 && cu <= 0x0334)
                {
                    return 220;
                }
                if (cu == 0x0342)
                {
                    return 230;
                }
                if (cu == 0x0345)
                {
                    return 240;  // iota subscript
                }
                if (cu >= 0x0363 && cu <= 0x036F)
                {
                    return 230;
                }
                if (cu >= 0x0483 && cu <= 0x0487)
                {
                    return 230;
                }
                if (cu == 0x0653 || cu == 0x0654)
                {
                    return 230;  // Arabic maddah/hamza above
                }
                if (cu == 0x0655)
                {
                    return 220;  // Arabic hamza below
                }
                if (cu == 0x093C)
                {
                    return 7;  // Devanagari nukta
                }
                if (cu == 0x3099 || cu == 0x309A)
                {
                    return 8;  // Kana voicing marks
                }
                if (cu >= 0x1100 && cu <= 0x11FF)
                {
                    return 0;
                }
                return 0;
            }

            void reorderCanonical(std::uint16_t *buf, std::uint16_t len)
            {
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
                // TN1150: leave punctuation/symbol and CJK compatibility ideograph ranges alone.
                if ((cp >= 0x2000 && cp <= 0x2FFF) || (cp >= 0xF900 && cp <= 0xFAFF))
                {
                    return appendUnit(out, n, max, cp);
                }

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
                if (e->count >= 4 && !appendUnit(out, n, max, e->d3))
                {
                    return false;
                }
                return true;
            }
        }  // namespace

        std::uint16_t UnicodeConverter::caseFold(std::uint16_t cu)
        {
            // FastUnicodeCompare two-level table: high-byte index, then subtable.
            // Returns 0 for ignorable characters (case-insensitive HFS+ / HFSX).
            const std::uint16_t temp = kLowerCaseTable[cu >> 8];
            if (temp != 0)
            {
                return kLowerCaseTable[temp + (cu & 0x00FFu)];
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
                else if ((*p & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80)
                {
                    cp = (static_cast<std::uint32_t>(p[0] & 0x1F) << 6) |
                         static_cast<std::uint32_t>(p[1] & 0x3F);
                    if (cp < 0x80)
                    {
                        return 0;  // overlong encoding of an ASCII code point
                    }
                    p += 2;
                }
                else if ((*p & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80)
                {
                    cp = (static_cast<std::uint32_t>(p[0] & 0x0F) << 12) |
                         (static_cast<std::uint32_t>(p[1] & 0x3F) << 6) |
                         static_cast<std::uint32_t>(p[2] & 0x3F);
                    if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))
                    {
                        return 0;  // overlong encoding, or an unpaired surrogate
                                   // code point (never valid in UTF-8)
                    }
                    p += 3;
                }
                else if ((*p & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 &&
                         (p[3] & 0xC0) == 0x80)
                {
                    cp = (static_cast<std::uint32_t>(p[0] & 0x07) << 18) |
                         (static_cast<std::uint32_t>(p[1] & 0x3F) << 12) |
                         (static_cast<std::uint32_t>(p[2] & 0x3F) << 6) |
                         static_cast<std::uint32_t>(p[3] & 0x3F);
                    if (cp < 0x10000 || cp > 0x10FFFF)
                    {
                        return 0;  // overlong encoding, or beyond the Unicode range
                    }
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

                // A surrogate code point that didn't just get consumed into a
                // valid pair above -- an unpaired high surrogate, or a bare low
                // surrogate encountered directly -- is never valid UTF-8 output;
                // encoding it via the ordinary cp-range dispatch below would
                // produce ill-formed UTF-8 (a lone surrogate has no valid UTF-8
                // representation).
                if (cp >= 0xD800 && cp <= 0xDFFF)
                {
                    return kFsErrInvalid;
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
            // FastUnicodeCompare when !caseSensitive (ignorables skipped via fold==0).
            // Case-sensitive HFSX: binary compare, ignorables significant (TN1150).
            if (caseSensitive)
            {
                const std::uint16_t n = std::min(aLen, bLen);
                for (std::uint16_t i = 0; i < n; ++i)
                {
                    if (a[i] < b[i])
                    {
                        return -1;
                    }
                    if (a[i] > b[i])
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

            std::uint16_t ia = 0;
            std::uint16_t ib = 0;
            while (true)
            {
                std::uint16_t ca = 0;
                std::uint16_t cb = 0;
                while (ia < aLen && ca == 0)
                {
                    ca = caseFold(a[ia++]);
                }
                while (ib < bLen && cb == 0)
                {
                    cb = caseFold(b[ib++]);
                }
                if (ca != cb)
                {
                    return (ca < cb) ? -1 : 1;
                }
                if (ca == 0)
                {
                    return 0;
                }
            }
        }

    }  // namespace hfsplus
}  // namespace fs
