// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file unicode.hpp
/// @brief HFS+ UTF-8 and UTF-16 conversion (TN1150).

// UTF-8 <-> UTF-16 helpers with Apple HFS+ NFD + FastUnicodeCompare.
// Flash-resident TN1150 tables; static scratch for normalize. No heap.
// Thread safety: FS layer serializes access (shared NFD scratch).

#include "fs/hfsplus/on_disk.hpp"

#include <cstdint>

namespace elysium
{
namespace fs
{
namespace hfsplus
{
/// @brief Converts UTF-8 and HFS+ UTF-16.
class unicode_converter
{
public:
    /// @brief Returns UTF-16 length, or 0 on failure. out holds host-endian code units (catalog
    /// encode stores them big-endian on disk).
    /// @param utf8 UTF-8 bytes.
    /// @param out_be Big-endian bytes written on success.
    /// @param max_units Capacity in UTF-16 units.
    // ── encode ───────────────────────────────────────────────
    static std::uint16_t utf8_to_utf16_be(const char* utf8, std::uint16_t* out_be,
                                          std::uint16_t max_units);

    /// @brief UTF-8 -> UTF-16 -> HFS+ NFD. Rejects results longer than max_units.
    /// @param utf8 UTF-8 bytes.
    /// @param out Result written on success.
    /// @param max_units Capacity in UTF-16 units.
    /// @return The number of UTF-16 units written.
    static std::uint16_t utf8_to_hfs_plus_utf16(const char* utf8, std::uint16_t* out,
                                                std::uint16_t max_units);

    /// @brief Canonical decompose + reorder (HFS+). Returns length or 0 on failure.
    /// @param in Input bytes.
    /// @param in_len Input length in bytes.
    /// @param out Result written on success.
    /// @param max_out Output capacity.
    /// @return The UTF-16 unit in HFS+ normalization.
    static std::uint16_t to_hfs_plus_nfd(const std::uint16_t* in, std::uint16_t in_len,
                                         std::uint16_t* out, std::uint16_t max_out);

    /// @brief Returns bytes written excluding NUL, or negative error.
    /// @param in_be Big-endian input.
    /// @param units UTF-16 units.
    /// @param out Result written on success.
    /// @param out_max Capacity of the output buffer.
    // ── decode ───────────────────────────────────────────────
    [[nodiscard]] static std::int32_t utf16_be_to_utf8(const std::uint16_t* in_be,
                                                       std::uint16_t units, char* out,
                                                       std::uint32_t out_max);

    /// @brief Case-insensitive: FastUnicodeCompare (fold + skip ignorables). Case-sensitive (HFSX):
    /// binary compare; ignorables are significant.
    /// @param a Key being compared.
    /// @param a_len Length of the first value.
    /// @param b Key being compared against.
    /// @param b_len Length of the second value.
    /// @param case_sensitive True for a case-sensitive HFSX volume.
    /// @return Less than zero, zero, or greater than zero.
    // ── compare ──────────────────────────────────────────────
    static int compare_utf16_be(const std::uint16_t* a, std::uint16_t a_len, const std::uint16_t* b,
                                std::uint16_t b_len, bool case_sensitive);

    /// @brief FastUnicodeCompare fold. Returns 0 for ignorable characters.
    /// @param cu Unicode code unit.
    /// @return The case-folded UTF-16 unit.
    [[nodiscard]] static std::uint16_t case_fold(std::uint16_t cu);
};

} // namespace hfsplus
} // namespace fs
} // namespace elysium
