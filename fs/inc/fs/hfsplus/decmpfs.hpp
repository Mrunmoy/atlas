// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// Apple HFS+/APFS transparent compression attribute (`com.apple.decmpfs`).
// Codecs: type 1; type 3 zlib (+ 0xFF stored); type 4 zlib resource fork;
// type 7 LZVN inline (+ 0x06 stored); type 8 LZVN resource fork;
// type 11 LZFSE inline; type 12 LZFSE resource fork.
// Uncompressed size is capped at kDecmpfsMaxUncompressed (CCM budget).

#include "fs/types.hpp"

#include <cstdint>

namespace fs
{
namespace hfsplus
{
static constexpr const char* k_decmpfs_xattr_name = "com.apple.decmpfs";
static constexpr const char* k_acl_security_xattr_name = "com.apple.system.Security";

// On-disk magic is LE `cmpf` (bytes `66 70 6d 63` / ASCII "fpmc").
static constexpr std::uint32_t k_decmpfs_magic = 0x636d7066u;
static constexpr std::uint32_t k_decmpfs_header_size = 16;
static constexpr std::uint32_t k_decmpfs_type_uncompressed_inline = 1;
static constexpr std::uint32_t k_decmpfs_type_zlib_inline = 3;
static constexpr std::uint32_t k_decmpfs_type_zlib_resource = 4;
static constexpr std::uint32_t k_decmpfs_type_lzvn_inline = 7;
static constexpr std::uint32_t k_decmpfs_type_lzvn_resource = 8;
static constexpr std::uint32_t k_decmpfs_type_lzfse_inline = 11;
static constexpr std::uint32_t k_decmpfs_type_lzfse_resource = 12;
static constexpr std::uint8_t k_decmpfs_stored_marker = 0xFFu;
static constexpr std::uint8_t k_decmpfs_lzvn_stored_marker = 0x06u;
// Per Apple chunk size for resource-fork compressed files.
static constexpr std::uint32_t k_decmpfs_chunk_size = 65536u;
// Max logical size we expand into the volume cache (CCM / host BSS).
// Fits in remaining .fatfs_buf after LZFSE/B-tree scratch and the Hot
// Files node buffer (STM32F4 CCM is 64 KiB). F207 (no CCM) overrides
// via MSOS_DECMPFS_MAX_UNCOMPRESSED.
#ifndef MSOS_DECMPFS_MAX_UNCOMPRESSED
#define MSOS_DECMPFS_MAX_UNCOMPRESSED 8192
#endif
static constexpr std::uint32_t k_decmpfs_max_uncompressed =
    static_cast<std::uint32_t>(MSOS_DECMPFS_MAX_UNCOMPRESSED);
static constexpr std::uint8_t k_uf_compressed = 0x20;

struct decmpfs_header
{
    std::uint32_t magic = 0;
    std::uint32_t compression_type = 0;
    std::uint64_t uncompressed_size = 0;
};

[[nodiscard]] std::int32_t parse_decmpfs_header(const std::uint8_t* attr, std::uint32_t attr_len,
                                              decmpfs_header& out);

[[nodiscard]] bool decmpfs_type_is_resource(std::uint32_t compression_type);
[[nodiscard]] bool decmpfs_type_is_inline(std::uint32_t compression_type);

// Decompress inline payload (types 1/3/7/11) into `out`.
[[nodiscard]] std::int32_t decompress_decmpfs_inline(const std::uint8_t* attr, std::uint32_t attr_len,
                                                   std::uint8_t* out, std::uint32_t out_max);

// Decompress resource-fork payload (types 4/8/12) into `out`.
[[nodiscard]] std::int32_t decompress_decmpfs_resource(std::uint32_t compression_type,
                                                     std::uint64_t uncompressed_size,
                                                     const std::uint8_t* rsrc,
                                                     std::uint32_t rsrc_len, std::uint8_t* out,
                                                     std::uint32_t out_max);

[[nodiscard]] std::int32_t encode_decmpfs_type1(const std::uint8_t* payload, std::uint32_t payload_len,
                                              std::uint8_t* out, std::uint32_t out_max,
                                              std::uint32_t& out_len);

[[nodiscard]] std::int32_t encode_decmpfs_type3_stored(const std::uint8_t* payload,
                                                    std::uint32_t payload_len, std::uint8_t* out,
                                                    std::uint32_t out_max, std::uint32_t& out_len);

// Header-only attribute for resource-fork compression types.
[[nodiscard]] std::int32_t encode_decmpfs_resource_header(std::uint32_t compression_type,
                                                       std::uint64_t uncompressed_size,
                                                       std::uint8_t* out, std::uint32_t out_max,
                                                       std::uint32_t& out_len);

} // namespace hfsplus
} // namespace fs
