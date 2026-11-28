// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// UTF-8 <-> UTF-16 helpers with Apple HFS+ NFD + FastUnicodeCompare.
// Flash-resident TN1150 tables; static scratch for normalize. No heap.
// Thread safety: FS layer serializes access (shared NFD scratch).

#include "fs/hfsplus/on_disk.hpp"

#include <cstdint>

namespace fs
{
namespace hfsplus
{
class unicode_converter
{
public:
    // Returns UTF-16 length, or 0 on failure. out holds host-endian code units
    // (catalog encode stores them big-endian on disk).
    static std::uint16_t utf8_to_utf16_be(const char* utf8, std::uint16_t* out_be,
                                       std::uint16_t max_units);

    // UTF-8 -> UTF-16 -> HFS+ NFD. Rejects results longer than maxUnits.
    static std::uint16_t utf8_to_hfs_plus_utf16(const char* utf8, std::uint16_t* out,
                                            std::uint16_t max_units);

    // Canonical decompose + reorder (HFS+). Returns length or 0 on failure.
    static std::uint16_t to_hfs_plus_nfd(const std::uint16_t* in, std::uint16_t in_len,
                                      std::uint16_t* out, std::uint16_t max_out);

    // Returns bytes written excluding NUL, or negative error.
    [[nodiscard]] static std::int32_t utf16_be_to_utf8(const std::uint16_t* in_be, std::uint16_t units,
                                                    char* out, std::uint32_t out_max);

    // Case-insensitive: FastUnicodeCompare (fold + skip ignorables).
    // Case-sensitive (HFSX): binary compare; ignorables are significant.
    static int compare_utf16_be(const std::uint16_t* a, std::uint16_t a_len, const std::uint16_t* b,
                              std::uint16_t b_len, bool case_sensitive);

    // FastUnicodeCompare fold. Returns 0 for ignorable characters.
    static std::uint16_t case_fold(std::uint16_t cu);
};

} // namespace hfsplus
} // namespace fs
