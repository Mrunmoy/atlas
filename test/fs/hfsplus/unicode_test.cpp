// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/unicode.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

namespace
{
using fs::hfsplus::unicode_converter;
} // namespace

TEST(hfs_plus_unicode, utf8_ascii_round_trip)
{
    const char* ascii = "HelloHFS";
    std::array<std::uint16_t, 32> utf16{};
    const std::uint16_t units = unicode_converter::utf8_to_utf16_be(
        ascii, utf16.data(), static_cast<std::uint16_t>(utf16.size()));
    ASSERT_EQ(units, 8u);
    EXPECT_EQ(utf16[0], 0x0048);
    EXPECT_EQ(utf16[4], 0x006F);

    char out[32] = {};
    const std::int32_t nbytes = unicode_converter::utf16_be_to_utf8(
        utf16.data(), units, out, static_cast<std::uint32_t>(sizeof(out)));
    ASSERT_GE(nbytes, 0);
    EXPECT_STREQ(out, ascii);
}

TEST(hfs_plus_unicode, utf8_multi_byte_round_trip)
{
    const char utf8[] = "\xC3\xA9\xC3\xA8"; // e-acute, e-grave
    std::array<std::uint16_t, 8> utf16{};
    const std::uint16_t units = unicode_converter::utf8_to_utf16_be(
        utf8, utf16.data(), static_cast<std::uint16_t>(utf16.size()));
    ASSERT_EQ(units, 2u);
    EXPECT_EQ(utf16[0], 0x00E9);
    EXPECT_EQ(utf16[1], 0x00E8);

    char out[16] = {};
    const std::int32_t nbytes = unicode_converter::utf16_be_to_utf8(
        utf16.data(), units, out, static_cast<std::uint32_t>(sizeof(out)));
    ASSERT_GE(nbytes, 0);
    EXPECT_EQ(std::memcmp(out, utf8, 4), 0);
}

TEST(hfs_plus_unicode, surrogate_pair_round_trip)
{
    const char utf8[] = "\xF0\x9F\x92\xA9"; // U+1F4A9
    std::array<std::uint16_t, 8> utf16{};
    const std::uint16_t units = unicode_converter::utf8_to_utf16_be(
        utf8, utf16.data(), static_cast<std::uint16_t>(utf16.size()));
    ASSERT_EQ(units, 2u);
    EXPECT_EQ(utf16[0], 0xD83D);
    EXPECT_EQ(utf16[1], 0xDCA9);

    char out[8] = {};
    const std::int32_t nbytes = unicode_converter::utf16_be_to_utf8(
        utf16.data(), units, out, static_cast<std::uint32_t>(sizeof(out)));
    ASSERT_EQ(nbytes, 4);
    EXPECT_EQ(std::memcmp(out, utf8, 4), 0);
}

TEST(hfs_plus_unicode, compare_utf16_be_case_fold)
{
    const std::array<std::uint16_t, 4> lower = {0x0066, 0x006F, 0x006F, 0x0062};
    const std::array<std::uint16_t, 4> upper = {0x0046, 0x004F, 0x004F, 0x0042};

    EXPECT_EQ(unicode_converter::compare_utf16_be(lower.data(), 4, upper.data(), 4, false), 0);
    EXPECT_GT(unicode_converter::compare_utf16_be(lower.data(), 4, upper.data(), 4, true), 0);
    EXPECT_LT(unicode_converter::compare_utf16_be(upper.data(), 4, lower.data(), 4, true), 0);
}

TEST(hfs_plus_unicode, fast_unicode_compare_case_fold_table)
{
    // Apple FastUnicodeCompare folds ASCII to lowercase; many Latin-1
    // precomposed forms are left unchanged (HFS+ stores NFD instead).
    EXPECT_EQ(unicode_converter::case_fold(static_cast<std::uint16_t>('a')),
              static_cast<std::uint16_t>('a'));
    EXPECT_EQ(unicode_converter::case_fold(static_cast<std::uint16_t>('Z')),
              static_cast<std::uint16_t>('z'));
    EXPECT_EQ(unicode_converter::case_fold(0x00C9), 0x00C9); // É unchanged in fold table
    EXPECT_EQ(unicode_converter::case_fold(0x0045), 0x0065); // E -> e (NFD path)
    EXPECT_EQ(unicode_converter::case_fold(0x00E9), 0x00E9);
    EXPECT_EQ(unicode_converter::case_fold(0x0000), 0xFFFF); // NUL not ignorable sentinel
    EXPECT_EQ(unicode_converter::case_fold(0xFEFF), 0u);     // BOM / ZWNBSP ignorable
    EXPECT_EQ(unicode_converter::case_fold(0x200C), 0u);     // ZWNJ ignorable
}

TEST(hfs_plus_unicode, nfd_decomposes_latin1)
{
    const std::array<std::uint16_t, 1> nfc = {0x00E9}; // e-acute
    std::array<std::uint16_t, 4> nfd{};
    const std::uint16_t n = unicode_converter::to_hfs_plus_nfd(nfc.data(), 1, nfd.data(),
                                                           static_cast<std::uint16_t>(nfd.size()));
    ASSERT_EQ(n, 2u);
    EXPECT_EQ(nfd[0], 0x0065);
    EXPECT_EQ(nfd[1], 0x0301);
}

TEST(hfs_plus_unicode, nfd_decomposes_latin_extended_and_greek)
{
    // U+0100 LATIN CAPITAL LETTER A WITH MACRON
    {
        const std::array<std::uint16_t, 1> nfc = {0x0100};
        std::array<std::uint16_t, 4> nfd{};
        const std::uint16_t n = unicode_converter::to_hfs_plus_nfd(
            nfc.data(), 1, nfd.data(), static_cast<std::uint16_t>(nfd.size()));
        ASSERT_EQ(n, 2u);
        EXPECT_EQ(nfd[0], 0x0041);
        EXPECT_EQ(nfd[1], 0x0304);
    }
    // U+03AC GREEK SMALL LETTER ALPHA WITH TONOS
    {
        const std::array<std::uint16_t, 1> nfc = {0x03AC};
        std::array<std::uint16_t, 4> nfd{};
        const std::uint16_t n = unicode_converter::to_hfs_plus_nfd(
            nfc.data(), 1, nfd.data(), static_cast<std::uint16_t>(nfd.size()));
        ASSERT_EQ(n, 2u);
        EXPECT_EQ(nfd[0], 0x03B1);
        EXPECT_EQ(nfd[1], 0x0301);
    }
    // U+04D0 CYRILLIC CAPITAL LETTER A WITH BREVE
    {
        const std::array<std::uint16_t, 1> nfc = {0x04D0};
        std::array<std::uint16_t, 4> nfd{};
        const std::uint16_t n = unicode_converter::to_hfs_plus_nfd(
            nfc.data(), 1, nfd.data(), static_cast<std::uint16_t>(nfd.size()));
        ASSERT_EQ(n, 2u);
        EXPECT_EQ(nfd[0], 0x0410);
        EXPECT_EQ(nfd[1], 0x0306);
    }
}

TEST(hfs_plus_unicode, nfd_leaves_tn1150_excluded_ranges_alone)
{
    // U+24B6 CIRCLED LATIN CAPITAL LETTER A (in U+2000-U+2FFF)
    const std::array<std::uint16_t, 1> circled = {0x24B6};
    std::array<std::uint16_t, 4> out{};
    const std::uint16_t n = unicode_converter::to_hfs_plus_nfd(circled.data(), 1, out.data(),
                                                           static_cast<std::uint16_t>(out.size()));
    ASSERT_EQ(n, 1u);
    EXPECT_EQ(out[0], 0x24B6);

    // U+F900 CJK COMPATIBILITY IDEOGRAPH-F900
    const std::array<std::uint16_t, 1> cjk = {0xF900};
    const std::uint16_t n2 = unicode_converter::to_hfs_plus_nfd(cjk.data(), 1, out.data(),
                                                            static_cast<std::uint16_t>(out.size()));
    ASSERT_EQ(n2, 1u);
    EXPECT_EQ(out[0], 0xF900);
}

TEST(hfs_plus_unicode, utf8_to_hfs_plus_nfd)
{
    const char utf8[] = "\xC3\xA9"; // NFC e-acute
    std::array<std::uint16_t, 8> out{};
    const std::uint16_t n = unicode_converter::utf8_to_hfs_plus_utf16(
        utf8, out.data(), static_cast<std::uint16_t>(out.size()));
    ASSERT_EQ(n, 2u);
    EXPECT_EQ(out[0], 0x0065);
    EXPECT_EQ(out[1], 0x0301);
}

TEST(hfs_plus_unicode, fast_unicode_compare_nfd_case_insensitive)
{
    // NFC "É" vs NFD "e" + acute — after NFD + fold they compare equal.
    std::array<std::uint16_t, 4> a{};
    std::array<std::uint16_t, 4> b{};
    const std::uint16_t na = unicode_converter::utf8_to_hfs_plus_utf16(
        "\xC3\x89", a.data(), static_cast<std::uint16_t>(a.size())); // É
    const std::uint16_t nb = unicode_converter::utf8_to_hfs_plus_utf16(
        "\xC3\xA9", b.data(), static_cast<std::uint16_t>(b.size())); // é
    ASSERT_EQ(na, 2u);
    ASSERT_EQ(nb, 2u);
    EXPECT_EQ(unicode_converter::compare_utf16_be(a.data(), na, b.data(), nb, false), 0);
    EXPECT_NE(unicode_converter::compare_utf16_be(a.data(), na, b.data(), nb, true), 0);
}

TEST(hfs_plus_unicode, ignorables_hfs_plus_vs_hfsx)
{
    // "a" + ZWNJ + "b" vs "ab": equal when case-insensitive (ignorables skipped),
    // distinct when case-sensitive (HFSX binary).
    const std::array<std::uint16_t, 3> with_ign = {0x0061, 0x200C, 0x0062};
    const std::array<std::uint16_t, 2> plain = {0x0061, 0x0062};
    EXPECT_EQ(unicode_converter::compare_utf16_be(with_ign.data(), 3, plain.data(), 2, false), 0);
    EXPECT_NE(unicode_converter::compare_utf16_be(with_ign.data(), 3, plain.data(), 2, true), 0);
}

TEST(hfs_plus_unicode, utf8_hiragana_ga_to_nfd)
{
    const char utf8[] = "\xe3\x81\x8c"; // U+304C GA (NFC)
    std::array<std::uint16_t, 8> out{};
    const std::uint16_t n = unicode_converter::utf8_to_hfs_plus_utf16(
        utf8, out.data(), static_cast<std::uint16_t>(out.size()));
    ASSERT_EQ(n, 2u);
    EXPECT_EQ(out[0], 0x304B);
    EXPECT_EQ(out[1], 0x3099);
}

TEST(hfs_plus_unicode, nfd_decomposes_hiragana_katakana)
{
    // U+304C HIRAGANA LETTER GA -> KA + combining voiced sound mark
    {
        const std::array<std::uint16_t, 1> nfc = {0x304C};
        std::array<std::uint16_t, 4> nfd{};
        const std::uint16_t n = unicode_converter::to_hfs_plus_nfd(
            nfc.data(), 1, nfd.data(), static_cast<std::uint16_t>(nfd.size()));
        ASSERT_EQ(n, 2u);
        EXPECT_EQ(nfd[0], 0x304B);
        EXPECT_EQ(nfd[1], 0x3099);
    }
    // U+30AC KATAKANA LETTER GA
    {
        const std::array<std::uint16_t, 1> nfc = {0x30AC};
        std::array<std::uint16_t, 4> nfd{};
        const std::uint16_t n = unicode_converter::to_hfs_plus_nfd(
            nfc.data(), 1, nfd.data(), static_cast<std::uint16_t>(nfd.size()));
        ASSERT_EQ(n, 2u);
        EXPECT_EQ(nfd[0], 0x30AB);
        EXPECT_EQ(nfd[1], 0x3099);
    }
    // U+3071 HIRAGANA LETTER PA -> HA + semi-voiced
    {
        const std::array<std::uint16_t, 1> nfc = {0x3071};
        std::array<std::uint16_t, 4> nfd{};
        const std::uint16_t n = unicode_converter::to_hfs_plus_nfd(
            nfc.data(), 1, nfd.data(), static_cast<std::uint16_t>(nfd.size()));
        ASSERT_EQ(n, 2u);
        EXPECT_EQ(nfd[0], 0x306F);
        EXPECT_EQ(nfd[1], 0x309A);
    }
}

TEST(hfs_plus_unicode, nfd_decomposes_arabic_and_indic)
{
    // U+0622 ARABIC LETTER ALEF WITH MADDA ABOVE
    {
        const std::array<std::uint16_t, 1> nfc = {0x0622};
        std::array<std::uint16_t, 4> nfd{};
        const std::uint16_t n = unicode_converter::to_hfs_plus_nfd(
            nfc.data(), 1, nfd.data(), static_cast<std::uint16_t>(nfd.size()));
        ASSERT_EQ(n, 2u);
        EXPECT_EQ(nfd[0], 0x0627);
        EXPECT_EQ(nfd[1], 0x0653);
    }
    // U+0929 DEVANAGARI LETTER NNNA
    {
        const std::array<std::uint16_t, 1> nfc = {0x0929};
        std::array<std::uint16_t, 4> nfd{};
        const std::uint16_t n = unicode_converter::to_hfs_plus_nfd(
            nfc.data(), 1, nfd.data(), static_cast<std::uint16_t>(nfd.size()));
        ASSERT_EQ(n, 2u);
        EXPECT_EQ(nfd[0], 0x0928);
        EXPECT_EQ(nfd[1], 0x093C);
    }
}

TEST(hfs_plus_unicode, hangul_syllable_decomposes)
{
    // U+AC00 (가) -> U+1100 U+1161
    const std::array<std::uint16_t, 1> s = {0xAC00};
    std::array<std::uint16_t, 4> out{};
    const std::uint16_t n = unicode_converter::to_hfs_plus_nfd(s.data(), 1, out.data(),
                                                           static_cast<std::uint16_t>(out.size()));
    ASSERT_EQ(n, 2u);
    EXPECT_EQ(out[0], 0x1100);
    EXPECT_EQ(out[1], 0x1161);
}

TEST(hfs_plus_unicode, u10000_surrogate_pair)
{
    const char utf8[] = "\xF0\x90\x80\x80"; // U+10000
    std::array<std::uint16_t, 8> utf16{};
    const std::uint16_t units = unicode_converter::utf8_to_utf16_be(
        utf8, utf16.data(), static_cast<std::uint16_t>(utf16.size()));
    ASSERT_EQ(units, 2u);
    EXPECT_EQ(utf16[0], 0xD800);
    EXPECT_EQ(utf16[1], 0xDC00);
}

TEST(hfs_plus_unicode, utf8_rejects_truncated_multi_byte_sequence)
{
    // P2-12: a 2-byte lead byte with no continuation byte at all (string
    // ends right after it) must be rejected, not silently misdecoded.
    const char truncated[] = "a\xC2";
    std::array<std::uint16_t, 8> utf16{};
    EXPECT_EQ(unicode_converter::utf8_to_utf16_be(truncated, utf16.data(),
                                              static_cast<std::uint16_t>(utf16.size())),
              0u);
}

TEST(hfs_plus_unicode, utf8_rejects_bare_continuation_byte_as_lead_byte)
{
    // A stray continuation byte (0x80-0xBF) appearing where a lead byte is
    // expected must be rejected.
    const char bare[] = "\x80\x41";
    std::array<std::uint16_t, 8> utf16{};
    EXPECT_EQ(unicode_converter::utf8_to_utf16_be(bare, utf16.data(),
                                              static_cast<std::uint16_t>(utf16.size())),
              0u);
}

TEST(hfs_plus_unicode, utf8_rejects_invalid_continuation_byte)
{
    // P2-13: 0xC2 0x41 is a 2-byte lead byte followed by ASCII 'A', which is
    // not a valid 10xxxxxx continuation byte. Previously silently consumed
    // 'A' as part of the sequence (computing cp=0x0081) instead of rejecting
    // the malformed input.
    const char bad[] = "\xC2\x41";
    std::array<std::uint16_t, 8> utf16{};
    EXPECT_EQ(unicode_converter::utf8_to_utf16_be(bad, utf16.data(),
                                              static_cast<std::uint16_t>(utf16.size())),
              0u);
}

TEST(hfs_plus_unicode, utf8_rejects_overlong_two_byte_encoding)
{
    // 0xC0 0x81 is an overlong 2-byte encoding of ASCII 0x01.
    const char overlong[] = "\xC0\x81";
    std::array<std::uint16_t, 8> utf16{};
    EXPECT_EQ(unicode_converter::utf8_to_utf16_be(overlong, utf16.data(),
                                              static_cast<std::uint16_t>(utf16.size())),
              0u);
}

TEST(hfs_plus_unicode, utf8_rejects_three_byte_encoding_of_lone_surrogate)
{
    // P2-13: 0xED 0xA0 0x80 decodes to 0xD800, an unpaired high surrogate --
    // never valid in UTF-8. Previously accepted with no surrogate-validity
    // check, so utf8ToHfsPlusUtf16 could write a lone surrogate into an
    // on-disk catalog name.
    const char surrogate[] = "\xED\xA0\x80";
    std::array<std::uint16_t, 8> utf16{};
    EXPECT_EQ(unicode_converter::utf8_to_utf16_be(surrogate, utf16.data(),
                                              static_cast<std::uint16_t>(utf16.size())),
              0u);
}

TEST(hfs_plus_unicode, utf16_be_to_utf8_rejects_lone_surrogate)
{
    // Defense in depth for corrupted/foreign on-disk names: an unpaired
    // surrogate code unit must not be silently encoded as ill-formed UTF-8
    // via the ordinary cp-range dispatch.
    const std::array<std::uint16_t, 1> lone_high = {0xD800};
    char out[8];
    EXPECT_EQ(unicode_converter::utf16_be_to_utf8(lone_high.data(), 1, out, sizeof(out)),
              fs::k_fs_err_invalid);

    const std::array<std::uint16_t, 1> lone_low = {0xDC00};
    EXPECT_EQ(unicode_converter::utf16_be_to_utf8(lone_low.data(), 1, out, sizeof(out)),
              fs::k_fs_err_invalid);
}

TEST(hfs_plus_unicode, reorder_canonical_sorts_marks_by_combining_class)
{
    // P2-14/P3-14: a base character followed by two independently-ordered
    // combining marks (real CCC 230 then 220) must come out in canonical
    // order (220 before 230). This specifically exercises the
    // U+0316-U+031A CCC=220 fix -- that range previously fell through
    // combiningClass()'s default "return 0", so reorderCanonical()'s swap
    // condition (c0 != 0 && c1 != 0 && c0 > c1) never fired for it.
    const std::array<std::uint16_t, 3> in = {0x0061, 0x0301, 0x0316};
    std::array<std::uint16_t, 4> out{};
    const std::uint16_t n =
        unicode_converter::to_hfs_plus_nfd(in.data(), static_cast<std::uint16_t>(in.size()), out.data(),
                                       static_cast<std::uint16_t>(out.size()));
    ASSERT_EQ(n, 3u);
    EXPECT_EQ(out[0], 0x0061u);
    EXPECT_EQ(out[1], 0x0316u);
    EXPECT_EQ(out[2], 0x0301u);

    // The already-canonical order must round-trip unchanged.
    const std::array<std::uint16_t, 3> already = {0x0061, 0x0316, 0x0301};
    std::array<std::uint16_t, 4> out2{};
    const std::uint16_t n2 =
        unicode_converter::to_hfs_plus_nfd(already.data(), static_cast<std::uint16_t>(already.size()),
                                       out2.data(), static_cast<std::uint16_t>(out2.size()));
    ASSERT_EQ(n2, 3u);
    EXPECT_EQ(out2[0], 0x0061u);
    EXPECT_EQ(out2[1], 0x0316u);
    EXPECT_EQ(out2[2], 0x0301u);
}
