// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file decmpfs.hpp
/// @brief Apple decmpfs compressed-file attribute.

// Apple HFS+/APFS transparent compression attribute (`com.apple.decmpfs`).
// Codecs: type 1; type 3 zlib (+ 0xFF stored); type 4 zlib resource fork;
// type 7 LZVN inline (+ 0x06 stored); type 8 LZVN resource fork;
// type 11 LZFSE inline; type 12 LZFSE resource fork.
// Uncompressed size is capped at k_decmpfs_max_uncompressed (CCM budget).

#include "atlas/hfsplus/compat_types.hpp"

#include <cstdint>

namespace atlas::hfsplus
{
/// @brief Decmpfs xattr name.
static constexpr const char* k_decmpfs_xattr_name = "com.apple.decmpfs";
/// @brief Acl security xattr name.
static constexpr const char* k_acl_security_xattr_name = "com.apple.system.Security";

/// @brief On-disk magic is LE `cmpf` (bytes `66 70 6d 63` / ASCII "fpmc").
static constexpr std::uint32_t k_decmpfs_magic = 0x636d7066u;
/// @brief Decmpfs header size.
static constexpr std::uint32_t k_decmpfs_header_size = 16;
/// @brief Decmpfs type uncompressed inline.
static constexpr std::uint32_t k_decmpfs_type_uncompressed_inline = 1;
/// @brief Decmpfs type zlib inline.
static constexpr std::uint32_t k_decmpfs_type_zlib_inline = 3;
/// @brief Decmpfs type zlib resource.
static constexpr std::uint32_t k_decmpfs_type_zlib_resource = 4;
/// @brief Decmpfs type lzvn inline.
static constexpr std::uint32_t k_decmpfs_type_lzvn_inline = 7;
/// @brief Decmpfs type lzvn resource.
static constexpr std::uint32_t k_decmpfs_type_lzvn_resource = 8;
/// @brief Decmpfs type lzfse inline.
static constexpr std::uint32_t k_decmpfs_type_lzfse_inline = 11;
/// @brief Decmpfs type lzfse resource.
static constexpr std::uint32_t k_decmpfs_type_lzfse_resource = 12;
/// @brief Decmpfs stored marker.
static constexpr std::uint8_t k_decmpfs_stored_marker = 0xFFu;
/// @brief Decmpfs lzvn stored marker.
static constexpr std::uint8_t k_decmpfs_lzvn_stored_marker = 0x06u;
/// @brief Per Apple chunk size for resource-fork compressed files.
static constexpr std::uint32_t k_decmpfs_chunk_size = 65536u;
// Max logical size we expand into the volume cache (CCM / host BSS).
// Fits in remaining .fatfs_buf after LZFSE/B-tree scratch and the Hot
// Files node buffer (STM32F4 CCM is 64 KiB). F207 (no CCM) overrides
// via ATLAS_DECMPFS_MAX_UNCOMPRESSED.
#ifndef ATLAS_DECMPFS_MAX_UNCOMPRESSED
#define ATLAS_DECMPFS_MAX_UNCOMPRESSED 8192
#endif
/// @brief Decmpfs max uncompressed.
static constexpr std::uint32_t k_decmpfs_max_uncompressed =
    static_cast<std::uint32_t>(ATLAS_DECMPFS_MAX_UNCOMPRESSED);
/// @brief Uf compressed.
static constexpr std::uint8_t k_uf_compressed = 0x20;

/// @brief decmpfs attribute header.
// ── types ────────────────────────────────────────────────────
struct decmpfs_header
{
    std::uint32_t magic = 0;
    std::uint32_t compression_type = 0;
    std::uint64_t uncompressed_size = 0;
};

/// @brief Decode a decmpfs attribute header.
/// @param attr Directory attributes.
/// @param attr_len Attribute length in bytes.
/// @param out Result written on success.
/// @return k_ok on success, or a negative error code.
// ── parse ────────────────────────────────────────────────────
[[nodiscard]] std::int32_t parse_decmpfs_header(const std::uint8_t* attr, std::uint32_t attr_len,
                                                decmpfs_header& out);

/// @brief Report whether the payload is in the resource fork.
/// @param compression_type Compression algorithm.
/// @return True when it is resource.
[[nodiscard]] bool decmpfs_type_is_resource(std::uint32_t compression_type);
/// @brief Report whether the payload is inline.
/// @param compression_type Compression algorithm.
/// @return True when it is inline.
[[nodiscard]] bool decmpfs_type_is_inline(std::uint32_t compression_type);

/// @brief Decompress inline payload (types 1/3/7/11) into `out`.
/// @param attr Directory attributes.
/// @param attr_len Attribute length in bytes.
/// @param out Result written on success.
/// @param out_max Capacity of the output buffer.
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t decompress_decmpfs_inline(const std::uint8_t* attr,
                                                     std::uint32_t attr_len, std::uint8_t* out,
                                                     std::uint32_t out_max, std::uint8_t* lzfse_scratch = nullptr, std::uint32_t lzfse_scratch_size = 0U);

/// @brief Decompress resource-fork payload (types 4/8/12) into `out`.
/// @param compression_type Compression algorithm.
/// @param uncompressed_size Uncompressed size in bytes.
/// @param rsrc Resource fork bytes.
/// @param rsrc_len Resource fork length in bytes.
/// @param out Result written on success.
/// @param out_max Capacity of the output buffer.
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t decompress_decmpfs_resource(std::uint32_t compression_type,
                                                       std::uint64_t uncompressed_size,
                                                       const std::uint8_t* rsrc,
                                                       std::uint32_t rsrc_len, std::uint8_t* out,
                                                       std::uint32_t out_max, std::uint8_t* lzfse_scratch = nullptr, std::uint32_t lzfse_scratch_size = 0U);

/// @brief Encode an uncompressed inline decmpfs attribute.
/// @param payload Record payload.
/// @param payload_len Payload length in bytes.
/// @param out Result written on success.
/// @param out_max Capacity of the output buffer.
/// @param out_len Number of bytes written.
/// @return k_ok on success, or a negative error code.
// ── encode ───────────────────────────────────────────────────
[[nodiscard]] std::int32_t encode_decmpfs_type1(const std::uint8_t* payload,
                                                std::uint32_t payload_len, std::uint8_t* out,
                                                std::uint32_t out_max, std::uint32_t& out_len);

/// @brief Encode a compressed resource-fork decmpfs attribute.
/// @param payload Record payload.
/// @param payload_len Payload length in bytes.
/// @param out Result written on success.
/// @param out_max Capacity of the output buffer.
/// @param out_len Number of bytes written.
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t encode_decmpfs_type3_stored(const std::uint8_t* payload,
                                                       std::uint32_t payload_len, std::uint8_t* out,
                                                       std::uint32_t out_max,
                                                       std::uint32_t& out_len);

/// @brief Header-only attribute for resource-fork compression types.
/// @param compression_type Compression algorithm.
/// @param uncompressed_size Uncompressed size in bytes.
/// @param out Result written on success.
/// @param out_max Capacity of the output buffer.
/// @param out_len Number of bytes written.
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t encode_decmpfs_resource_header(std::uint32_t compression_type,
                                                          std::uint64_t uncompressed_size,
                                                          std::uint8_t* out, std::uint32_t out_max,
                                                          std::uint32_t& out_len);

} // namespace atlas::hfsplus
