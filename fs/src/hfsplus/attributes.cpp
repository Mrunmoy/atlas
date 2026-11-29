// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/attributes.hpp"

#include "fs/hfsplus/endian.hpp"

#include <cstring>

namespace elysium
{
namespace fs
{
namespace hfsplus
{

// ── lifetime ─────────────────────────────────────────────────
void attributes::bind(b_tree* tree)
{
    m_tree = tree;
}

// ── records ──────────────────────────────────────────────────
std::int32_t attributes::get(std::uint32_t file_id, const char* utf8_name, std::uint8_t* buf,
                             std::uint32_t buf_size)
{
    if (m_tree == nullptr)
    {
        return k_fs_err_invalid;
    }

    std::uint16_t name_len = 0;
    const std::int32_t nk = name_to_utf16(utf8_name, name_len);
    if (nk != k_fs_ok)
    {
        return nk;
    }

    std::uint32_t node_num = 0;
    std::uint16_t rec_index = 0;
    bool found = false;
    const std::int32_t lk =
        lookup(file_id, m_name_scratch.data(), name_len, node_num, rec_index, found);
    if (lk != k_fs_ok)
    {
        return lk;
    }
    if (!found)
    {
        return k_fs_err_not_found;
    }

    const std::int32_t rn = m_tree->read_node(node_num);
    if (rn != k_fs_ok)
    {
        return rn;
    }

    std::uint16_t data_len = 0;
    const std::uint8_t* data = m_tree->record_data(rec_index, data_len);
    if (data == nullptr || data_len < 4)
    {
        return k_fs_err_corrupt;
    }

    const std::uint32_t rec_type = load_be32(data);
    if (rec_type == k_attr_rec_inline_data)
    {
        const std::uint8_t* payload = nullptr;
        std::uint32_t payload_size = 0;
        const std::int32_t dr = decode_inline_record(data, data_len, payload, payload_size);
        if (dr != k_fs_ok)
        {
            return dr;
        }
        if (buf_size == 0 || buf == nullptr)
        {
            return static_cast<std::int32_t>(payload_size);
        }
        if (buf_size < payload_size)
        {
            return k_fs_err_no_space;
        }
        if (payload_size > 0)
        {
            std::memcpy(buf, payload, payload_size);
        }
        return static_cast<std::int32_t>(payload_size);
    }

    if (rec_type == k_attr_rec_fork_data)
    {
        fork_data fork{};
        const std::int32_t dr = decode_fork_data_record(data, data_len, fork);
        if (dr != k_fs_ok)
        {
            return dr;
        }
        if (buf_size == 0 || buf == nullptr)
        {
            return static_cast<std::int32_t>(fork.logical_size);
        }
        // Payload lives in the attr fork; volume layer streams via block_io.
        return k_fs_err_invalid;
    }

    if (rec_type == k_attr_rec_extents)
    {
        return k_fs_err_invalid;
    }
    return k_fs_err_corrupt;
}

std::int32_t attributes::set(std::uint32_t file_id, const char* utf8_name, const std::uint8_t* data,
                             std::uint32_t data_len)
{
    if (m_tree == nullptr || (data_len > 0 && data == nullptr))
    {
        return k_fs_err_invalid;
    }
    if (data_len > k_attr_inline_max_size)
    {
        return k_fs_err_no_space;
    }

    std::uint16_t name_len = 0;
    const std::int32_t nk = name_to_utf16(utf8_name, name_len);
    if (nk != k_fs_ok)
    {
        return nk;
    }

    std::uint16_t rec_len = 0;
    const std::int32_t er =
        encode_inline_record(data, data_len, m_rec_scratch.data(),
                             static_cast<std::uint16_t>(m_rec_scratch.size()), rec_len);
    if (er != k_fs_ok)
    {
        return er;
    }

    return replace_record(file_id, m_name_scratch.data(), name_len, m_rec_scratch.data(), rec_len);
}

std::int32_t attributes::set_fork_data(std::uint32_t file_id, const char* utf8_name,
                                       const fork_data& fork)
{
    if (m_tree == nullptr)
    {
        return k_fs_err_invalid;
    }

    std::uint16_t name_len = 0;
    const std::int32_t nk = name_to_utf16(utf8_name, name_len);
    if (nk != k_fs_ok)
    {
        return nk;
    }

    std::uint16_t rec_len = 0;
    const std::int32_t er = encode_fork_data_record(
        fork, m_rec_scratch.data(), static_cast<std::uint16_t>(m_rec_scratch.size()), rec_len);
    if (er != k_fs_ok)
    {
        return er;
    }

    return replace_record(file_id, m_name_scratch.data(), name_len, m_rec_scratch.data(), rec_len);
}

std::int32_t attributes::set_attr_extents(std::uint32_t file_id, const char* utf8_name,
                                          std::uint32_t start_block,
                                          const std::array<extent, 8>& extents)
{
    if (m_tree == nullptr || start_block == 0)
    {
        return k_fs_err_invalid;
    }

    std::uint16_t name_len = 0;
    const std::int32_t nk = name_to_utf16(utf8_name, name_len);
    if (nk != k_fs_ok)
    {
        return nk;
    }

    std::uint16_t key_len = 0;
    const std::int32_t ek =
        encode_attr_key(file_id, start_block, m_name_scratch.data(), name_len, m_key_scratch.data(),
                        static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
    if (ek != k_fs_ok)
    {
        return ek;
    }

    std::uint16_t rec_len = 0;
    const std::int32_t er = encode_attr_extents_record(
        extents, m_rec_scratch.data(), static_cast<std::uint16_t>(m_rec_scratch.size()), rec_len);
    if (er != k_fs_ok)
    {
        return er;
    }

    std::uint32_t node_num = 0;
    std::uint16_t rec_index = 0;
    bool found = false;
    const std::int32_t sr = m_tree->search(m_key_scratch.data(), key_len, attr_key_compare, nullptr,
                                           node_num, rec_index, found);
    if (sr != k_fs_ok)
    {
        return sr;
    }
    if (found)
    {
        const std::int32_t rm =
            m_tree->remove(m_key_scratch.data(), key_len, attr_key_compare, nullptr);
        if (rm != k_fs_ok)
        {
            return rm;
        }
    }
    return m_tree->insert(m_key_scratch.data(), key_len, m_rec_scratch.data(), rec_len,
                          attr_key_compare, nullptr);
}

std::int32_t attributes::lookup_attr_extents(std::uint32_t file_id, const char* utf8_name,
                                             std::uint32_t start_block,
                                             std::array<extent, 8>& extents, bool& found)
{
    found = false;
    extents = {};
    if (m_tree == nullptr || start_block == 0)
    {
        return k_fs_err_invalid;
    }

    std::uint16_t name_len = 0;
    const std::int32_t nk = name_to_utf16(utf8_name, name_len);
    if (nk != k_fs_ok)
    {
        return nk;
    }

    std::uint16_t key_len = 0;
    const std::int32_t ek =
        encode_attr_key(file_id, start_block, m_name_scratch.data(), name_len, m_key_scratch.data(),
                        static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
    if (ek != k_fs_ok)
    {
        return ek;
    }

    std::uint32_t node_num = 0;
    std::uint16_t rec_index = 0;
    const std::int32_t sr = m_tree->search(m_key_scratch.data(), key_len, attr_key_compare, nullptr,
                                           node_num, rec_index, found);
    if (sr != k_fs_ok)
    {
        return sr;
    }
    if (!found)
    {
        return k_fs_ok;
    }

    const std::int32_t rn = m_tree->read_node(node_num);
    if (rn != k_fs_ok)
    {
        return rn;
    }
    std::uint16_t data_len = 0;
    const std::uint8_t* data = m_tree->record_data(rec_index, data_len);
    return decode_attr_extents_record(data, data_len, extents);
}

std::int32_t attributes::remove_attr_extents(std::uint32_t file_id, const char* utf8_name)
{
    if (m_tree == nullptr)
    {
        return k_fs_err_invalid;
    }

    std::uint16_t name_len = 0;
    const std::int32_t nk = name_to_utf16(utf8_name, name_len);
    if (nk != k_fs_ok)
    {
        return nk;
    }

    // Find and delete one matching AttrExtents overflow record per
    // round, via a fresh search from the start of this file_id's
    // records each time, instead of snapshotting all matches into a
    // fixed-size array before deleting any of them: a foreign xattr
    // (not bound by ms-os's own write-time cap) can have arbitrarily
    // many overflow records, and a bounded snapshot silently left
    // records beyond its capacity undeleted. Deleting only after
    // each round's scan is fully done (never interleaving mutation
    // with the walk) keeps node/record_index positions valid.
    constexpr std::uint32_t k_max_attr_extents_records = 65536;
    constexpr std::uint32_t k_max_attr_extents_walk = 65536;
    for (std::uint32_t round = 0; round < k_max_attr_extents_records; ++round)
    {
        std::uint16_t key_len = 0;
        const std::int32_t ek =
            encode_attr_key(file_id, 0, nullptr, 0, m_key_scratch.data(),
                            static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
        if (ek != k_fs_ok)
        {
            return ek;
        }

        std::uint32_t node_num = 0;
        std::uint16_t rec_index = 0;
        bool found = false;
        const std::int32_t sr = m_tree->search(m_key_scratch.data(), key_len, attr_key_compare,
                                               nullptr, node_num, rec_index, found);
        if (sr != k_fs_ok)
        {
            return sr;
        }
        if (m_tree->read_node(node_num) != k_fs_ok)
        {
            return k_fs_err_corrupt;
        }

        std::uint32_t match_start_block = 0;
        bool match_found = false;
        std::uint32_t walked = 0;
        for (;;)
        {
            if (++walked > k_max_attr_extents_walk)
            {
                return k_fs_err_corrupt;
            }
            // A prior round's delete can leave this leaf with fewer
            // (or zero) records; record_key() does not bounds-check
            // rec_index itself, and freed record slots are not
            // zeroed, so an out-of-range index here would read a
            // stale leftover "phantom" record instead of stopping.
            if (rec_index >= m_tree->current_node_record_count())
            {
                break;
            }
            std::uint16_t k_len = 0;
            const std::uint8_t* key = m_tree->record_key(rec_index, k_len);
            if (key == nullptr || k_len < 12)
            {
                break;
            }
            const std::uint32_t kid = load_be32(key + 2);
            if (kid != file_id)
            {
                break;
            }
            const std::uint32_t start_block = load_be32(key + 6);
            const std::uint16_t kn = load_be16(key + 10);
            if (start_block != 0 && kn == name_len &&
                k_len >= static_cast<std::uint16_t>(12 + kn * 2))
            {
                bool name_match = true;
                for (std::uint16_t i = 0; i < name_len; ++i)
                {
                    if (load_be16(key + 12 + i * 2) != m_name_scratch[i])
                    {
                        name_match = false;
                        break;
                    }
                }
                if (name_match)
                {
                    match_start_block = start_block;
                    match_found = true;
                    break;
                }
            }

            const std::int32_t nx = m_tree->next_record(node_num, rec_index);
            if (nx == k_fs_err_not_found)
            {
                break;
            }
            if (nx != k_fs_ok)
            {
                return nx;
            }
        }

        if (!match_found)
        {
            return k_fs_ok;
        }

        std::uint16_t del_key_len = 0;
        const std::int32_t dek = encode_attr_key(
            file_id, match_start_block, m_name_scratch.data(), name_len, m_key_scratch.data(),
            static_cast<std::uint16_t>(m_key_scratch.size()), del_key_len);
        if (dek != k_fs_ok)
        {
            return dek;
        }
        const std::int32_t rm =
            m_tree->remove(m_key_scratch.data(), del_key_len, attr_key_compare, nullptr);
        if (rm != k_fs_ok && rm != k_fs_err_not_found)
        {
            return rm;
        }
    }
    // Absurdly many overflow records for one attribute: treat as
    // corrupt rather than loop forever.
    return k_fs_err_corrupt;
}

std::int32_t attributes::inspect(std::uint32_t file_id, const char* utf8_name,
                                 std::uint32_t& rec_type, fork_data& fork_out)
{
    rec_type = 0;
    fork_out = {};
    if (m_tree == nullptr)
    {
        return k_fs_err_invalid;
    }

    std::uint16_t name_len = 0;
    const std::int32_t nk = name_to_utf16(utf8_name, name_len);
    if (nk != k_fs_ok)
    {
        return nk;
    }

    std::uint32_t node_num = 0;
    std::uint16_t rec_index = 0;
    bool found = false;
    const std::int32_t lk =
        lookup(file_id, m_name_scratch.data(), name_len, node_num, rec_index, found);
    if (lk != k_fs_ok)
    {
        return lk;
    }
    if (!found)
    {
        return k_fs_err_not_found;
    }

    const std::int32_t rn = m_tree->read_node(node_num);
    if (rn != k_fs_ok)
    {
        return rn;
    }

    std::uint16_t data_len = 0;
    const std::uint8_t* data = m_tree->record_data(rec_index, data_len);
    if (data == nullptr || data_len < 4)
    {
        return k_fs_err_corrupt;
    }

    rec_type = load_be32(data);
    if (rec_type == k_attr_rec_inline_data)
    {
        return k_fs_ok;
    }
    if (rec_type == k_attr_rec_fork_data)
    {
        return decode_fork_data_record(data, data_len, fork_out);
    }
    if (rec_type == k_attr_rec_extents)
    {
        return k_fs_ok;
    }
    return k_fs_err_corrupt;
}

std::int32_t attributes::remove(std::uint32_t file_id, const char* utf8_name)
{
    if (m_tree == nullptr)
    {
        return k_fs_err_invalid;
    }

    std::uint16_t name_len = 0;
    const std::int32_t nk = name_to_utf16(utf8_name, name_len);
    if (nk != k_fs_ok)
    {
        return nk;
    }

    std::uint16_t key_len = 0;
    const std::int32_t ek =
        encode_attr_key(file_id, 0, m_name_scratch.data(), name_len, m_key_scratch.data(),
                        static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
    if (ek != k_fs_ok)
    {
        return ek;
    }

    std::uint32_t node_num = 0;
    std::uint16_t rec_index = 0;
    bool found = false;
    const std::int32_t lk =
        lookup(file_id, m_name_scratch.data(), name_len, node_num, rec_index, found);
    if (lk != k_fs_ok)
    {
        return lk;
    }
    if (!found)
    {
        return k_fs_err_not_found;
    }

    return m_tree->remove(m_key_scratch.data(), key_len, attr_key_compare, nullptr);
}

// ── list ─────────────────────────────────────────────────────
std::int32_t attributes::list(std::uint32_t file_id, char* buf, std::uint32_t buf_size)
{
    if (m_tree == nullptr)
    {
        return k_fs_err_invalid;
    }

    // Position at the first key for this file_id (empty name, start_block 0).
    std::uint16_t key_len = 0;
    const std::int32_t ek =
        encode_attr_key(file_id, 0, nullptr, 0, m_key_scratch.data(),
                        static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
    if (ek != k_fs_ok)
    {
        return ek;
    }

    std::uint32_t node_num = 0;
    std::uint16_t rec_index = 0;
    bool found = false;
    const std::int32_t sr = m_tree->search(m_key_scratch.data(), key_len, attr_key_compare, nullptr,
                                           node_num, rec_index, found);
    if (sr != k_fs_ok)
    {
        return sr;
    }

    std::uint32_t needed = 0;
    std::uint32_t written = 0;
    bool scanning = true;

    // Bounds the leaf-chain walk against a corrupted/crafted f_link cycle
    // (BTree::next_record has no cycle detection of its own).
    constexpr std::uint32_t k_max_attr_list_walk = 65536;
    std::uint32_t walked = 0;

    while (scanning)
    {
        if (++walked > k_max_attr_list_walk)
        {
            return k_fs_err_corrupt;
        }
        // Empty tree / past end: search leaves node_num=0 when root is 0.
        if (node_num == 0)
        {
            break;
        }

        const std::int32_t rn = m_tree->read_node(node_num);
        if (rn != k_fs_ok)
        {
            return rn;
        }

        // Insertion point may equal num_records (empty leaf after last remove,
        // or past the last key). Do not read free-space leftovers as a key.
        if (rec_index >= m_tree->current_node_record_count())
        {
            break;
        }

        std::uint16_t rec_key_len = 0;
        const std::uint8_t* rec_key = m_tree->record_key(rec_index, rec_key_len);
        if (rec_key == nullptr || rec_key_len < k_attr_key_min_length)
        {
            return k_fs_err_corrupt;
        }

        const std::uint32_t rec_file_id = load_be32(rec_key + 2);
        if (rec_file_id != file_id)
        {
            break;
        }

        const std::uint32_t start_block = load_be32(rec_key + 6);
        const std::uint16_t name_units = load_be16(rec_key + 10);
        if (start_block == 0 && name_units > 0)
        {
            // name_units is an on-disk, untrusted field: TN1150 caps attribute
            // names at k_max_attr_name_len (127) UTF-16 units, matching the
            // m_nameScratch/name_be buffer size below. A larger value is
            // corruption, not a legitimately longer name -- reject it before
            // it can be passed unclamped past a fixed-size buffer.
            if (name_units > k_max_attr_name_len ||
                rec_key_len < k_attr_key_min_length + name_units * 2u)
            {
                return k_fs_err_corrupt;
            }

            char name_utf8[k_max_path_len]{};
            std::array<std::uint16_t, k_max_attr_name_len> name_be{};
            for (std::uint16_t i = 0; i < name_units; ++i)
            {
                name_be[i] = load_be16(rec_key + 12 + i * 2);
            }
            const std::int32_t u8 = unicode_converter::utf16_be_to_utf8(
                name_be.data(), name_units, name_utf8, sizeof(name_utf8));
            // A legitimate multi-byte name (e.g. long CJK) that doesn't fit
            // the fixed name_utf8 scratch buffer must not fail the whole
            // listxattr() enumeration -- skip just this one entry so every
            // other attribute is still listed.
            if (u8 >= 0)
            {
                const std::uint32_t name_bytes = static_cast<std::uint32_t>(u8) + 1u; // +NUL
                needed += name_bytes;
                if (buf != nullptr && buf_size > 0)
                {
                    if (written + name_bytes > buf_size)
                    {
                        return k_fs_err_no_space;
                    }
                    std::memcpy(buf + written, name_utf8, static_cast<std::size_t>(u8));
                    buf[written + static_cast<std::uint32_t>(u8)] = '\0';
                    written += name_bytes;
                }
            }
        }

        const std::int32_t nr = m_tree->next_record(node_num, rec_index);
        if (nr == k_fs_err_not_found)
        {
            scanning = false;
        }
        else if (nr != k_fs_ok)
        {
            return nr;
        }
    }

    if (buf_size == 0 || buf == nullptr)
    {
        return static_cast<std::int32_t>(needed);
    }
    return static_cast<std::int32_t>(written);
}

std::int32_t attributes::encode_attr_key(std::uint32_t file_id, std::uint32_t start_block,
                                         const std::uint16_t* name_be, std::uint16_t name_len,
                                         std::uint8_t* out, std::uint16_t out_max,
                                         std::uint16_t& out_len)
{
    const std::uint16_t need = static_cast<std::uint16_t>(k_attr_key_min_length + name_len * 2u);
    if (out == nullptr || out_max < need || name_len > k_max_attr_name_len)
    {
        return k_fs_err_invalid;
    }
    if (name_len > 0 && name_be == nullptr)
    {
        return k_fs_err_invalid;
    }

    store_be16(out + 0, 0); // pad
    store_be32(out + 2, file_id);
    store_be32(out + 6, start_block);
    store_be16(out + 10, name_len);
    for (std::uint16_t i = 0; i < name_len; ++i)
    {
        store_be16(out + 12 + i * 2, name_be[i]);
    }
    out_len = need;
    return k_fs_ok;
}

std::int32_t attributes::encode_inline_record(const std::uint8_t* data, std::uint32_t data_len,
                                              std::uint8_t* out, std::uint16_t out_max,
                                              std::uint16_t& out_len)
{
    if (out == nullptr || data_len > k_attr_inline_max_size ||
        out_max < k_attr_inline_header_size + data_len || (data_len > 0 && data == nullptr))
    {
        return k_fs_err_invalid;
    }

    store_be32(out + 0, k_attr_rec_inline_data);
    store_be32(out + 4, 0);
    store_be32(out + 8, 0);
    store_be32(out + 12, data_len);
    if (data_len > 0)
    {
        std::memcpy(out + k_attr_inline_header_size, data, data_len);
    }
    out_len = static_cast<std::uint16_t>(k_attr_inline_header_size + data_len);
    return k_fs_ok;
}

std::int32_t attributes::decode_inline_record(const std::uint8_t* data, std::uint16_t data_len,
                                              const std::uint8_t*& out_data,
                                              std::uint32_t& out_size)
{
    out_data = nullptr;
    out_size = 0;
    if (data == nullptr || data_len < k_attr_inline_header_size)
    {
        return k_fs_err_corrupt;
    }
    if (load_be32(data) != k_attr_rec_inline_data)
    {
        return k_fs_err_invalid;
    }
    out_size = load_be32(data + 12);
    // Computed as (data_len - header) vs out_size, not (header + out_size) vs
    // data_len -- out_size is an untrusted 32-bit on-disk field and
    // `k_attr_inline_header_size + out_size` can wrap past UINT32_MAX for a
    // corrupted value near it, letting a bogus out_size slip through as
    // "valid" once data_len (a uint16_t, always small) compares greater
    // than the wrapped result.
    if (out_size > static_cast<std::uint32_t>(data_len) - k_attr_inline_header_size)
    {
        return k_fs_err_corrupt;
    }
    out_data = data + k_attr_inline_header_size;
    return k_fs_ok;
}

std::int32_t attributes::encode_fork_data_record(const fork_data& fork, std::uint8_t* out,
                                                 std::uint16_t out_max, std::uint16_t& out_len)
{
    if (out == nullptr || out_max < k_attr_fork_data_record_size)
    {
        return k_fs_err_invalid;
    }
    store_be32(out + 0, k_attr_rec_fork_data);
    store_be32(out + 4, 0);
    write_fork_data(out + 8, fork);
    out_len = k_attr_fork_data_record_size;
    return k_fs_ok;
}

std::int32_t attributes::decode_fork_data_record(const std::uint8_t* data, std::uint16_t data_len,
                                                 fork_data& out)
{
    out = {};
    if (data == nullptr || data_len < k_attr_fork_data_record_size)
    {
        return k_fs_err_corrupt;
    }
    if (load_be32(data) != k_attr_rec_fork_data)
    {
        return k_fs_err_invalid;
    }
    read_fork_data(data + 8, out);
    return k_fs_ok;
}

std::int32_t attributes::encode_attr_extents_record(const std::array<extent, 8>& extents,
                                                    std::uint8_t* out, std::uint16_t out_max,
                                                    std::uint16_t& out_len)
{
    if (out == nullptr || out_max < k_attr_extents_record_size)
    {
        return k_fs_err_invalid;
    }
    store_be32(out + 0, k_attr_rec_extents);
    store_be32(out + 4, 0);
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        write_extent(out + 8 + i * 8, extents[i]);
    }
    out_len = k_attr_extents_record_size;
    return k_fs_ok;
}

std::int32_t attributes::decode_attr_extents_record(const std::uint8_t* data,
                                                    std::uint16_t data_len,
                                                    std::array<extent, 8>& out)
{
    out = {};
    if (data == nullptr || data_len < k_attr_extents_record_size)
    {
        return k_fs_err_corrupt;
    }
    if (load_be32(data) != k_attr_rec_extents)
    {
        return k_fs_err_invalid;
    }
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        read_extent(data + 8 + i * 8, out[i]);
    }
    return k_fs_ok;
}

int attributes::attr_key_compare(const std::uint8_t* a, std::uint16_t a_len, const std::uint8_t* b,
                                 std::uint16_t b_len, void* /*ctx*/)
{
    if (a == nullptr || b == nullptr || a_len < k_attr_key_min_length ||
        b_len < k_attr_key_min_length)
    {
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

    const std::uint32_t a_id = load_be32(a + 2);
    const std::uint32_t b_id = load_be32(b + 2);
    if (a_id != b_id)
    {
        return (a_id < b_id) ? -1 : 1;
    }

    const std::uint16_t a_name_len = load_be16(a + 10);
    const std::uint16_t b_name_len = load_be16(b + 10);
    if (a_len < k_attr_key_min_length + a_name_len * 2u ||
        b_len < k_attr_key_min_length + b_name_len * 2u)
    {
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

    // Attribute names: binary UTF-16 compare (Darwin attr_key_compare).
    const std::uint16_t n = (a_name_len < b_name_len) ? a_name_len : b_name_len;
    for (std::uint16_t i = 0; i < n; ++i)
    {
        const std::uint16_t ca = load_be16(a + 12 + static_cast<std::uint32_t>(i) * 2u);
        const std::uint16_t cb = load_be16(b + 12 + static_cast<std::uint32_t>(i) * 2u);
        if (ca != cb)
        {
            return (ca < cb) ? -1 : 1;
        }
    }
    if (a_name_len != b_name_len)
    {
        return (a_name_len < b_name_len) ? -1 : 1;
    }

    const std::uint32_t a_start = load_be32(a + 6);
    const std::uint32_t b_start = load_be32(b + 6);
    if (a_start != b_start)
    {
        return (a_start < b_start) ? -1 : 1;
    }
    return 0;
}

std::int32_t attributes::name_to_utf16(const char* utf8_name, std::uint16_t& out_len)
{
    if (utf8_name == nullptr || utf8_name[0] == '\0')
    {
        return k_fs_err_invalid;
    }
    out_len = unicode_converter::utf8_to_hfs_plus_utf16(
        utf8_name, m_name_scratch.data(), static_cast<std::uint16_t>(m_name_scratch.size()));
    if (out_len == 0 || out_len > k_max_attr_name_len)
    {
        return k_fs_err_invalid;
    }
    return k_fs_ok;
}

std::int32_t attributes::lookup(std::uint32_t file_id, const std::uint16_t* name_be,
                                std::uint16_t name_len, std::uint32_t& node_num,
                                std::uint16_t& rec_index, bool& found)
{
    found = false;
    if (m_tree == nullptr)
    {
        return k_fs_err_invalid;
    }

    std::uint16_t key_len = 0;
    const std::int32_t ek =
        encode_attr_key(file_id, 0, name_be, name_len, m_key_scratch.data(),
                        static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
    if (ek != k_fs_ok)
    {
        return ek;
    }

    return m_tree->search(m_key_scratch.data(), key_len, attr_key_compare, nullptr, node_num,
                          rec_index, found);
}

std::int32_t attributes::replace_record(std::uint32_t file_id, const std::uint16_t* name_be,
                                        std::uint16_t name_len, const std::uint8_t* rec,
                                        std::uint16_t rec_len)
{
    if (m_tree == nullptr || rec == nullptr || rec_len == 0)
    {
        return k_fs_err_invalid;
    }

    std::uint16_t key_len = 0;
    const std::int32_t ek =
        encode_attr_key(file_id, 0, name_be, name_len, m_key_scratch.data(),
                        static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
    if (ek != k_fs_ok)
    {
        return ek;
    }

    std::uint32_t node_num = 0;
    std::uint16_t rec_index = 0;
    bool found = false;
    const std::int32_t lk = lookup(file_id, name_be, name_len, node_num, rec_index, found);
    if (lk != k_fs_ok)
    {
        return lk;
    }

    if (found)
    {
        const std::int32_t rm =
            m_tree->remove(m_key_scratch.data(), key_len, attr_key_compare, nullptr);
        if (rm != k_fs_ok)
        {
            return rm;
        }
    }

    return m_tree->insert(m_key_scratch.data(), key_len, rec, rec_len, attr_key_compare, nullptr);
}

} // namespace hfsplus
} // namespace fs
} // namespace elysium
