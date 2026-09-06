#include "fs/hfsplus/Unicode.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

namespace
{
    using fs::hfsplus::UnicodeConverter;
}  // namespace

TEST(HfsPlusUnicode, Utf8AsciiRoundTrip)
{
    const char *ascii = "HelloHFS";
    std::array<std::uint16_t, 32> utf16{};
    const std::uint16_t units = UnicodeConverter::utf8ToUtf16Be(
        ascii, utf16.data(), static_cast<std::uint16_t>(utf16.size()));
    ASSERT_EQ(units, 8u);
    EXPECT_EQ(utf16[0], 0x0048);
    EXPECT_EQ(utf16[4], 0x006F);

    char out[32] = {};
    const std::int32_t nbytes = UnicodeConverter::utf16BeToUtf8(
        utf16.data(), units, out, static_cast<std::uint32_t>(sizeof(out)));
    ASSERT_GE(nbytes, 0);
    EXPECT_STREQ(out, ascii);
}

TEST(HfsPlusUnicode, Utf8MultiByteRoundTrip)
{
    const char utf8[] = "\xC3\xA9\xC3\xA8";  // e-acute, e-grave
    std::array<std::uint16_t, 8> utf16{};
    const std::uint16_t units = UnicodeConverter::utf8ToUtf16Be(
        utf8, utf16.data(), static_cast<std::uint16_t>(utf16.size()));
    ASSERT_EQ(units, 2u);
    EXPECT_EQ(utf16[0], 0x00E9);
    EXPECT_EQ(utf16[1], 0x00E8);

    char out[16] = {};
    const std::int32_t nbytes = UnicodeConverter::utf16BeToUtf8(
        utf16.data(), units, out, static_cast<std::uint32_t>(sizeof(out)));
    ASSERT_GE(nbytes, 0);
    EXPECT_EQ(std::memcmp(out, utf8, 4), 0);
}

TEST(HfsPlusUnicode, SurrogatePairRoundTrip)
{
    const char utf8[] = "\xF0\x9F\x92\xA9";  // U+1F4A9
    std::array<std::uint16_t, 8> utf16{};
    const std::uint16_t units = UnicodeConverter::utf8ToUtf16Be(
        utf8, utf16.data(), static_cast<std::uint16_t>(utf16.size()));
    ASSERT_EQ(units, 2u);
    EXPECT_EQ(utf16[0], 0xD83D);
    EXPECT_EQ(utf16[1], 0xDCA9);

    char out[8] = {};
    const std::int32_t nbytes = UnicodeConverter::utf16BeToUtf8(
        utf16.data(), units, out, static_cast<std::uint32_t>(sizeof(out)));
    ASSERT_EQ(nbytes, 4);
    EXPECT_EQ(std::memcmp(out, utf8, 4), 0);
}

TEST(HfsPlusUnicode, CompareUtf16BeCaseFold)
{
    const std::array<std::uint16_t, 4> lower = {0x0066, 0x006F, 0x006F, 0x0062};
    const std::array<std::uint16_t, 4> upper = {0x0046, 0x004F, 0x004F, 0x0042};

    EXPECT_EQ(UnicodeConverter::compareUtf16Be(lower.data(), 4, upper.data(), 4, false), 0);
    EXPECT_GT(UnicodeConverter::compareUtf16Be(lower.data(), 4, upper.data(), 4, true), 0);
    EXPECT_LT(UnicodeConverter::compareUtf16Be(upper.data(), 4, lower.data(), 4, true), 0);
}

TEST(HfsPlusUnicode, CaseFoldAscii)
{
    EXPECT_EQ(UnicodeConverter::caseFold(static_cast<std::uint16_t>('a')),
              static_cast<std::uint16_t>('A'));
    EXPECT_EQ(UnicodeConverter::caseFold(static_cast<std::uint16_t>('Z')),
              static_cast<std::uint16_t>('Z'));
    EXPECT_EQ(UnicodeConverter::caseFold(0x00E9), 0x00C9);
}

TEST(HfsPlusUnicode, NfdDecomposesLatin1)
{
    const std::array<std::uint16_t, 1> nfc = {0x00E9};  // e-acute
    std::array<std::uint16_t, 4> nfd{};
    const std::uint16_t n =
        UnicodeConverter::toHfsPlusNfd(nfc.data(), 1, nfd.data(), static_cast<std::uint16_t>(nfd.size()));
    ASSERT_EQ(n, 2u);
    EXPECT_EQ(nfd[0], 0x0065);
    EXPECT_EQ(nfd[1], 0x0301);
}

TEST(HfsPlusUnicode, Utf8ToHfsPlusNfd)
{
    const char utf8[] = "\xC3\xA9";  // NFC e-acute
    std::array<std::uint16_t, 8> out{};
    const std::uint16_t n = UnicodeConverter::utf8ToHfsPlusUtf16(
        utf8, out.data(), static_cast<std::uint16_t>(out.size()));
    ASSERT_EQ(n, 2u);
    EXPECT_EQ(out[0], 0x0065);
    EXPECT_EQ(out[1], 0x0301);
}

TEST(HfsPlusUnicode, FastUnicodeCompareNfdCaseInsensitive)
{
    // NFC "É" vs NFD "e" + acute — after NFD + fold they compare equal.
    std::array<std::uint16_t, 4> a{};
    std::array<std::uint16_t, 4> b{};
    const std::uint16_t na = UnicodeConverter::utf8ToHfsPlusUtf16(
        "\xC3\x89", a.data(), static_cast<std::uint16_t>(a.size()));  // É
    const std::uint16_t nb = UnicodeConverter::utf8ToHfsPlusUtf16(
        "\xC3\xA9", b.data(), static_cast<std::uint16_t>(b.size()));  // é
    ASSERT_EQ(na, 2u);
    ASSERT_EQ(nb, 2u);
    EXPECT_EQ(UnicodeConverter::compareUtf16Be(a.data(), na, b.data(), nb, false), 0);
    EXPECT_NE(UnicodeConverter::compareUtf16Be(a.data(), na, b.data(), nb, true), 0);
}

TEST(HfsPlusUnicode, HangulSyllableDecomposes)
{
    // U+AC00 (가) -> U+1100 U+1161
    const std::array<std::uint16_t, 1> s = {0xAC00};
    std::array<std::uint16_t, 4> out{};
    const std::uint16_t n =
        UnicodeConverter::toHfsPlusNfd(s.data(), 1, out.data(), static_cast<std::uint16_t>(out.size()));
    ASSERT_EQ(n, 2u);
    EXPECT_EQ(out[0], 0x1100);
    EXPECT_EQ(out[1], 0x1161);
}

TEST(HfsPlusUnicode, U10000SurrogatePair)
{
    const char utf8[] = "\xF0\x90\x80\x80";  // U+10000
    std::array<std::uint16_t, 8> utf16{};
    const std::uint16_t units = UnicodeConverter::utf8ToUtf16Be(
        utf8, utf16.data(), static_cast<std::uint16_t>(utf16.size()));
    ASSERT_EQ(units, 2u);
    EXPECT_EQ(utf16[0], 0xD800);
    EXPECT_EQ(utf16[1], 0xDC00);
}
