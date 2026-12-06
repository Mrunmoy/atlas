// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/unicode.hpp"

#include "atlas/hfsplus/compat_types.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace atlas::hfsplus
{
namespace
{
// Shared scratch for utf8_to_hfs_plus_utf16 (FS access is serialized).
// Reentrant: UTF-16 NFD scratch buffer is allocated locally on stack (zero mutable globals).

#include "unicode_case_fold.inc"
#include "unicode_nfd.inc"

const decomp_entry* find_decomp(std::uint16_t cp)
{
    std::uint16_t lo = 0;
    std::uint16_t hi = k_decomp_count;
    while (lo < hi)
    {
        const std::uint16_t mid = static_cast<std::uint16_t>(lo + (hi - lo) / 2);
        if (k_decomp_table[mid].cp < cp)
        {
            lo = static_cast<std::uint16_t>(mid + 1);
        }
        else
        {
            hi = mid;
        }
    }
    if (lo < k_decomp_count && k_decomp_table[lo].cp == cp)
    {
        return &k_decomp_table[lo];
    }
    return nullptr;
}

// Combining class for marks we emit (0 = starter). Subset of UCD CCC.
std::uint8_t combining_class(std::uint16_t cu)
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
        return 240; // iota subscript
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
        return 230; // Arabic maddah/hamza above
    }
    if (cu == 0x0655)
    {
        return 220; // Arabic hamza below
    }
    if (cu == 0x093C)
    {
        return 7; // Devanagari nukta
    }
    if (cu == 0x3099 || cu == 0x309A)
    {
        return 8; // Kana voicing marks
    }
    if (cu >= 0x1100 && cu <= 0x11FF)
    {
        return 0;
    }
    return 0;
}

void reorder_canonical(std::uint16_t* buf, std::uint16_t len)
{
    bool swapped = true;
    while (swapped)
    {
        swapped = false;
        for (std::uint16_t i = 1; i < len; ++i)
        {
            const std::uint8_t c0 = combining_class(buf[i - 1]);
            const std::uint8_t c1 = combining_class(buf[i]);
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

bool append_unit(std::uint16_t* out, std::uint16_t& n, std::uint16_t max, std::uint16_t cu)
{
    if (n >= max)
    {
        return false;
    }
    out[n++] = cu;
    return true;
}

bool decompose_one(std::uint16_t cp, std::uint16_t* out, std::uint16_t& n, std::uint16_t max)
{
    // TN1150: leave punctuation/symbol and CJK compatibility ideograph ranges alone.
    if ((cp >= 0x2000 && cp <= 0x2FFF) || (cp >= 0xF900 && cp <= 0xFAFF))
    {
        return append_unit(out, n, max, cp);
    }

    // Hangul syllables (Unicode 3.0 algorithmic NFD).
    constexpr std::uint16_t k_s_base = 0xAC00;
    constexpr std::uint16_t k_l_base = 0x1100;
    constexpr std::uint16_t k_v_base = 0x1161;
    constexpr std::uint16_t k_t_base = 0x11A7;
    constexpr int k_v_count = 21;
    constexpr int k_t_count = 28;
    constexpr int k_n_count = k_v_count * k_t_count;
    constexpr int k_s_count = 19 * k_n_count;

    if (cp >= k_s_base && cp < k_s_base + k_s_count)
    {
        const int s_index = cp - k_s_base;
        const std::uint16_t l = static_cast<std::uint16_t>(k_l_base + s_index / k_n_count);
        const std::uint16_t v =
            static_cast<std::uint16_t>(k_v_base + (s_index % k_n_count) / k_t_count);
        const int t_index = s_index % k_t_count;
        if (!append_unit(out, n, max, l) || !append_unit(out, n, max, v))
        {
            return false;
        }
        if (t_index != 0)
        {
            return append_unit(out, n, max, static_cast<std::uint16_t>(k_t_base + t_index));
        }
        return true;
    }

    const decomp_entry* e = find_decomp(cp);
    if (e == nullptr)
    {
        return append_unit(out, n, max, cp);
    }
    if (!append_unit(out, n, max, e->d0))
    {
        return false;
    }
    if (e->count >= 2 && !append_unit(out, n, max, e->d1))
    {
        return false;
    }
    if (e->count >= 3 && !append_unit(out, n, max, e->d2))
    {
        return false;
    }
    if (e->count >= 4 && !append_unit(out, n, max, e->d3))
    {
        return false;
    }
    return true;
}
} // namespace

std::uint16_t unicode_converter::case_fold(std::uint16_t cu)
{
    // FastUnicodeCompare two-level table: high-byte index, then subtable.
    // Returns 0 for ignorable characters (case-insensitive HFS+ / HFSX).
    const std::uint16_t temp = k_lower_case_table[cu >> 8];
    if (temp != 0)
    {
        return k_lower_case_table[temp + (cu & 0x00FFu)];
    }
    return cu;
}

std::uint16_t unicode_converter::to_hfs_plus_nfd(const std::uint16_t* in, std::uint16_t in_len,
                                                 std::uint16_t* out, std::uint16_t max_out)
{
    if (in == nullptr || out == nullptr || max_out == 0)
    {
        return 0;
    }

    std::uint16_t n = 0;
    for (std::uint16_t i = 0; i < in_len; ++i)
    {
        if (!decompose_one(in[i], out, n, max_out))
        {
            return 0;
        }
    }
    reorder_canonical(out, n);
    return n;
}

std::uint16_t unicode_converter::utf8_to_hfs_plus_utf16(const char* utf8, std::uint16_t* out,
                                                        std::uint16_t max_units)
{
    if (out == nullptr || max_units == 0)
    {
        return 0;
    }
    std::array<std::uint16_t, k_max_utf16_name> utf16_scratch{};
    const std::uint16_t raw = utf8_to_utf16_be(utf8, utf16_scratch.data(),
                                               static_cast<std::uint16_t>(utf16_scratch.size()));
    if (raw == 0 && (utf8 == nullptr || utf8[0] != '\0'))
    {
        return 0;
    }
    if (raw == 0)
    {
        return 0;
    }
    return to_hfs_plus_nfd(utf16_scratch.data(), raw, out, max_units);
}

// ── encode ───────────────────────────────────────────────────
std::uint16_t unicode_converter::utf8_to_utf16_be(const char* utf8, std::uint16_t* out_be,
                                                  std::uint16_t max_units)
{
    if (utf8 == nullptr || out_be == nullptr || max_units == 0)
    {
        return 0;
    }

    std::uint16_t n = 0;
    const std::uint8_t* p = reinterpret_cast<const std::uint8_t*>(utf8);
    while (*p != 0 && n < max_units)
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
                return 0; // overlong encoding of an ASCII code point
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
                return 0; // overlong encoding, or an unpaired surrogate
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
                return 0; // overlong encoding, or beyond the Unicode range
            }
            p += 4;
        }
        else
        {
            return 0;
        }

        if (cp > 0xFFFF)
        {
            if (n + 1 >= max_units)
            {
                return 0;
            }
            const std::uint32_t v = cp - 0x10000;
            out_be[n++] = static_cast<std::uint16_t>(0xD800 + (v >> 10));
            out_be[n++] = static_cast<std::uint16_t>(0xDC00 + (v & 0x3FF));
        }
        else
        {
            out_be[n++] = static_cast<std::uint16_t>(cp);
        }
    }
    return n;
}

// ── decode ───────────────────────────────────────────────────
std::int32_t unicode_converter::utf16_be_to_utf8(const std::uint16_t* in_be, std::uint16_t units,
                                                 char* out, std::uint32_t out_max)
{
    if (in_be == nullptr || out == nullptr || out_max == 0)
    {
        return k_fs_err_invalid;
    }

    std::uint32_t o = 0;
    for (std::uint16_t i = 0; i < units; ++i)
    {
        std::uint32_t cp = in_be[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < units)
        {
            const std::uint16_t low = in_be[i + 1];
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
            return k_fs_err_invalid;
        }

        if (cp < 0x80)
        {
            if (o + 1 >= out_max)
            {
                return k_fs_err_invalid;
            }
            out[o++] = static_cast<char>(cp);
        }
        else if (cp < 0x800)
        {
            if (o + 2 >= out_max)
            {
                return k_fs_err_invalid;
            }
            out[o++] = static_cast<char>(0xC0 | (cp >> 6));
            out[o++] = static_cast<char>(0x80 | (cp & 0x3F));
        }
        else if (cp < 0x10000)
        {
            if (o + 3 >= out_max)
            {
                return k_fs_err_invalid;
            }
            out[o++] = static_cast<char>(0xE0 | (cp >> 12));
            out[o++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = static_cast<char>(0x80 | (cp & 0x3F));
        }
        else
        {
            if (o + 4 >= out_max)
            {
                return k_fs_err_invalid;
            }
            out[o++] = static_cast<char>(0xF0 | (cp >> 18));
            out[o++] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out[o++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    if (o >= out_max)
    {
        return k_fs_err_invalid;
    }
    out[o] = '\0';
    return static_cast<std::int32_t>(o);
}

// ── compare ──────────────────────────────────────────────────
int unicode_converter::compare_utf16_be(const std::uint16_t* a, std::uint16_t a_len,
                                        const std::uint16_t* b, std::uint16_t b_len,
                                        bool case_sensitive)
{
    // FastUnicodeCompare when !case_sensitive (ignorables skipped via fold==0).
    // Case-sensitive HFSX: binary compare, ignorables significant (TN1150).
    if (case_sensitive)
    {
        const std::uint16_t n = std::min(a_len, b_len);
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
        if (a_len < b_len)
        {
            return -1;
        }
        if (a_len > b_len)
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
        while (ia < a_len && ca == 0)
        {
            ca = case_fold(a[ia++]);
        }
        while (ib < b_len && cb == 0)
        {
            cb = case_fold(b[ib++]);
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

} // namespace atlas::hfsplus
