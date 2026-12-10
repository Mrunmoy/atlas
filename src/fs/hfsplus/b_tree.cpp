// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/b_tree.hpp"

#include "atlas/hfsplus/endian.hpp"
#include "atlas/hfsplus/extents.hpp"
#include "atlas/hfsplus/fs_ccm_scratch.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace atlas::hfsplus
{
namespace
{
std::uint16_t key_len_field(const std::uint8_t* key)
{
    return load_be16(key);
}

std::uint16_t align_up2(std::uint32_t v)
{
    return static_cast<std::uint16_t>((v + 1u) & ~1u);
}

// First k_max_node_size bytes of the shared CCM arena (fs_ccm_scratch).
// Reinterpret so existing .data() call sites keep working.
// Caller-owned split source lives in m_io->arena()->split_source().

bool map_bit_get(const std::uint8_t* map, std::uint32_t node_num)
{
    return (map[node_num >> 3] & static_cast<std::uint8_t>(0x80u >> (node_num & 7u))) != 0;
}

void map_bit_set(std::uint8_t* map, std::uint32_t node_num)
{
    map[node_num >> 3] |= static_cast<std::uint8_t>(0x80u >> (node_num & 7u));
}

void map_bit_clear(std::uint8_t* map, std::uint32_t node_num)
{
    map[node_num >> 3] &= static_cast<std::uint8_t>(~(0x80u >> (node_num & 7u)));
}
} // namespace

// ── lifetime ─────────────────────────────────────────────────
void b_tree::bind(block_io* io, fork_data* fork, std::uint8_t* node_buf)
{
    m_io = io;
    m_fork = fork;
    m_node_buf = node_buf;
    m_journal = nullptr;
    m_extend_fn = nullptr;
    m_extend_ctx = nullptr;
    m_header = {};
}

// ── header ───────────────────────────────────────────────────
std::int32_t b_tree::read_header(bt_header& out)
{
    const std::int32_t rc = read_node(0);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    node_desc d{};
    parse_desc(m_node_buf, d);
    if (d.kind != k_node_header)
    {
        return k_fs_err_corrupt;
    }

    // BTHeaderRec (TN1150): reserved1 at 30, clump_size at 32, btree_type at 36,
    // key_compare_type at 37, attributes at 38.
    const std::uint8_t* h = m_node_buf + k_bt_node_desc_size;
    out.depth = load_be16(h + 0);
    out.root = load_be32(h + 2);
    out.leaf_records = load_be32(h + 6);
    out.first_leaf = load_be32(h + 10);
    out.last_leaf = load_be32(h + 14);
    out.node_size = load_be16(h + 18);
    out.max_key_length = load_be16(h + 20);
    out.total_nodes = load_be32(h + 22);
    out.free_nodes = load_be32(h + 26);
    out.clump_size = load_be32(h + 32);
    out.btree_type = h[36];
    out.key_compare_type = h[37];
    out.attributes = load_be32(h + 38);
    if (out.node_size < k_bt_node_desc_size + k_bt_header_rec_size ||
        out.node_size > k_max_node_size || (out.node_size & (out.node_size - 1)) != 0)
    {
        return k_fs_err_corrupt;
    }
    if (out.free_nodes > out.total_nodes)
    {
        return k_fs_err_corrupt;
    }
    m_header = out;
    return k_fs_ok;
}

std::int32_t b_tree::write_header(const bt_header& hdr)
{
    m_header = hdr;

    // Preserve the on-disk map and header f_link (map-node chain) so free/allocate
    // holes survive header updates. Fresh volumes fall back to a dense used prefix.
    bool preserve_map = false;
    std::uint32_t preserved_f_link = 0;
    if (read_node_internal(0, m_io->arena()->split_source().data()) == k_fs_ok &&
        m_io->arena()->split_source()[8] == k_node_header)
    {
        preserve_map = true;
        preserved_f_link = load_be32(m_io->arena()->split_source().data() + 0);
    }

    std::memset(m_node_buf, 0, hdr.node_size);

    node_desc d{};
    d.f_link = preserved_f_link;
    d.kind = k_node_header;
    d.height = 0;
    d.num_records = k_bt_header_node_records;
    write_desc(m_node_buf, d);

    std::uint8_t* h = m_node_buf + k_bt_node_desc_size;
    store_be16(h + 0, hdr.depth);
    store_be32(h + 2, hdr.root);
    store_be32(h + 6, hdr.leaf_records);
    store_be32(h + 10, hdr.first_leaf);
    store_be32(h + 14, hdr.last_leaf);
    store_be16(h + 18, hdr.node_size);
    store_be16(h + 20, hdr.max_key_length);
    store_be32(h + 22, hdr.total_nodes);
    store_be32(h + 26, hdr.free_nodes);
    store_be16(h + 30, 0);
    store_be32(h + 32, hdr.clump_size);
    h[36] = hdr.btree_type;
    h[37] = hdr.key_compare_type;
    store_be32(h + 38, hdr.attributes);

    const std::uint16_t free_offset =
        static_cast<std::uint16_t>(hdr.node_size - 2 * (k_bt_header_node_records + 1));
    set_record_offset(m_node_buf, 0, k_bt_node_desc_size);
    set_record_offset(m_node_buf, 1, k_bt_header_data_offset);
    set_record_offset(m_node_buf, 2, k_bt_map_rec_offset);
    set_record_offset(m_node_buf, 3, free_offset);

    std::uint8_t* map = m_node_buf + k_bt_map_rec_offset;
    const std::uint32_t map_bytes = static_cast<std::uint32_t>(free_offset) - k_bt_map_rec_offset;
    if (preserve_map)
    {
        std::memcpy(map, m_io->arena()->split_source().data() + k_bt_map_rec_offset, map_bytes);
    }
    else
    {
        const std::uint32_t used = hdr.total_nodes - hdr.free_nodes;
        const std::uint32_t capacity = map_record_capacity(hdr.node_size);
        for (std::uint32_t i = 0; i < used && i < capacity; ++i)
        {
            map_bit_set(map, i);
        }
    }

    return write_node(0);
}

// ── search ───────────────────────────────────────────────────
std::int32_t b_tree::search(const std::uint8_t* key, std::uint16_t key_len, key_compare cmp,
                            void* ctx, std::uint32_t& node_num, std::uint16_t& record_index,
                            bool& found)
{
    m_path_len = 0;
    if (m_header.root == 0)
    {
        found = false;
        node_num = 0;
        record_index = 0;
        return k_fs_ok;
    }

    node_num = m_header.root;
    for (std::uint32_t depth = 0; depth < 32; ++depth)
    {
        const std::int32_t rc = read_node(node_num);
        if (rc != k_fs_ok)
        {
            return rc;
        }

        node_desc d{};
        parse_desc(m_node_buf, d);
        if (d.num_records == 0)
        {
            found = false;
            record_index = 0;
            if (m_path_len < k_max_search_depth)
            {
                m_path_node[m_path_len] = node_num;
                m_path_child_idx[m_path_len] = 0;
                ++m_path_len;
            }
            return (d.kind == k_node_leaf) ? k_fs_ok : k_fs_err_corrupt;
        }

        if (d.kind == k_node_leaf)
        {
            if (m_path_len < k_max_search_depth)
            {
                m_path_node[m_path_len] = node_num;
                m_path_child_idx[m_path_len] = 0;
                ++m_path_len;
            }
            return search_node(key, key_len, cmp, ctx, record_index, found);
        }

        // Index: follow child of the last record whose key <= search key.
        std::uint16_t child_idx = 0;
        for (std::uint16_t i = 0; i < d.num_records; ++i)
        {
            std::uint16_t rec_key_len = 0;
            const std::uint8_t* rec_key = record_key(i, rec_key_len);
            if (cmp(key, key_len, rec_key, rec_key_len, ctx) >= 0)
            {
                child_idx = i;
            }
            else
            {
                break;
            }
        }

        if (m_path_len < k_max_search_depth)
        {
            m_path_node[m_path_len] = node_num;
            m_path_child_idx[m_path_len] = child_idx;
            ++m_path_len;
        }

        std::uint16_t dummy = 0;
        const std::uint8_t* data = record_data(child_idx, dummy);
        if (data == nullptr)
        {
            return k_fs_err_corrupt;
        }

        const std::uint32_t next = load_be32(data);
        if (next == 0 || next == node_num || next >= m_header.total_nodes)
        {
            return k_fs_err_corrupt;
        }

        node_num = next;
    }

    return k_fs_err_corrupt;
}

std::int32_t b_tree::read_node(std::uint32_t node_num)
{
    return read_node_internal(node_num, m_node_buf);
}

std::int32_t b_tree::write_node(std::uint32_t node_num)
{
    return write_node_internal(node_num, m_node_buf);
}

const std::uint8_t* b_tree::record_key(std::uint16_t index, std::uint16_t& key_len) const
{
    const std::uint16_t off = record_offset(m_node_buf, index);
    const std::uint8_t* rec = m_node_buf + off;
    key_len = key_len_field(rec);
    return rec + 2;
}

const std::uint8_t* b_tree::record_data(std::uint16_t index, std::uint16_t& data_len) const
{
    const std::uint16_t data_off = record_data_offset(m_node_buf, index);
    const std::uint16_t next_off = record_offset(m_node_buf, static_cast<std::uint16_t>(index + 1));
    data_len = (next_off > data_off) ? static_cast<std::uint16_t>(next_off - data_off) : 0;
    return m_node_buf + data_off;
}

std::uint16_t b_tree::current_node_record_count() const
{
    if (m_node_buf == nullptr)
    {
        return 0;
    }
    node_desc d{};
    parse_desc(m_node_buf, d);
    return d.num_records;
}

std::uint32_t b_tree::current_node_b_link() const
{
    if (m_node_buf == nullptr)
    {
        return 0;
    }
    node_desc d{};
    parse_desc(m_node_buf, d);
    return d.b_link;
}

// ── records ──────────────────────────────────────────────────
std::int32_t b_tree::insert(const std::uint8_t* key, std::uint16_t key_len,
                            const std::uint8_t* data, std::uint16_t data_len, key_compare cmp,
                            void* ctx)
{
    if (key == nullptr || data == nullptr || m_node_buf == nullptr)
    {
        return k_fs_err_invalid;
    }

    if (m_header.root == 0)
    {
        // Empty tree (header node only): promote node 1 to the first leaf.
        if (m_header.total_nodes < 2 || m_header.free_nodes < 1)
        {
            return k_fs_err_no_space;
        }
        m_header.root = 1;
        m_header.first_leaf = 1;
        m_header.last_leaf = 1;
        m_header.depth = 1;
        m_header.free_nodes = m_header.total_nodes - 2;

        std::memset(m_node_buf, 0, m_header.node_size);
        node_desc ld{};
        ld.kind = k_node_leaf;
        ld.height = 1;
        ld.num_records = 0;
        write_desc(m_node_buf, ld);
        set_record_offset(m_node_buf, 0, k_bt_node_desc_size);
        const std::int32_t wl = write_node(1);
        if (wl != k_fs_ok)
        {
            return wl;
        }

        // The free-node bitmap has no bit for node 1 yet -- without this,
        // allocate_node() sees it as still free and hands it right back out
        // to the very first split, clobbering the live root leaf.
        const std::int32_t sb = set_node_map_bit(1, true);
        if (sb != k_fs_ok)
        {
            return sb;
        }

        const std::int32_t wh = write_header(m_header);
        if (wh != k_fs_ok)
        {
            return wh;
        }
    }

    std::uint32_t node_num = 0;
    std::uint16_t rec_idx = 0;
    bool found = false;
    const std::int32_t sr = search(key, key_len, cmp, ctx, node_num, rec_idx, found);
    if (sr != k_fs_ok)
    {
        return sr;
    }

    if (found)
    {
        return k_fs_err_exists;
    }

    std::uint32_t leaf_num = node_num;
    const std::int32_t rn = read_node(node_num);
    if (rn != k_fs_ok)
    {
        return rn;
    }
    node_desc d{};
    parse_desc(m_node_buf, d);
    if (d.kind != k_node_leaf)
    {
        // Search must land on a leaf; falling back to first_leaf corrupts the tree.
        return k_fs_err_corrupt;
    }

    return insert_into_leaf(leaf_num, key, key_len, data, data_len, cmp, ctx);
}

std::int32_t b_tree::remove(const std::uint8_t* key, std::uint16_t key_len, key_compare cmp,
                            void* ctx)
{
    std::uint32_t node_num = 0;
    std::uint16_t rec_idx = 0;
    bool found = false;
    const std::int32_t sr = search(key, key_len, cmp, ctx, node_num, rec_idx, found);
    if (sr != k_fs_ok)
    {
        return sr;
    }

    if (!found)
    {
        return k_fs_err_not_found;
    }

    const std::int32_t rc = read_node(node_num);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    node_desc d{};
    parse_desc(m_node_buf, d);
    if (d.kind != k_node_leaf)
    {
        return k_fs_err_invalid;
    }

    const std::int32_t dr = delete_record(m_node_buf, rec_idx);
    if (dr != k_fs_ok)
    {
        return dr;
    }
    if (m_header.leaf_records > 0)
    {
        --m_header.leaf_records;
    }

    parse_desc(m_node_buf, d);
    std::array<std::uint8_t, k_catalog_key_max_length> new_first_key{};
    std::uint16_t new_first_key_len = 0;
    const bool need_parent_key_update = (rec_idx == 0 && d.num_records > 0 && m_header.depth >= 2);
    if (need_parent_key_update)
    {
        std::uint16_t k_len = 0;
        const std::uint8_t* k = record_key(0, k_len);
        if (k != nullptr && k_len <= new_first_key.size())
        {
            new_first_key_len = k_len;
            std::memcpy(new_first_key.data(), k, k_len);
        }
    }

    const std::int32_t wn = write_node(node_num);
    if (wn != k_fs_ok)
    {
        return wn;
    }

    if (need_parent_key_update && new_first_key_len > 0)
    {
        const std::int32_t uk =
            update_parent_key(node_num, new_first_key.data(), new_first_key_len, cmp, ctx);
        if (uk != k_fs_ok)
        {
            return uk;
        }
    }

    // Reclaim empty leaves when the tree has an index (depth >= 2) and this
    // is not the sole remaining leaf.
    if (d.num_records == 0 && m_header.depth >= 2 &&
        !(m_header.first_leaf == node_num && m_header.last_leaf == node_num))
    {
        const std::int32_t ul = unlink_and_free_leaf(node_num);
        if (ul != k_fs_ok)
        {
            return ul;
        }
    }

    return write_header(m_header);
}

std::int32_t b_tree::replace_record_data(const std::uint8_t* key, std::uint16_t key_len,
                                         const std::uint8_t* data, std::uint16_t data_len,
                                         key_compare cmp, void* ctx)
{
    if (key == nullptr || data == nullptr)
    {
        return k_fs_err_invalid;
    }

    std::uint32_t node_num = 0;
    std::uint16_t rec_idx = 0;
    bool found = false;
    const std::int32_t sr = search(key, key_len, cmp, ctx, node_num, rec_idx, found);
    if (sr != k_fs_ok)
    {
        return sr;
    }
    if (!found)
    {
        return k_fs_err_not_found;
    }

    const std::int32_t rc = read_node(node_num);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    node_desc d{};
    parse_desc(m_node_buf, d);
    if (d.kind != k_node_leaf)
    {
        return k_fs_err_invalid;
    }

    const std::uint16_t off = record_offset(m_node_buf, rec_idx);
    const std::uint16_t rec_key_len = load_be16(m_node_buf + off);
    const std::uint16_t next_off =
        record_offset(m_node_buf, static_cast<std::uint16_t>(rec_idx + 1));
    const std::uint16_t old_rec_bytes = static_cast<std::uint16_t>(next_off - off);
    const std::uint16_t new_rec_bytes = record_bytes(rec_key_len, data_len);
    if (new_rec_bytes > old_rec_bytes)
    {
        return k_fs_err_no_space;
    }

    const std::uint16_t data_off = record_data_offset(m_node_buf, rec_idx);
    std::memcpy(m_node_buf + data_off, data, data_len);
    if (new_rec_bytes < old_rec_bytes)
    {
        const std::uint16_t shrink = static_cast<std::uint16_t>(old_rec_bytes - new_rec_bytes);
        const std::uint16_t tail_start = static_cast<std::uint16_t>(off + old_rec_bytes);
        const std::uint16_t tail_end = record_offset(m_node_buf, d.num_records);
        if (tail_end > tail_start)
        {
            std::memmove(m_node_buf + tail_start - shrink, m_node_buf + tail_start,
                         tail_end - tail_start);
        }
        for (std::uint16_t i = rec_idx + 1; i <= d.num_records; ++i)
        {
            set_record_offset(m_node_buf, i,
                              static_cast<std::uint16_t>(record_offset(m_node_buf, i) - shrink));
        }
    }

    return write_node(node_num);
}

std::int32_t b_tree::next_record(std::uint32_t& node_num, std::uint16_t& record_index)
{
    if (m_node_buf == nullptr || node_num == 0)
    {
        return k_fs_err_invalid;
    }

    const std::int32_t rc = read_node(node_num);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    node_desc d{};
    parse_desc(m_node_buf, d);
    if (d.kind != k_node_leaf)
    {
        return k_fs_err_corrupt;
    }

    if (static_cast<std::uint32_t>(record_index) + 1u < d.num_records)
    {
        ++record_index;
        return k_fs_ok;
    }

    if (d.f_link == 0)
    {
        return k_fs_err_not_found;
    }

    node_num = d.f_link;
    record_index = 0;
    const std::int32_t rn = read_node(node_num);
    if (rn != k_fs_ok)
    {
        return rn;
    }
    parse_desc(m_node_buf, d);
    if (d.kind != k_node_leaf || d.num_records == 0)
    {
        return k_fs_err_corrupt;
    }
    return k_fs_ok;
}

// ── nodes ────────────────────────────────────────────────────
std::uint32_t b_tree::allocate_node()
{
    if (m_fork == nullptr || m_header.free_nodes > m_header.total_nodes)
    {
        return 0;
    }

    const std::uint32_t from_map = allocate_node_from_map();
    if (from_map != 0)
    {
        return from_map;
    }

    // Free map exhausted (or free_nodes==0): grow the fork; add map nodes past
    // header map capacity (TN1150 k_node_map chain via header f_link).
    if (m_extend_fn == nullptr || m_header.node_size == 0)
    {
        return 0;
    }

    if (read_node_internal(0, m_io->arena()->split_source().data()) != k_fs_ok ||
        m_io->arena()->split_source()[8] != k_node_header)
    {
        return 0;
    }

    const std::uint32_t header_cap = map_record_capacity(m_header.node_size);
    const std::uint32_t map_cap = map_node_bit_capacity(m_header.node_size);
    const std::uint32_t covered = map_coverage();

    std::uint32_t add_data = m_header.clump_size / m_header.node_size;
    if (add_data < 8u)
    {
        add_data = 8u;
    }

    std::uint32_t add_map = 0;
    if (m_header.total_nodes + add_data > covered)
    {
        if (map_cap == 0)
        {
            return 0;
        }
        // Solve for extra map nodes needed to cover new total.
        for (std::uint32_t iter = 0; iter < 8u; ++iter)
        {
            const std::uint32_t new_total = m_header.total_nodes + add_data + add_map;
            std::uint32_t need_maps = 0;
            if (new_total > header_cap)
            {
                need_maps = (new_total - header_cap + map_cap - 1u) / map_cap;
            }
            // Existing map node count from coverage.
            const std::uint32_t have_maps =
                (covered > header_cap) ? (covered - header_cap) / map_cap : 0u;
            const std::uint32_t want_extra = (need_maps > have_maps) ? (need_maps - have_maps) : 0u;
            if (want_extra == add_map)
            {
                break;
            }
            add_map = want_extra;
        }
    }

    // Within header capacity only: clamp data growth to remaining header bits.
    if (m_header.total_nodes < header_cap && add_map == 0)
    {
        if (m_header.total_nodes + add_data > header_cap)
        {
            add_data = header_cap - m_header.total_nodes;
        }
    }

    const std::uint32_t add_nodes = add_data + add_map;
    if (add_nodes == 0)
    {
        return 0;
    }

    if (m_extend_fn(m_extend_ctx, add_nodes) != k_fs_ok)
    {
        return 0;
    }

    if (read_node_internal(0, m_io->arena()->split_source().data()) != k_fs_ok ||
        m_io->arena()->split_source()[8] != k_node_header)
    {
        return 0;
    }

    const std::uint32_t old_total = m_header.total_nodes;
    m_header.total_nodes += add_nodes;
    // New map nodes are used; only data nodes increase free_nodes.
    m_header.free_nodes += add_data;
    store_be32(m_io->arena()->split_source().data() + k_bt_node_desc_size + 22,
               m_header.total_nodes);
    store_be32(m_io->arena()->split_source().data() + k_bt_node_desc_size + 26,
               m_header.free_nodes);

    // Clear header-map bits for any new nodes still inside header capacity.
    std::uint8_t* header_map = m_io->arena()->split_source().data() + k_bt_map_rec_offset;
    const std::uint32_t header_clear_end =
        (m_header.total_nodes < header_cap) ? m_header.total_nodes : header_cap;
    for (std::uint32_t n = old_total; n < header_clear_end; ++n)
    {
        map_bit_clear(header_map, n);
    }

    // Create and chain new map nodes at the start of the newly grown range when
    // growing past header capacity.
    std::uint32_t next_new = old_total;
    if (add_map > 0)
    {
        std::uint32_t prev_f_link = load_be32(m_io->arena()->split_source().data() + 0);
        // Append new map nodes: find tail of existing chain.
        std::uint32_t tail = 0;
        std::uint32_t walk = prev_f_link;
        for (std::uint32_t guard = 0; walk != 0 && guard < old_total; ++guard)
        {
            tail = walk;
            if (read_node_internal(walk, m_node_buf) != k_fs_ok || m_node_buf[8] != k_node_map)
            {
                return 0;
            }
            walk = load_be32(m_node_buf + 0);
        }

        std::uint32_t first_new_map = 0;
        for (std::uint32_t i = 0; i < add_map; ++i)
        {
            const std::uint32_t map_node_num = next_new++;
            if (i == 0)
            {
                first_new_map = map_node_num;
            }
            const std::uint32_t fl = (i + 1u < add_map) ? (map_node_num + 1u) : 0u;
            if (init_map_node(map_node_num, fl) != k_fs_ok)
            {
                return 0;
            }
        }

        if (tail == 0)
        {
            store_be32(m_io->arena()->split_source().data() + 0, first_new_map);
        }
        else
        {
            if (read_node_internal(tail, m_node_buf) != k_fs_ok)
            {
                return 0;
            }
            store_be32(m_node_buf + 0, first_new_map);
            if (write_node_internal(tail, m_node_buf) != k_fs_ok)
            {
                return 0;
            }
        }

        // Mark each new map node used in the map that describes it, and clear
        // bits for the free data nodes that follow.
        // Persist header (f_link + counts) before set_node_map_bit which re-reads it.
        if (write_node_internal(0, m_io->arena()->split_source().data()) != k_fs_ok)
        {
            return 0;
        }

        for (std::uint32_t i = 0; i < add_map; ++i)
        {
            if (set_node_map_bit(old_total + i, true) != k_fs_ok)
            {
                return 0;
            }
        }
        for (std::uint32_t n = old_total + add_map; n < m_header.total_nodes; ++n)
        {
            if (set_node_map_bit(n, false) != k_fs_ok)
            {
                return 0;
            }
        }
    }
    else
    {
        if (write_node_internal(0, m_io->arena()->split_source().data()) != k_fs_ok)
        {
            return 0;
        }
        // Clear overflow bits for newly added free data nodes when extending
        // inside existing map-node coverage.
        if (old_total >= header_cap)
        {
            for (std::uint32_t n = old_total; n < m_header.total_nodes; ++n)
            {
                if (set_node_map_bit(n, false) != k_fs_ok)
                {
                    return 0;
                }
            }
        }
    }

    return allocate_node_from_map();
}

std::uint16_t b_tree::record_bytes(std::uint16_t key_len, std::uint16_t data_len)
{
    const std::uint16_t key_end = align_up2(2u + key_len);
    return align_up2(static_cast<std::uint32_t>(key_end) + data_len);
}

std::uint32_t b_tree::map_record_capacity(std::uint16_t node_size)
{
    const std::uint32_t free_offset =
        static_cast<std::uint32_t>(node_size) - 2u * (k_bt_header_node_records + 1u);
    if (free_offset <= k_bt_map_rec_offset)
    {
        return 0;
    }
    return (free_offset - k_bt_map_rec_offset) * 8u;
}

std::uint32_t b_tree::map_node_bit_capacity(std::uint16_t node_size)
{
    // TN1150: map record = node_size - 20 (descriptor + 2 offsets + 2 free).
    if (node_size < 20u)
    {
        return 0;
    }
    return (static_cast<std::uint32_t>(node_size) - 20u) * 8u;
}

std::uint32_t b_tree::allocate_node_from_map()
{
    if (m_header.free_nodes == 0)
    {
        return 0;
    }
    if (read_node_internal(0, m_io->arena()->split_source().data()) != k_fs_ok ||
        m_io->arena()->split_source()[8] != k_node_header)
    {
        return 0;
    }

    const std::uint32_t header_cap = map_record_capacity(m_header.node_size);
    const std::uint32_t header_limit =
        (m_header.total_nodes < header_cap) ? m_header.total_nodes : header_cap;
    std::uint8_t* header_map = m_io->arena()->split_source().data() + k_bt_map_rec_offset;

    for (std::uint32_t n = 1; n < header_limit; ++n)
    {
        if (map_bit_get(header_map, n))
        {
            continue;
        }

        map_bit_set(header_map, n);
        --m_header.free_nodes;
        store_be32(m_io->arena()->split_source().data() + k_bt_node_desc_size + 26,
                   m_header.free_nodes);
        if (write_node_internal(0, m_io->arena()->split_source().data()) != k_fs_ok)
        {
            return 0;
        }
        return n;
    }

    // Overflow map nodes: bits for node_num >= header_cap.
    const std::uint32_t map_cap = map_node_bit_capacity(m_header.node_size);
    if (map_cap == 0 || m_header.total_nodes <= header_cap)
    {
        return 0;
    }

    std::uint32_t map_node = load_be32(m_io->arena()->split_source().data() + 0);
    std::uint32_t base = header_cap;
    for (std::uint32_t guard = 0; map_node != 0 && guard < m_header.total_nodes; ++guard)
    {
        if (read_node_internal(map_node, m_node_buf) != k_fs_ok || m_node_buf[8] != k_node_map)
        {
            return 0;
        }

        std::uint8_t* map = m_node_buf + k_bt_node_desc_size;
        const std::uint32_t limit =
            (m_header.total_nodes < base + map_cap) ? m_header.total_nodes : (base + map_cap);
        for (std::uint32_t n = base; n < limit; ++n)
        {
            const std::uint32_t local = n - base;
            if (map_bit_get(map, local))
            {
                continue;
            }
            map_bit_set(map, local);
            if (write_node_internal(map_node, m_node_buf) != k_fs_ok)
            {
                return 0;
            }
            --m_header.free_nodes;
            // Persist free_nodes in header (m_io->arena()->split_source() still holds it).
            store_be32(m_io->arena()->split_source().data() + k_bt_node_desc_size + 26,
                       m_header.free_nodes);
            if (write_node_internal(0, m_io->arena()->split_source().data()) != k_fs_ok)
            {
                return 0;
            }
            return n;
        }

        base += map_cap;
        map_node = load_be32(m_node_buf + 0);
    }
    return 0;
}

std::int32_t b_tree::ensure_free_nodes(std::uint32_t need)
{
    if (m_header.free_nodes >= need)
    {
        return k_fs_ok;
    }

    // allocate_node() only takes the "grow the fork" branch once the
    // free-node map is fully exhausted (allocate_nodeFromMap returns 0
    // only when free_nodes==0); a nonzero-but-insufficient free_nodes
    // (e.g. 2 free, 3 needed for a multi-level split cascade) would
    // otherwise let allocate_node() keep quietly recycling the same
    // handful of existing free nodes forever. Drain what's currently
    // free first (remembering the node numbers) so the next call is
    // forced to grow, then hand everything back.
    std::array<std::uint32_t, 8> drained{};
    std::uint32_t drained_count = 0;
    std::int32_t result = k_fs_ok;

    while (m_header.free_nodes > 0 && result == k_fs_ok)
    {
        if (drained_count >= drained.size())
        {
            result = k_fs_err_corrupt;
            break;
        }
        const std::uint32_t n = allocate_node();
        if (n == 0)
        {
            result = k_fs_err_disk_full;
            break;
        }
        drained[drained_count++] = n;
    }

    while (result == k_fs_ok && m_header.free_nodes < need)
    {
        if (drained_count >= drained.size())
        {
            result = k_fs_err_corrupt;
            break;
        }
        const std::uint32_t n = allocate_node();
        if (n == 0)
        {
            result = k_fs_err_disk_full;
            break;
        }
        drained[drained_count++] = n;
    }

    for (std::uint32_t i = 0; i < drained_count; ++i)
    {
        const std::int32_t fr = free_node(drained[i]);
        if (fr != k_fs_ok && result == k_fs_ok)
        {
            result = fr;
        }
    }
    return result;
}

std::int32_t b_tree::read_node_internal(std::uint32_t node_num, std::uint8_t* buf)
{
    if (m_io == nullptr || m_fork == nullptr || buf == nullptr)
    {
        return k_fs_err_invalid;
    }
    const std::uint64_t off = static_cast<std::uint64_t>(node_num) * m_header.node_size;
    const std::int32_t rc = extent_map::read_fork(*m_io, *m_fork, off, buf, m_header.node_size);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    // Overlay in-flight journal payloads so deferred home writes still
    // read-your-writes within the open transaction.
    if (m_journal != nullptr && m_journal->enabled() && m_journal->in_transaction())
    {
        const std::uint32_t block_size = m_io->block_size();
        if (block_size == 0 || (m_header.node_size % block_size) != 0)
        {
            return k_fs_err_corrupt;
        }
        const std::uint32_t blocks_per_node = m_header.node_size / block_size;
        const std::uint32_t first_logical = static_cast<std::uint32_t>(off / block_size);
        for (std::uint32_t i = 0; i < blocks_per_node; ++i)
        {
            std::uint32_t phys = 0;
            const std::int32_t rr = extent_map::resolve(*m_fork, first_logical + i, phys);
            if (rr != k_fs_ok)
            {
                return rr;
            }
            bool found = false;
            const std::int32_t lr = m_journal->read_logged_block(phys, buf + i * block_size, found);
            if (lr != k_fs_ok)
            {
                return lr;
            }
        }
    }

    // Reject corrupted leaf/index nodes before any caller (search, insert,
    // delete, enumeration) trusts num_records, the offset table, or a
    // record's key length to index into this buffer. Header/map nodes use
    // fixed layouts decoded separately and are not covered here.
    node_desc d{};
    parse_desc(buf, d);
    if ((d.kind == k_node_leaf || d.kind == k_node_index) && !validate_node_records(buf, d))
    {
        return k_fs_err_corrupt;
    }
    return k_fs_ok;
}

std::int32_t b_tree::write_node_internal(std::uint32_t node_num, const std::uint8_t* buf)
{
    if (m_io == nullptr || m_fork == nullptr || buf == nullptr)
    {
        return k_fs_err_invalid;
    }
    const std::uint64_t off = static_cast<std::uint64_t>(node_num) * m_header.node_size;

    // Stage catalog/extents node payloads into the redo journal when a
    // transaction is open. Home-block writes wait for commit() so a crash
    // before the dirty marker still leaves a clean, replayable volume.
    if (m_journal != nullptr && m_journal->enabled() && m_journal->in_transaction())
    {
        const std::uint32_t block_size = m_io->block_size();
        if (block_size == 0 || (m_header.node_size % block_size) != 0)
        {
            return k_fs_err_corrupt;
        }
        const std::uint32_t blocks_per_node = m_header.node_size / block_size;
        const std::uint32_t first_logical = static_cast<std::uint32_t>(off / block_size);
        for (std::uint32_t i = 0; i < blocks_per_node; ++i)
        {
            std::uint32_t phys = 0;
            const std::int32_t rr = extent_map::resolve(*m_fork, first_logical + i, phys);
            if (rr != k_fs_ok)
            {
                return rr;
            }
            const std::int32_t lr = m_journal->log_block(phys, buf + i * block_size, block_size);
            if (lr != k_fs_ok)
            {
                return lr;
            }
        }
        return k_fs_ok;
    }

    return extent_map::write_fork(*m_io, *m_fork, off, buf, m_header.node_size);
}

std::uint32_t b_tree::map_coverage()
{
    const std::uint32_t header_cap = map_record_capacity(m_header.node_size);
    const std::uint32_t map_cap = map_node_bit_capacity(m_header.node_size);
    if (map_cap == 0 || m_io->arena()->split_source()[8] != k_node_header)
    {
        return header_cap;
    }

    std::uint32_t map_count = 0;
    std::uint32_t n = load_be32(m_io->arena()->split_source().data() + 0);
    // Bound walks by total_nodes to avoid cycles on corrupt media.
    for (std::uint32_t guard = 0; n != 0 && guard < m_header.total_nodes; ++guard)
    {
        ++map_count;
        if (read_node_internal(n, m_node_buf) != k_fs_ok || m_node_buf[8] != k_node_map)
        {
            break;
        }
        n = load_be32(m_node_buf + 0);
    }
    return header_cap + map_count * map_cap;
}

std::int32_t b_tree::init_map_node(std::uint32_t node_num, std::uint32_t f_link)
{
    std::memset(m_node_buf, 0, m_header.node_size);
    node_desc d{};
    d.f_link = f_link;
    d.b_link = 0;
    d.kind = k_node_map;
    d.height = 0;
    d.num_records = 1;
    write_desc(m_node_buf, d);

    const std::uint16_t map_bytes = static_cast<std::uint16_t>(m_header.node_size - 20u);
    const std::uint16_t map_end = static_cast<std::uint16_t>(k_bt_node_desc_size + map_bytes);
    set_record_offset(m_node_buf, 0, k_bt_node_desc_size);
    set_record_offset(m_node_buf, 1, map_end);
    return write_node_internal(node_num, m_node_buf);
}

std::int32_t b_tree::set_node_map_bit(std::uint32_t node_num, bool used)
{
    if (node_num == 0 || node_num >= m_header.total_nodes)
    {
        return k_fs_err_invalid;
    }

    const std::uint32_t header_cap = map_record_capacity(m_header.node_size);
    if (node_num < header_cap)
    {
        if (read_node_internal(0, m_io->arena()->split_source().data()) != k_fs_ok ||
            m_io->arena()->split_source()[8] != k_node_header)
        {
            return k_fs_err_corrupt;
        }
        std::uint8_t* map = m_io->arena()->split_source().data() + k_bt_map_rec_offset;
        if (used)
        {
            map_bit_set(map, node_num);
        }
        else
        {
            map_bit_clear(map, node_num);
        }
        return write_node_internal(0, m_io->arena()->split_source().data());
    }

    const std::uint32_t map_cap = map_node_bit_capacity(m_header.node_size);
    if (map_cap == 0 || read_node_internal(0, m_io->arena()->split_source().data()) != k_fs_ok ||
        m_io->arena()->split_source()[8] != k_node_header)
    {
        return k_fs_err_corrupt;
    }

    std::uint32_t remain = node_num - header_cap;
    std::uint32_t map_node = load_be32(m_io->arena()->split_source().data() + 0);
    for (std::uint32_t guard = 0; map_node != 0 && guard < m_header.total_nodes; ++guard)
    {
        if (read_node_internal(map_node, m_node_buf) != k_fs_ok || m_node_buf[8] != k_node_map)
        {
            return k_fs_err_corrupt;
        }
        if (remain < map_cap)
        {
            std::uint8_t* map = m_node_buf + k_bt_node_desc_size;
            if (used)
            {
                map_bit_set(map, remain);
            }
            else
            {
                map_bit_clear(map, remain);
            }
            return write_node_internal(map_node, m_node_buf);
        }
        remain -= map_cap;
        map_node = load_be32(m_node_buf + 0);
    }
    return k_fs_err_corrupt;
}

bool b_tree::get_node_map_bit(std::uint32_t node_num, bool& used_out)
{
    used_out = false;
    if (node_num >= m_header.total_nodes)
    {
        return false;
    }

    const std::uint32_t header_cap = map_record_capacity(m_header.node_size);
    if (node_num < header_cap)
    {
        if (read_node_internal(0, m_io->arena()->split_source().data()) != k_fs_ok ||
            m_io->arena()->split_source()[8] != k_node_header)
        {
            return false;
        }
        used_out =
            map_bit_get(m_io->arena()->split_source().data() + k_bt_map_rec_offset, node_num);
        return true;
    }

    const std::uint32_t map_cap = map_node_bit_capacity(m_header.node_size);
    if (map_cap == 0 || read_node_internal(0, m_io->arena()->split_source().data()) != k_fs_ok ||
        m_io->arena()->split_source()[8] != k_node_header)
    {
        return false;
    }

    std::uint32_t remain = node_num - header_cap;
    std::uint32_t map_node = load_be32(m_io->arena()->split_source().data() + 0);
    for (std::uint32_t guard = 0; map_node != 0 && guard < m_header.total_nodes; ++guard)
    {
        if (read_node_internal(map_node, m_node_buf) != k_fs_ok || m_node_buf[8] != k_node_map)
        {
            return false;
        }
        if (remain < map_cap)
        {
            used_out = map_bit_get(m_node_buf + k_bt_node_desc_size, remain);
            return true;
        }
        remain -= map_cap;
        map_node = load_be32(m_node_buf + 0);
    }
    return false;
}

void b_tree::parse_desc(const std::uint8_t* buf, node_desc& d) const
{
    d.f_link = load_be32(buf + 0);
    d.b_link = load_be32(buf + 4);
    d.kind = buf[8];
    d.height = buf[9];
    d.num_records = load_be16(buf + 10);
}

void b_tree::write_desc(std::uint8_t* buf, const node_desc& d) const
{
    store_be32(buf + 0, d.f_link);
    store_be32(buf + 4, d.b_link);
    buf[8] = d.kind;
    buf[9] = d.height;
    store_be16(buf + 10, d.num_records);
    store_be16(buf + 12, 0);
}

bool b_tree::validate_node_records(const std::uint8_t* buf, const node_desc& d) const
{
    const std::uint16_t node_size = m_header.node_size;
    const std::uint32_t table_bytes = 2u * (static_cast<std::uint32_t>(d.num_records) + 1u);
    if (table_bytes > node_size || node_size - table_bytes < k_bt_node_desc_size)
    {
        return false;
    }
    const std::uint16_t table_start = static_cast<std::uint16_t>(node_size - table_bytes);

    std::uint16_t prev_off = static_cast<std::uint16_t>(k_bt_node_desc_size);
    for (std::uint16_t i = 0; i < d.num_records; ++i)
    {
        const std::uint16_t off = record_offset(buf, i);
        const std::uint16_t next_off = record_offset(buf, static_cast<std::uint16_t>(i + 1));
        if (off < prev_off || off > table_start || next_off < off || next_off > table_start)
        {
            return false;
        }

        const std::uint16_t key_len = key_len_field(buf + off);
        const std::uint32_t key_end = static_cast<std::uint32_t>(off) + 2u + key_len;
        if (key_len > m_header.max_key_length || key_end > next_off)
        {
            return false;
        }
        prev_off = off;
    }
    return true;
}

std::uint16_t b_tree::record_offset(const std::uint8_t* buf, std::uint16_t index) const
{
    const std::uint16_t node_size = m_header.node_size;
    const std::uint16_t table_base = static_cast<std::uint16_t>(node_size - 2 * (index + 1));
    return load_be16(buf + table_base);
}

void b_tree::set_record_offset(std::uint8_t* buf, std::uint16_t index, std::uint16_t off) const
{
    const std::uint16_t node_size = m_header.node_size;
    const std::uint16_t table_base = static_cast<std::uint16_t>(node_size - 2 * (index + 1));
    store_be16(buf + table_base, off);
}

std::uint16_t b_tree::record_data_offset(const std::uint8_t* buf, std::uint16_t index) const
{
    const std::uint16_t off = record_offset(buf, index);
    const std::uint16_t key_len = key_len_field(buf + off);
    return align_up2(static_cast<std::uint32_t>(off) + 2u + key_len);
}

std::int32_t b_tree::search_node(const std::uint8_t* key, std::uint16_t key_len, key_compare cmp,
                                 void* ctx, std::uint16_t& record_index, bool& found) const
{
    node_desc d{};
    parse_desc(m_node_buf, d);
    found = false;
    record_index = 0;

    std::int32_t lo = 0;
    std::int32_t hi = static_cast<std::int32_t>(d.num_records) - 1;
    std::int32_t result = 1;

    while (lo <= hi)
    {
        const std::int32_t mid = (lo + hi) / 2;
        std::uint16_t rec_key_len = 0;
        const std::uint8_t* rec_key = record_key(static_cast<std::uint16_t>(mid), rec_key_len);
        result = cmp(key, key_len, rec_key, rec_key_len, ctx);
        if (result == 0)
        {
            record_index = static_cast<std::uint16_t>(mid);
            found = true;
            return k_fs_ok;
        }

        if (result < 0)
        {
            hi = mid - 1;
        }
        else
        {
            lo = mid + 1;
        }
    }

    record_index = static_cast<std::uint16_t>(lo);
    return k_fs_ok;
}

std::int32_t b_tree::insert_into_leaf(std::uint32_t node_num, const std::uint8_t* key,
                                      std::uint16_t key_len, const std::uint8_t* data,
                                      std::uint16_t data_len, key_compare cmp, void* ctx)
{
    const std::int32_t rc = read_node(node_num);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    std::uint16_t idx = 0;
    bool found = false;
    const std::int32_t searched = search_node(key, key_len, cmp, ctx, idx, found);
    if (searched != k_fs_ok)
    {
        return searched;
    }
    if (found)
    {
        return k_fs_err_exists;
    }

    const std::uint16_t rec_size = record_bytes(key_len, data_len);
    if (free_space(m_node_buf) >= rec_size + 2)
    {
        const std::int32_t ir = insert_record(m_node_buf, idx, key, key_len, data, data_len);
        if (ir != k_fs_ok)
        {
            return ir;
        }

        m_header.leaf_records++;
        const std::int32_t wn = write_node(node_num);
        if (wn != k_fs_ok)
        {
            return wn;
        }

        return write_header(m_header);
    }

    // Leaf split always needs one new node; depth-1 also needs a new root.
    // Index parent may also need a split (+1) and possibly a new root (+1).
    std::uint32_t nodes_needed = (m_header.depth <= 1) ? 2u : 1u;
    if (m_header.depth > 1)
    {
        std::uint32_t parent = 0;
        std::uint16_t parent_idx = 0;
        if (find_parent(node_num, parent, parent_idx) == k_fs_ok)
        {
            const std::int32_t pr = read_node(parent);
            if (pr != k_fs_ok)
            {
                return pr;
            }
            const std::uint16_t max_need = record_bytes(m_header.max_key_length, 4);
            if (free_space(m_node_buf) < max_need + 2)
            {
                nodes_needed = (parent == m_header.root) ? 3u : 2u;
            }
        }
    }

    if (m_fork == nullptr)
    {
        return k_fs_err_disk_full;
    }
    if (m_header.free_nodes < nodes_needed)
    {
        const std::int32_t ef = ensure_free_nodes(nodes_needed);
        if (ef != k_fs_ok)
        {
            return ef;
        }
    }

    std::array<std::uint8_t, k_catalog_key_max_length> promote_key{};
    std::uint16_t promote_key_len = 0;
    std::uint32_t new_right = 0;
    const std::int32_t sp = split_leaf(node_num, key, key_len, data, data_len, cmp, ctx,
                                       promote_key.data(), promote_key_len, new_right);
    if (sp != k_fs_ok)
    {
        return sp;
    }

    m_header.leaf_records++;
    if (node_num == m_header.last_leaf)
    {
        m_header.last_leaf = new_right;
    }

    if (node_num == m_header.root || m_header.depth <= 1)
    {
        const std::uint32_t new_root = allocate_node();
        if (new_root == 0)
        {
            return k_fs_err_disk_full;
        }
        const std::int32_t wh_early = write_header(m_header);
        if (wh_early != k_fs_ok)
        {
            return wh_early;
        }

        std::array<std::uint8_t, k_catalog_key_max_length> left_key{};
        std::uint16_t left_key_len = 0;
        const std::int32_t rl = read_node(node_num);
        if (rl != k_fs_ok)
        {
            return rl;
        }

        {
            std::uint16_t k_l = 0;
            const std::uint8_t* k = record_key(0, k_l);
            if (k_l > left_key.size())
            {
                return k_fs_err_corrupt;
            }
            left_key_len = k_l;
            std::memcpy(left_key.data(), k, k_l);
        }

        std::memset(m_node_buf, 0, m_header.node_size);
        node_desc nd{};
        nd.kind = k_node_index;
        nd.height = 2;
        write_desc(m_node_buf, nd);
        set_record_offset(m_node_buf, 0, k_bt_node_desc_size);

        std::uint8_t left_child[4];
        store_be32(left_child, node_num);
        const std::int32_t i0 =
            insert_record(m_node_buf, 0, left_key.data(), left_key_len, left_child, 4);
        if (i0 != k_fs_ok)
        {
            return i0;
        }

        std::uint8_t right_child[4];
        store_be32(right_child, new_right);
        const std::int32_t i1 =
            insert_record(m_node_buf, 1, promote_key.data(), promote_key_len, right_child, 4);
        if (i1 != k_fs_ok)
        {
            return i1;
        }

        m_header.root = new_root;
        m_header.depth = 2;
        m_header.first_leaf = node_num;
        m_header.last_leaf = new_right;
        const std::int32_t wn = write_node(new_root);
        if (wn != k_fs_ok)
        {
            return wn;
        }

        return write_header(m_header);
    }

    std::uint32_t parent = 0;
    std::uint16_t unused = 0;
    const std::int32_t fp = find_parent(node_num, parent, unused);
    if (fp != k_fs_ok)
    {
        return fp;
    }
    return insert_into_index(parent, promote_key.data(), promote_key_len, new_right, cmp, ctx);
}

std::int32_t b_tree::split_leaf(std::uint32_t leaf_num, const std::uint8_t* key,
                                std::uint16_t key_len, const std::uint8_t* data,
                                std::uint16_t data_len, key_compare cmp, void* ctx,
                                std::uint8_t* promote_key, std::uint16_t& promote_key_len,
                                std::uint32_t& new_right_node)
{
    const std::int32_t rr = read_node(leaf_num);
    if (rr != k_fs_ok)
    {
        return rr;
    }

    std::uint16_t idx = 0;
    bool found = false;
    const std::int32_t searched = search_node(key, key_len, cmp, ctx, idx, found);
    if (searched != k_fs_ok)
    {
        return searched;
    }
    if (found)
    {
        return k_fs_err_exists;
    }

    node_desc src{};
    parse_desc(m_node_buf, src);
    if (src.num_records < 1)
    {
        return k_fs_err_no_space;
    }

    static_assert(k_catalog_node_size <= k_max_node_size, "split scratch sized for max node");
    const std::uint32_t orig_b_link = src.b_link;
    const std::uint32_t orig_f_link = src.f_link;
    const std::uint16_t total = static_cast<std::uint16_t>(src.num_records + 1);
    const std::uint16_t mid = static_cast<std::uint16_t>(total / 2);
    if (mid == 0 || mid >= total)
    {
        return k_fs_err_no_space;
    }

    // Allocate (and persist header map) before snapshotting the leaf into
    // m_io->arena()->split_source() — allocate_node/write_header also use that scratch.
    new_right_node = allocate_node();
    if (new_right_node == 0)
    {
        return k_fs_err_disk_full;
    }

    const std::int32_t wh_early = write_header(m_header);
    if (wh_early != k_fs_ok)
    {
        return wh_early;
    }

    const std::int32_t reread = read_node(leaf_num);
    if (reread != k_fs_ok)
    {
        return reread;
    }
    std::memcpy(m_io->arena()->split_source().data(), m_node_buf, m_header.node_size);

    auto key_from_source = [this](std::uint16_t index, std::uint16_t& out_key_len)
    {
        const std::uint16_t off = record_offset(m_io->arena()->split_source().data(), index);
        const std::uint8_t* rec = m_io->arena()->split_source().data() + off;
        out_key_len = key_len_field(rec);
        return rec + 2;
    };
    auto data_from_source = [this](std::uint16_t index, std::uint16_t& out_data_len)
    {
        const std::uint16_t data_off =
            record_data_offset(m_io->arena()->split_source().data(), index);
        const std::uint16_t next_off = record_offset(m_io->arena()->split_source().data(),
                                                     static_cast<std::uint16_t>(index + 1));
        out_data_len = static_cast<std::uint16_t>(next_off - data_off);
        return m_io->arena()->split_source().data() + data_off;
    };

    auto fill_half = [&](std::uint16_t begin, std::uint16_t end, std::uint16_t& out_count,
                         bool capture_promote) -> std::int32_t
    {
        std::memset(m_node_buf, 0, m_header.node_size);
        node_desc half{};
        half.kind = k_node_leaf;
        half.height = 1;
        write_desc(m_node_buf, half);
        set_record_offset(m_node_buf, 0, k_bt_node_desc_size);
        out_count = 0;
        for (std::uint16_t p = begin; p < end; ++p)
        {
            std::array<std::uint8_t, k_catalog_key_max_length> k_copy{};
            std::array<std::uint8_t, k_catalog_record_max> d_copy{};
            std::uint16_t k_l = 0;
            std::uint16_t d_l = 0;

            if (p == idx)
            {
                if (key_len > k_copy.size() || data_len > d_copy.size())
                {
                    return k_fs_err_invalid;
                }
                k_l = key_len;
                d_l = data_len;
                std::memcpy(k_copy.data(), key, key_len);
                std::memcpy(d_copy.data(), data, data_len);
            }
            else
            {
                const std::uint16_t src_idx = static_cast<std::uint16_t>(p < idx ? p : (p - 1));
                const std::uint8_t* k = key_from_source(src_idx, k_l);
                const std::uint8_t* dat = data_from_source(src_idx, d_l);
                if (k_l > k_copy.size() || d_l > d_copy.size())
                {
                    return k_fs_err_corrupt;
                }
                std::memcpy(k_copy.data(), k, k_l);
                std::memcpy(d_copy.data(), dat, d_l);
            }

            if (capture_promote && out_count == 0)
            {
                promote_key_len = k_l;
                std::memcpy(promote_key, k_copy.data(), k_l);
            }

            const std::int32_t ir =
                insert_record(m_node_buf, out_count, k_copy.data(), k_l, d_copy.data(), d_l);
            if (ir != k_fs_ok)
            {
                return ir;
            }
            ++out_count;
        }
        return k_fs_ok;
    };

    std::uint16_t left_count = 0;
    const std::int32_t fl = fill_half(0, mid, left_count, false);
    if (fl != k_fs_ok)
    {
        return fl;
    }
    node_desc left_desc{};
    parse_desc(m_node_buf, left_desc);
    left_desc.f_link = new_right_node;
    left_desc.b_link = orig_b_link;
    write_desc(m_node_buf, left_desc);
    const std::int32_t wl = write_node(leaf_num);
    if (wl != k_fs_ok)
    {
        return wl;
    }

    std::uint16_t right_count = 0;
    const std::int32_t fr = fill_half(mid, total, right_count, true);
    if (fr != k_fs_ok)
    {
        return fr;
    }
    node_desc right_desc{};
    parse_desc(m_node_buf, right_desc);
    right_desc.b_link = leaf_num;
    right_desc.f_link = orig_f_link;
    write_desc(m_node_buf, right_desc);
    return write_node_internal(new_right_node, m_node_buf);
}

std::int32_t b_tree::insert_into_index(std::uint32_t node_num, const std::uint8_t* key,
                                       std::uint16_t key_len, std::uint32_t child_node,
                                       key_compare cmp, void* ctx)
{
    const std::int32_t rc = read_node(node_num);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    std::uint8_t child_data[4];
    store_be32(child_data, child_node);

    node_desc d{};
    parse_desc(m_node_buf, d);
    const std::uint16_t rec_size = record_bytes(key_len, 4);
    if (free_space(m_node_buf) >= rec_size + 2)
    {
        std::uint16_t idx = 0;
        bool found = false;
        const std::int32_t searched = search_node(key, key_len, cmp, ctx, idx, found);
        if (searched != k_fs_ok)
        {
            return searched;
        }
        const std::int32_t ir = insert_record(m_node_buf, idx, key, key_len, child_data, 4);
        if (ir != k_fs_ok)
        {
            return ir;
        }

        const std::int32_t wn = write_node(node_num);
        if (wn != k_fs_ok)
        {
            return wn;
        }

        return write_header(m_header);
    }

    {
        const std::int32_t ef = ensure_free_nodes(1);
        if (ef != k_fs_ok)
        {
            return ef;
        }
    }

    std::array<std::uint8_t, k_catalog_key_max_length> promote_key{};
    std::uint16_t promote_key_len = 0;
    std::uint32_t new_right = 0;
    const std::int32_t sp = split_index(node_num, key, key_len, child_node, cmp, ctx,
                                        promote_key.data(), promote_key_len, new_right);
    if (sp != k_fs_ok)
    {
        return sp;
    }

    if (node_num == m_header.root)
    {
        {
            const std::int32_t ef = ensure_free_nodes(1);
            if (ef != k_fs_ok)
            {
                return ef;
            }
        }
        const std::uint32_t new_root = allocate_node();
        if (new_root == 0)
        {
            return k_fs_err_disk_full;
        }
        const std::int32_t wh_early = write_header(m_header);
        if (wh_early != k_fs_ok)
        {
            return wh_early;
        }

        std::array<std::uint8_t, k_catalog_key_max_length> left_key{};
        std::uint16_t left_key_len = 0;
        const std::int32_t rl = read_node(node_num);
        if (rl != k_fs_ok)
        {
            return rl;
        }
        {
            std::uint16_t k_l = 0;
            const std::uint8_t* k = record_key(0, k_l);
            if (k_l > left_key.size())
            {
                return k_fs_err_corrupt;
            }
            left_key_len = k_l;
            std::memcpy(left_key.data(), k, k_l);
        }

        node_desc old_root{};
        parse_desc(m_node_buf, old_root);
        const std::uint8_t new_height = static_cast<std::uint8_t>(old_root.height + 1);

        std::memset(m_node_buf, 0, m_header.node_size);
        node_desc nd{};
        nd.kind = k_node_index;
        nd.height = new_height;
        write_desc(m_node_buf, nd);
        set_record_offset(m_node_buf, 0, k_bt_node_desc_size);

        std::uint8_t left_child[4];
        store_be32(left_child, node_num);
        const std::int32_t i0 =
            insert_record(m_node_buf, 0, left_key.data(), left_key_len, left_child, 4);
        if (i0 != k_fs_ok)
        {
            return i0;
        }
        std::uint8_t right_child[4];
        store_be32(right_child, new_right);
        const std::int32_t i1 =
            insert_record(m_node_buf, 1, promote_key.data(), promote_key_len, right_child, 4);
        if (i1 != k_fs_ok)
        {
            return i1;
        }

        m_header.root = new_root;
        m_header.depth = static_cast<std::uint16_t>(m_header.depth + 1);
        const std::int32_t wn = write_node(new_root);
        if (wn != k_fs_ok)
        {
            return wn;
        }
        return write_header(m_header);
    }

    std::uint32_t parent = 0;
    std::uint16_t unused = 0;
    const std::int32_t fp = find_parent(node_num, parent, unused);
    if (fp != k_fs_ok)
    {
        return fp;
    }
    return insert_into_index(parent, promote_key.data(), promote_key_len, new_right, cmp, ctx);
}

std::int32_t b_tree::split_index(std::uint32_t index_num, const std::uint8_t* key,
                                 std::uint16_t key_len, std::uint32_t child_node, key_compare cmp,
                                 void* ctx, std::uint8_t* promote_key,
                                 std::uint16_t& promote_key_len, std::uint32_t& new_right_node)
{
    const std::int32_t rr = read_node(index_num);
    if (rr != k_fs_ok)
    {
        return rr;
    }

    std::uint16_t idx = 0;
    bool found = false;
    const std::int32_t searched = search_node(key, key_len, cmp, ctx, idx, found);
    if (searched != k_fs_ok)
    {
        return searched;
    }

    node_desc src{};
    parse_desc(m_node_buf, src);
    if (src.num_records < 1)
    {
        return k_fs_err_no_space;
    }

    const std::uint8_t src_height = src.height;
    const std::uint16_t total = static_cast<std::uint16_t>(src.num_records + 1);
    const std::uint16_t mid = static_cast<std::uint16_t>(total / 2);
    if (mid == 0 || mid >= total)
    {
        return k_fs_err_no_space;
    }

    new_right_node = allocate_node();
    if (new_right_node == 0)
    {
        return k_fs_err_disk_full;
    }
    const std::int32_t wh_early = write_header(m_header);
    if (wh_early != k_fs_ok)
    {
        return wh_early;
    }

    const std::int32_t reread = read_node(index_num);
    if (reread != k_fs_ok)
    {
        return reread;
    }
    std::memcpy(m_io->arena()->split_source().data(), m_node_buf, m_header.node_size);

    std::uint8_t child_data[4];
    store_be32(child_data, child_node);

    auto key_from_source = [this](std::uint16_t index, std::uint16_t& out_key_len)
    {
        const std::uint16_t off = record_offset(m_io->arena()->split_source().data(), index);
        const std::uint8_t* rec = m_io->arena()->split_source().data() + off;
        out_key_len = key_len_field(rec);
        return rec + 2;
    };
    auto data_from_source = [this](std::uint16_t index, std::uint16_t& out_data_len)
    {
        const std::uint16_t data_off =
            record_data_offset(m_io->arena()->split_source().data(), index);
        const std::uint16_t next_off = record_offset(m_io->arena()->split_source().data(),
                                                     static_cast<std::uint16_t>(index + 1));
        out_data_len = static_cast<std::uint16_t>(next_off - data_off);
        return m_io->arena()->split_source().data() + data_off;
    };

    auto fill_half = [&](std::uint16_t begin, std::uint16_t end, std::uint16_t& out_count,
                         bool capture_promote) -> std::int32_t
    {
        std::memset(m_node_buf, 0, m_header.node_size);
        node_desc half{};
        half.kind = k_node_index;
        half.height = src_height;
        write_desc(m_node_buf, half);
        set_record_offset(m_node_buf, 0, k_bt_node_desc_size);
        out_count = 0;
        for (std::uint16_t p = begin; p < end; ++p)
        {
            std::array<std::uint8_t, k_catalog_key_max_length> k_copy{};
            std::uint8_t d_copy[4];
            std::uint16_t k_l = 0;
            std::uint16_t d_l = 4;

            if (p == idx)
            {
                if (key_len > k_copy.size())
                {
                    return k_fs_err_invalid;
                }
                k_l = key_len;
                std::memcpy(k_copy.data(), key, key_len);
                std::memcpy(d_copy, child_data, 4);
            }
            else
            {
                const std::uint16_t src_idx = static_cast<std::uint16_t>(p < idx ? p : (p - 1));
                const std::uint8_t* k = key_from_source(src_idx, k_l);
                const std::uint8_t* dat = data_from_source(src_idx, d_l);
                if (k_l > k_copy.size() || d_l < 4)
                {
                    return k_fs_err_corrupt;
                }
                std::memcpy(k_copy.data(), k, k_l);
                std::memcpy(d_copy, dat, 4);
            }

            if (capture_promote && out_count == 0)
            {
                promote_key_len = k_l;
                std::memcpy(promote_key, k_copy.data(), k_l);
            }

            const std::int32_t ir =
                insert_record(m_node_buf, out_count, k_copy.data(), k_l, d_copy, 4);
            if (ir != k_fs_ok)
            {
                return ir;
            }
            ++out_count;
        }
        return k_fs_ok;
    };

    std::uint16_t left_count = 0;
    const std::int32_t fl = fill_half(0, mid, left_count, false);
    if (fl != k_fs_ok)
    {
        return fl;
    }
    const std::int32_t wl = write_node(index_num);
    if (wl != k_fs_ok)
    {
        return wl;
    }

    std::uint16_t right_count = 0;
    const std::int32_t fr = fill_half(mid, total, right_count, true);
    if (fr != k_fs_ok)
    {
        return fr;
    }
    return write_node_internal(new_right_node, m_node_buf);
}

std::int32_t b_tree::find_parent(std::uint32_t child, std::uint32_t& parent_out,
                                 std::uint16_t& child_rec_index)
{
    for (std::uint8_t i = 1; i < m_path_len; ++i)
    {
        if (m_path_node[i] == child)
        {
            parent_out = m_path_node[i - 1];
            child_rec_index = m_path_child_idx[i - 1];
            return k_fs_ok;
        }
    }

    // Fallback: scan allocated index nodes (clobbers m_node_buf).
    if (read_node_internal(0, m_io->arena()->split_source().data()) != k_fs_ok)
    {
        return k_fs_err_corrupt;
    }
    const std::uint32_t header_cap = map_record_capacity(m_header.node_size);
    const std::uint8_t* map = m_io->arena()->split_source().data() + k_bt_map_rec_offset;
    for (std::uint32_t n = 1; n < m_header.total_nodes; ++n)
    {
        bool used = false;
        if (n < header_cap)
        {
            used = map_bit_get(map, n);
        }
        else if (!get_node_map_bit(n, used))
        {
            break;
        }
        if (!used)
        {
            continue;
        }
        const std::int32_t rc = read_node(n);
        if (rc != k_fs_ok)
        {
            return rc;
        }
        node_desc d{};
        parse_desc(m_node_buf, d);
        if (d.kind != k_node_index)
        {
            continue;
        }
        for (std::uint16_t i = 0; i < d.num_records; ++i)
        {
            std::uint16_t data_len = 0;
            const std::uint8_t* data = record_data(i, data_len);
            if (data == nullptr || data_len < 4)
            {
                return k_fs_err_corrupt;
            }
            if (load_be32(data) == child)
            {
                parent_out = n;
                child_rec_index = i;
                return k_fs_ok;
            }
        }
    }
    return k_fs_err_not_found;
}

std::int32_t b_tree::update_parent_key(std::uint32_t child, const std::uint8_t* new_key,
                                       std::uint16_t new_key_len, key_compare cmp, void* ctx)
{
    if (new_key == nullptr || new_key_len == 0)
    {
        return k_fs_ok;
    }

    std::uint32_t cur_child = child;
    for (std::uint8_t hops = 0; hops < k_max_search_depth; ++hops)
    {
        if (cur_child == m_header.root)
        {
            break;
        }
        std::uint32_t parent = 0;
        std::uint16_t child_idx = 0;
        const std::int32_t fp = find_parent(cur_child, parent, child_idx);
        if (fp == k_fs_err_not_found)
        {
            break;
        }
        if (fp != k_fs_ok)
        {
            return fp;
        }

        const std::int32_t pr = read_node(parent);
        if (pr != k_fs_ok)
        {
            return pr;
        }

        node_desc pd{};
        parse_desc(m_node_buf, pd);
        if (pd.kind != k_node_index || child_idx >= pd.num_records)
        {
            return k_fs_err_corrupt;
        }

        const std::uint16_t old_off = record_offset(m_node_buf, child_idx);
        const std::uint16_t next_off =
            record_offset(m_node_buf, static_cast<std::uint16_t>(child_idx + 1));
        const std::uint16_t old_rec_size = static_cast<std::uint16_t>(next_off - old_off);
        const std::uint16_t new_rec_size = record_bytes(new_key_len, 4);

        std::uint8_t child_ptr[4];
        store_be32(child_ptr, cur_child);

        if (new_rec_size <= old_rec_size ||
            static_cast<std::uint32_t>(free_space(m_node_buf)) + old_rec_size >= new_rec_size)
        {
            const std::int32_t dr = delete_record(m_node_buf, child_idx);
            if (dr != k_fs_ok)
            {
                return dr;
            }
            const std::int32_t ir =
                insert_record(m_node_buf, child_idx, new_key, new_key_len, child_ptr, 4);
            if (ir != k_fs_ok)
            {
                return ir;
            }
            const std::int32_t wn = write_node(parent);
            if (wn != k_fs_ok)
            {
                return wn;
            }
        }
        else
        {
            // Parent index node is completely full and the replacement key is longer.
            // Try splitting via delete + insert_into_index if free nodes are available;
            // if the volume is completely full, keeping the smaller old separator key
            // remains search-valid (old_key < new_key).
            const std::uint32_t need = (parent == m_header.root) ? 2u : 1u;
            if (m_header.free_nodes < need && ensure_free_nodes(need) != k_fs_ok)
            {
                break;
            }
            const std::int32_t dr = delete_record(m_node_buf, child_idx);
            if (dr != k_fs_ok)
            {
                return dr;
            }
            const std::int32_t wn = write_node(parent);
            if (wn != k_fs_ok)
            {
                return wn;
            }
            const std::int32_t ii =
                insert_into_index(parent, new_key, new_key_len, cur_child, cmp, ctx);
            if (ii != k_fs_ok)
            {
                return ii;
            }
        }

        if (child_idx != 0)
        {
            break;
        }
        cur_child = parent;
    }

    return k_fs_ok;
}

std::int32_t b_tree::free_node(std::uint32_t node_num)
{
    if (node_num == 0 || node_num >= m_header.total_nodes || m_fork == nullptr)
    {
        return k_fs_err_invalid;
    }

    bool used = false;
    if (!get_node_map_bit(node_num, used))
    {
        return k_fs_err_corrupt;
    }
    if (!used)
    {
        return k_fs_err_invalid;
    }

    const std::int32_t sr = set_node_map_bit(node_num, false);
    if (sr != k_fs_ok)
    {
        return sr;
    }

    if (read_node_internal(0, m_io->arena()->split_source().data()) != k_fs_ok ||
        m_io->arena()->split_source()[8] != k_node_header)
    {
        return k_fs_err_corrupt;
    }
    ++m_header.free_nodes;
    store_be32(m_io->arena()->split_source().data() + k_bt_node_desc_size + 26,
               m_header.free_nodes);
    return write_node_internal(0, m_io->arena()->split_source().data());
}

std::int32_t b_tree::unlink_and_free_leaf(std::uint32_t leaf_num)
{
    const std::int32_t rc = read_node(leaf_num);
    if (rc != k_fs_ok)
    {
        return rc;
    }
    node_desc leaf{};
    parse_desc(m_node_buf, leaf);
    if (leaf.kind != k_node_leaf || leaf.num_records != 0)
    {
        return k_fs_err_invalid;
    }

    const std::uint32_t prev = leaf.b_link;
    const std::uint32_t next = leaf.f_link;

    if (prev != 0)
    {
        const std::int32_t rp = read_node(prev);
        if (rp != k_fs_ok)
        {
            return rp;
        }
        node_desc pd{};
        parse_desc(m_node_buf, pd);
        pd.f_link = next;
        write_desc(m_node_buf, pd);
        const std::int32_t wp = write_node(prev);
        if (wp != k_fs_ok)
        {
            return wp;
        }
    }
    if (next != 0)
    {
        const std::int32_t rn = read_node(next);
        if (rn != k_fs_ok)
        {
            return rn;
        }
        node_desc nd{};
        parse_desc(m_node_buf, nd);
        nd.b_link = prev;
        write_desc(m_node_buf, nd);
        const std::int32_t wn = write_node(next);
        if (wn != k_fs_ok)
        {
            return wn;
        }
    }

    if (m_header.first_leaf == leaf_num)
    {
        m_header.first_leaf = next;
    }
    if (m_header.last_leaf == leaf_num)
    {
        m_header.last_leaf = prev;
    }

    std::uint32_t parent = 0;
    std::uint16_t child_idx = 0;
    const std::int32_t fp = find_parent(leaf_num, parent, child_idx);
    if (fp != k_fs_ok)
    {
        return fp;
    }

    const std::int32_t ri = remove_child_from_index(parent, child_idx);
    if (ri != k_fs_ok)
    {
        return ri;
    }

    // An index node that just lost its last child cannot be left in the
    // tree: TN1150 B-trees never contain a childless non-root index node,
    // and a later search routing through it would hit num_records==0 and
    // fail with k_fs_err_corrupt. Walk upward, unlinking each level that
    // empties out from its own parent in turn, until we reach a level
    // that still has records or hit the root.
    std::uint32_t empty_node = parent;
    for (std::uint8_t hops = 0; hops < k_max_search_depth; ++hops)
    {
        const std::int32_t rr = read_node(empty_node);
        if (rr != k_fs_ok)
        {
            return rr;
        }
        node_desc level_desc{};
        parse_desc(m_node_buf, level_desc);
        if (level_desc.num_records != 0 || empty_node == m_header.root)
        {
            break;
        }

        std::uint32_t gp_parent = 0;
        std::uint16_t gp_child_idx = 0;
        const std::int32_t gfp = find_parent(empty_node, gp_parent, gp_child_idx);
        if (gfp != k_fs_ok)
        {
            return gfp;
        }
        const std::int32_t gri = remove_child_from_index(gp_parent, gp_child_idx);
        if (gri != k_fs_ok)
        {
            return gri;
        }
        const std::int32_t gfr = free_node(empty_node);
        if (gfr != k_fs_ok)
        {
            return gfr;
        }
        empty_node = gp_parent;
    }

    // If the root index now has a single leaf child, collapse to depth 1.
    // If it has none, the last surviving leaf under it was just reclaimed
    // too: the tree is legitimately empty, not corrupt.
    if (empty_node == m_header.root)
    {
        const std::int32_t rr = read_node(empty_node);
        if (rr != k_fs_ok)
        {
            return rr;
        }
        node_desc root_desc{};
        parse_desc(m_node_buf, root_desc);
        if (root_desc.num_records == 1)
        {
            std::uint16_t data_len = 0;
            const std::uint8_t* data = record_data(0, data_len);
            if (data == nullptr || data_len < 4)
            {
                return k_fs_err_corrupt;
            }
            const std::uint32_t sole = load_be32(data);
            const std::int32_t rl = read_node(sole);
            if (rl != k_fs_ok)
            {
                return rl;
            }
            node_desc sole_desc{};
            parse_desc(m_node_buf, sole_desc);
            if (sole_desc.kind == k_node_leaf)
            {
                const std::int32_t fr = free_node(empty_node);
                if (fr != k_fs_ok)
                {
                    return fr;
                }
                m_header.root = sole;
                m_header.depth = 1;
                m_header.first_leaf = sole;
                m_header.last_leaf = sole;
            }
        }
        else if (root_desc.num_records == 0)
        {
            const std::int32_t fr = free_node(empty_node);
            if (fr != k_fs_ok)
            {
                return fr;
            }
            m_header.root = 0;
            m_header.depth = 0;
            m_header.first_leaf = 0;
            m_header.last_leaf = 0;
        }
    }

    return free_node(leaf_num);
}

std::int32_t b_tree::remove_child_from_index(std::uint32_t parent, std::uint16_t child_rec_index)
{
    const std::int32_t rc = read_node(parent);
    if (rc != k_fs_ok)
    {
        return rc;
    }
    node_desc d{};
    parse_desc(m_node_buf, d);
    if (d.kind != k_node_index || child_rec_index >= d.num_records)
    {
        return k_fs_err_corrupt;
    }
    const std::int32_t dr = delete_record(m_node_buf, child_rec_index);
    if (dr != k_fs_ok)
    {
        return dr;
    }
    return write_node(parent);
}

std::int32_t b_tree::insert_record(std::uint8_t* buf, std::uint16_t index, const std::uint8_t* key,
                                   std::uint16_t key_len, const std::uint8_t* data,
                                   std::uint16_t data_len)
{
    node_desc d{};
    parse_desc(buf, d);
    if (index > d.num_records)
    {
        return k_fs_err_invalid;
    }

    const std::uint16_t rec_size = record_bytes(key_len, data_len);
    if (free_space(buf) < rec_size + 2)
    {
        return k_fs_err_no_space;
    }

    std::array<std::uint16_t, 256> offs{};
    if (static_cast<std::size_t>(d.num_records) + 1u >= offs.size())
    {
        return k_fs_err_no_space;
    }

    for (std::uint16_t i = 0; i <= d.num_records; ++i)
    {
        offs[i] = record_offset(buf, i);
    }

    const std::uint16_t start_off = (index == d.num_records) ? offs[d.num_records] : offs[index];
    const std::uint16_t old_end = offs[d.num_records];
    if (old_end > start_off)
    {
        std::memmove(buf + start_off + rec_size, buf + start_off, old_end - start_off);
    }

    std::memset(buf + start_off, 0, rec_size);
    store_be16(buf + start_off, key_len);
    std::memcpy(buf + start_off + 2, key, key_len);
    const std::uint16_t data_off = align_up2(static_cast<std::uint32_t>(start_off) + 2u + key_len);
    std::memcpy(buf + data_off, data, data_len);

    for (std::uint16_t i = 0; i < index; ++i)
    {
        set_record_offset(buf, i, offs[i]);
    }

    set_record_offset(buf, index, start_off);
    for (std::uint16_t i = index; i < d.num_records; ++i)
    {
        set_record_offset(buf, static_cast<std::uint16_t>(i + 1),
                          static_cast<std::uint16_t>(offs[i] + rec_size));
    }

    set_record_offset(buf, static_cast<std::uint16_t>(d.num_records + 1),
                      static_cast<std::uint16_t>(old_end + rec_size));
    d.num_records++;
    write_desc(buf, d);
    return k_fs_ok;
}

std::int32_t b_tree::delete_record(std::uint8_t* buf, std::uint16_t index)
{
    node_desc d{};
    parse_desc(buf, d);
    if (index >= d.num_records)
    {
        return k_fs_err_invalid;
    }

    const std::uint16_t del_off = record_offset(buf, index);
    const std::uint16_t next_rec_off = record_offset(buf, static_cast<std::uint16_t>(index + 1));
    const std::uint16_t del_len = static_cast<std::uint16_t>(next_rec_off - del_off);
    const std::uint16_t old_end = record_offset(buf, d.num_records);
    const std::uint16_t tail_len = static_cast<std::uint16_t>(old_end - next_rec_off);

    if (tail_len > 0)
    {
        std::memmove(buf + del_off, buf + next_rec_off, tail_len);
    }

    for (std::uint16_t i = index + 1; i <= d.num_records; ++i)
    {
        set_record_offset(buf, static_cast<std::uint16_t>(i - 1),
                          static_cast<std::uint16_t>(record_offset(buf, i) - del_len));
    }

    d.num_records--;
    write_desc(buf, d);
    return k_fs_ok;
}

std::uint16_t b_tree::free_space(const std::uint8_t* buf) const
{
    node_desc d{};
    parse_desc(buf, d);
    if (d.num_records >= k_max_records_per_node)
    {
        return 0;
    }
    const std::uint16_t table_start =
        static_cast<std::uint16_t>(m_header.node_size - 2 * (d.num_records + 1));
    const std::uint16_t last_rec_end = (d.num_records == 0)
                                           ? static_cast<std::uint16_t>(k_bt_node_desc_size)
                                           : record_offset(buf, d.num_records);
    if (table_start <= last_rec_end)
    {
        return 0;
    }
    return static_cast<std::uint16_t>(table_start - last_rec_end);
}

} // namespace atlas::hfsplus
