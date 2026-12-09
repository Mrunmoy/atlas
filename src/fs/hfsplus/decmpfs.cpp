// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/decmpfs.hpp"

#include "atlas/hfsplus/endian.hpp"
#include "atlas/hfsplus/fs_ccm_scratch.hpp"
#include "atlas_lzfse_inflate.h"
#include "atlas_lzvn_inflate.h"
#include "atlas_zlib_inflate.h"

#include <cstring>

namespace atlas::hfsplus
{
namespace
{
void store_le32(void* p, std::uint32_t v)
{
    std::uint8_t* b = static_cast<std::uint8_t*>(p);
    b[0] = static_cast<std::uint8_t>(v & 0xffu);
    b[1] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
    b[2] = static_cast<std::uint8_t>((v >> 16) & 0xffu);
    b[3] = static_cast<std::uint8_t>((v >> 24) & 0xffu);
}

void store_le64(void* p, std::uint64_t v)
{
    store_le32(p, static_cast<std::uint32_t>(v & 0xffffffffu));
    store_le32(static_cast<std::uint8_t*>(p) + 4, static_cast<std::uint32_t>(v >> 32));
}

std::uint32_t read_be32(const std::uint8_t* p)
{
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

std::int32_t inflate_zlib(const std::uint8_t* src, std::uint32_t src_len, std::uint8_t* dst,
                          std::uint32_t dst_max, std::uint32_t want)
{
    const size_t got = atlas_zlib_inflate(src, src_len, dst, dst_max);
    if (got == static_cast<size_t>(-1) || got != want)
    {
        return k_fs_err_corrupt;
    }
    return static_cast<std::int32_t>(want);
}

std::int32_t inflate_lzvn(const std::uint8_t* src, std::uint32_t src_len, std::uint8_t* dst,
                          std::uint32_t want)
{
    const size_t got = atlas_lzvn_inflate(src, src_len, dst, want);
    if (got == static_cast<size_t>(-1) || got != want)
    {
        return k_fs_err_corrupt;
    }
    return static_cast<std::int32_t>(want);
}

std::int32_t inflate_lzfse(const std::uint8_t* src, std::uint32_t src_len, std::uint8_t* dst,
                           std::uint32_t dst_max, std::uint32_t want, std::uint8_t* lzfse_scratch,
                           std::uint32_t lzfse_scratch_size)
{
    const size_t need_scratch = atlas_lzfse_scratch_size();
    if (lzfse_scratch == nullptr || need_scratch > lzfse_scratch_size)
    {
        return k_fs_err_invalid;
    }
    const size_t got = atlas_lzfse_inflate(src, src_len, dst, dst_max, lzfse_scratch, need_scratch);
    if (got == static_cast<size_t>(-1) || got != want)
    {
        return k_fs_err_corrupt;
    }
    return static_cast<std::int32_t>(want);
}

std::int32_t decode_zlib_resource(const std::uint8_t* rsrc, std::uint32_t rsrc_len,
                                  std::uint32_t want, std::uint8_t* out)
{
    if (rsrc_len < 16)
    {
        return k_fs_err_corrupt;
    }
    const std::uint32_t header_size = read_be32(rsrc);
    if (header_size > rsrc_len || header_size + 4u > rsrc_len)
    {
        return k_fs_err_corrupt;
    }
    const std::uint32_t table = header_size + 4u;
    if (table + 4u > rsrc_len)
    {
        return k_fs_err_corrupt;
    }
    const std::uint32_t num_blocks = load_le32(rsrc + table);
    if (num_blocks == 0 || num_blocks > 256u)
    {
        return k_fs_err_corrupt;
    }
    if (table + 4u + num_blocks * 8u > rsrc_len)
    {
        return k_fs_err_corrupt;
    }

    std::uint32_t produced = 0;
    for (std::uint32_t i = 0; i < num_blocks; ++i)
    {
        if (produced >= want)
        {
            break;
        }
        const std::uint8_t* ent = rsrc + table + 4u + i * 8u;
        const std::uint32_t off = load_le32(ent);
        const std::uint32_t sz = load_le32(ent + 4);
        if (off > rsrc_len - table || sz > rsrc_len - table - off)
        {
            return k_fs_err_corrupt;
        }
        const std::uint8_t* block = rsrc + table + off;
        const std::uint32_t chunk_want =
            ((want - produced) > k_decmpfs_chunk_size) ? k_decmpfs_chunk_size : (want - produced);

        if (sz > 0 && block[0] == k_decmpfs_stored_marker)
        {
            if (sz - 1u < chunk_want)
            {
                return k_fs_err_corrupt;
            }
            std::memcpy(out + produced, block + 1, chunk_want);
        }
        else
        {
            const std::int32_t ir = inflate_zlib(block, sz, out + produced, chunk_want, chunk_want);
            if (ir < 0)
            {
                return ir;
            }
        }
        produced += chunk_want;
    }
    if (produced != want)
    {
        return k_fs_err_corrupt;
    }
    return static_cast<std::int32_t>(want);
}

std::int32_t decode_chunked_resource(std::uint32_t compression_type, const std::uint8_t* rsrc,
                                     std::uint32_t rsrc_len, std::uint32_t want, std::uint8_t* out,
                                     std::uint8_t* lzfse_scratch, std::uint32_t lzfse_scratch_size)
{
    if (rsrc_len < 8)
    {
        return k_fs_err_corrupt;
    }
    const std::uint32_t header_size = load_le32(rsrc);
    if (header_size < 8 || header_size > rsrc_len || (header_size % 4u) != 0)
    {
        return k_fs_err_corrupt;
    }
    const std::uint32_t n_slots = (header_size / 4u) - 1u;
    std::uint32_t produced = 0;
    std::uint32_t src = header_size;
    for (std::uint32_t i = 0; i < n_slots; ++i)
    {
        if (produced >= want)
        {
            break;
        }
        const std::uint32_t end = load_le32(rsrc + 4u + i * 4u);
        if (end < src || end > rsrc_len)
        {
            return k_fs_err_corrupt;
        }
        const std::uint8_t* chunk = rsrc + src;
        const std::uint32_t chunk_len = end - src;
        const std::uint32_t chunk_want =
            ((want - produced) > k_decmpfs_chunk_size) ? k_decmpfs_chunk_size : (want - produced);

        std::int32_t ir = k_fs_err_invalid;
        if (compression_type == k_decmpfs_type_lzvn_resource)
        {
            ir = inflate_lzvn(chunk, chunk_len, out + produced, chunk_want);
        }
        else if (compression_type == k_decmpfs_type_lzfse_resource)
        {
            ir = inflate_lzfse(chunk, chunk_len, out + produced, chunk_want, chunk_want,
                               lzfse_scratch, lzfse_scratch_size);
        }
        else
        {
            return k_fs_err_invalid;
        }
        if (ir < 0)
        {
            return ir;
        }
        produced += chunk_want;
        src = end;
    }
    if (produced != want)
    {
        return k_fs_err_corrupt;
    }
    return static_cast<std::int32_t>(want);
}
} // namespace

bool decmpfs_type_is_resource(std::uint32_t compression_type)
{
    return compression_type == k_decmpfs_type_zlib_resource ||
           compression_type == k_decmpfs_type_lzvn_resource ||
           compression_type == k_decmpfs_type_lzfse_resource;
}

bool decmpfs_type_is_inline(std::uint32_t compression_type)
{
    return compression_type == k_decmpfs_type_uncompressed_inline ||
           compression_type == k_decmpfs_type_zlib_inline ||
           compression_type == k_decmpfs_type_lzvn_inline ||
           compression_type == k_decmpfs_type_lzfse_inline;
}

// ── parse ────────────────────────────────────────────────────
std::int32_t parse_decmpfs_header(const std::uint8_t* attr, std::uint32_t attr_len,
                                  decmpfs_header& out)
{
    if (attr == nullptr || attr_len < k_decmpfs_header_size)
    {
        return k_fs_err_corrupt;
    }

    out.magic = load_le32(attr);
    out.compression_type = load_le32(attr + 4);
    out.uncompressed_size = load_le64(attr + 8);
    if (out.magic != k_decmpfs_magic)
    {
        return k_fs_err_corrupt;
    }
    if (out.uncompressed_size > k_decmpfs_max_uncompressed)
    {
        return k_fs_err_invalid;
    }
    return k_fs_ok;
}

std::int32_t decompress_decmpfs_inline(const std::uint8_t* attr, std::uint32_t attr_len,
                                       std::uint8_t* out, std::uint32_t out_max,
                                       std::uint8_t* lzfse_scratch,
                                       std::uint32_t lzfse_scratch_size)
{
    decmpfs_header hdr{};
    const std::int32_t ph = parse_decmpfs_header(attr, attr_len, hdr);
    if (ph != k_fs_ok)
    {
        return ph;
    }
    if (!decmpfs_type_is_inline(hdr.compression_type))
    {
        return k_fs_err_invalid;
    }
    if (out == nullptr || out_max < hdr.uncompressed_size)
    {
        return k_fs_err_invalid;
    }

    const std::uint8_t* payload = attr + k_decmpfs_header_size;
    const std::uint32_t payload_len = attr_len - k_decmpfs_header_size;
    const std::uint32_t want = static_cast<std::uint32_t>(hdr.uncompressed_size);

    if (hdr.compression_type == k_decmpfs_type_uncompressed_inline)
    {
        if (payload_len < want)
        {
            return k_fs_err_corrupt;
        }
        if (want > 0)
        {
            std::memcpy(out, payload, want);
        }
        return static_cast<std::int32_t>(want);
    }

    if (hdr.compression_type == k_decmpfs_type_zlib_inline)
    {
        if (payload_len == 0)
        {
            return k_fs_err_corrupt;
        }
        if (payload[0] == k_decmpfs_stored_marker)
        {
            if (payload_len - 1u < want)
            {
                return k_fs_err_corrupt;
            }
            if (want > 0)
            {
                std::memcpy(out, payload + 1, want);
            }
            return static_cast<std::int32_t>(want);
        }
        return inflate_zlib(payload, payload_len, out, out_max, want);
    }

    if (hdr.compression_type == k_decmpfs_type_lzvn_inline)
    {
        if (payload_len == 0)
        {
            return k_fs_err_corrupt;
        }
        if (payload[0] == k_decmpfs_lzvn_stored_marker)
        {
            if (payload_len - 1u < want)
            {
                return k_fs_err_corrupt;
            }
            if (want > 0)
            {
                std::memcpy(out, payload + 1, want);
            }
            return static_cast<std::int32_t>(want);
        }
        return inflate_lzvn(payload, payload_len, out, want);
    }

    if (hdr.compression_type == k_decmpfs_type_lzfse_inline)
    {
        if (payload_len == 0)
        {
            return k_fs_err_corrupt;
        }
        return inflate_lzfse(payload, payload_len, out, out_max, want, lzfse_scratch,
                             lzfse_scratch_size);
    }

    return k_fs_err_invalid;
}

std::int32_t decompress_decmpfs_resource(std::uint32_t compression_type,
                                         std::uint64_t uncompressed_size, const std::uint8_t* rsrc,
                                         std::uint32_t rsrc_len, std::uint8_t* out,
                                         std::uint32_t out_max, std::uint8_t* lzfse_scratch,
                                         std::uint32_t lzfse_scratch_size)
{
    if (!decmpfs_type_is_resource(compression_type))
    {
        return k_fs_err_invalid;
    }
    if (uncompressed_size > k_decmpfs_max_uncompressed)
    {
        return k_fs_err_invalid;
    }
    const std::uint32_t want = static_cast<std::uint32_t>(uncompressed_size);
    if (out == nullptr || out_max < want || rsrc == nullptr)
    {
        return k_fs_err_invalid;
    }
    if (compression_type == k_decmpfs_type_zlib_resource)
    {
        return decode_zlib_resource(rsrc, rsrc_len, want, out);
    }
    return decode_chunked_resource(compression_type, rsrc, rsrc_len, want, out, lzfse_scratch,
                                   lzfse_scratch_size);
}

// ── encode ───────────────────────────────────────────────────
std::int32_t encode_decmpfs_type1(const std::uint8_t* payload, std::uint32_t payload_len,
                                  std::uint8_t* out, std::uint32_t out_max, std::uint32_t& out_len)
{
    out_len = 0;
    if (out == nullptr || (payload_len > 0 && payload == nullptr) ||
        payload_len > k_decmpfs_max_uncompressed)
    {
        return k_fs_err_invalid;
    }
    const std::uint32_t need = k_decmpfs_header_size + payload_len;
    if (out_max < need)
    {
        return k_fs_err_invalid;
    }
    store_le32(out + 0, k_decmpfs_magic);
    store_le32(out + 4, k_decmpfs_type_uncompressed_inline);
    store_le64(out + 8, payload_len);
    if (payload_len > 0)
    {
        std::memcpy(out + k_decmpfs_header_size, payload, payload_len);
    }
    out_len = need;
    return k_fs_ok;
}

std::int32_t encode_decmpfs_type3_stored(const std::uint8_t* payload, std::uint32_t payload_len,
                                         std::uint8_t* out, std::uint32_t out_max,
                                         std::uint32_t& out_len)
{
    out_len = 0;
    if (out == nullptr || (payload_len > 0 && payload == nullptr) ||
        payload_len > k_decmpfs_max_uncompressed)
    {
        return k_fs_err_invalid;
    }
    const std::uint32_t need = k_decmpfs_header_size + 1u + payload_len;
    if (out_max < need)
    {
        return k_fs_err_invalid;
    }
    store_le32(out + 0, k_decmpfs_magic);
    store_le32(out + 4, k_decmpfs_type_zlib_inline);
    store_le64(out + 8, payload_len);
    out[k_decmpfs_header_size] = k_decmpfs_stored_marker;
    if (payload_len > 0)
    {
        std::memcpy(out + k_decmpfs_header_size + 1, payload, payload_len);
    }
    out_len = need;
    return k_fs_ok;
}

std::int32_t encode_decmpfs_resource_header(std::uint32_t compression_type,
                                            std::uint64_t uncompressed_size, std::uint8_t* out,
                                            std::uint32_t out_max, std::uint32_t& out_len)
{
    out_len = 0;
    if (out == nullptr || out_max < k_decmpfs_header_size ||
        !decmpfs_type_is_resource(compression_type) ||
        uncompressed_size > k_decmpfs_max_uncompressed)
    {
        return k_fs_err_invalid;
    }
    store_le32(out + 0, k_decmpfs_magic);
    store_le32(out + 4, compression_type);
    store_le64(out + 8, uncompressed_size);
    out_len = k_decmpfs_header_size;
    return k_fs_ok;
}

} // namespace atlas::hfsplus
