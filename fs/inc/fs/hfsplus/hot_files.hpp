// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file hot_files.hpp
/// @brief HFS+ hot files B-tree.

// Hot Files B-tree helpers (TN1150 / Apple HotFileKey + hot_files_info).

#include "fs/hfsplus/on_disk.hpp"
#include "fs/types.hpp"

#include <cstdint>

namespace elysium
{
namespace fs
{
namespace hfsplus
{
/// @brief Encode HotFileKey bytes after the B-tree keyLength field.
/// @param fork_type Data or resource fork.
/// @param temperature Hot file temperature.
/// @param file_id Catalog node id of the file.
/// @param out10 Ten-byte key written on success.
// ── keys ─────────────────────────────────────────────────────
void encode_hot_file_key(std::uint8_t fork_type, std::uint32_t temperature, std::uint32_t file_id,
                         std::uint8_t* out10);

/// @brief Compare hot file key.
/// @param a Key being compared.
/// @param a_len Length of the first value.
/// @param b Key being compared against.
/// @param b_len Length of the second value.
/// @param ctx Caller context.
/// @return Less than zero, zero, or greater than zero.
int hot_file_key_compare(const std::uint8_t* a, std::uint16_t a_len, const std::uint8_t* b,
                         std::uint16_t b_len, void* ctx);

/// @brief Encode the hot-files info record.
/// @param info Hot files info.
/// @param out32 Thirty-two-byte info record written on success.
// ── info ─────────────────────────────────────────────────────
void encode_hot_files_info(const hot_files_info& info, std::uint8_t* out32);
/// @brief Decode the hot-files info record.
/// @param in32 Thirty-two-byte info record.
/// @param out Result written on success.
void decode_hot_files_info(const std::uint8_t* in32, hot_files_info& out);

} // namespace hfsplus
} // namespace fs
} // namespace elysium
