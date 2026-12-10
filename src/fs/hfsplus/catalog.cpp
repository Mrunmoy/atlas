// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/catalog.hpp"

#include "atlas/hfsplus/endian.hpp"
#include "atlas/hfsplus/mac_time.hpp"

#include <cstring>

namespace atlas::hfsplus
{

// ── lifetime ─────────────────────────────────────────────────
void catalog::bind(b_tree* tree, bool case_sensitive)
{
    m_tree = tree;
    m_case_sensitive = case_sensitive;
}

// ── lookup ───────────────────────────────────────────────────
std::int32_t catalog::lookup(std::uint32_t parent_cnid, const char* utf8_name,
                             catalog_lookup_result& out)
{
    if (utf8_name == nullptr)
    {
        return k_fs_err_invalid;
    }
    const std::uint16_t n = unicode_converter::utf8_to_hfs_plus_utf16(
        utf8_name, m_name_scratch.data(), static_cast<std::uint16_t>(m_name_scratch.size()));
    if (n == 0)
    {
        return k_fs_err_invalid;
    }
    return lookup_utf16(parent_cnid, m_name_scratch.data(), n, out);
}

std::int32_t catalog::lookup_utf16(std::uint32_t parent_cnid, const std::uint16_t* name_be,
                                   std::uint16_t name_len, catalog_lookup_result& out)
{
    if (m_tree == nullptr)
    {
        return k_fs_err_invalid;
    }

    std::uint16_t key_len = 0;
    const std::int32_t ek =
        encode_catalog_key(parent_cnid, name_be, name_len, m_key_scratch.data(),
                           static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
    if (ek != k_fs_ok)
    {
        return ek;
    }

    catalog_compare_ctx ctx{m_case_sensitive};
    std::uint32_t node_num = 0;
    std::uint16_t rec_idx = 0;
    bool found = false;
    const std::int32_t sr = m_tree->search(m_key_scratch.data(), key_len, catalog_key_compare, &ctx,
                                           node_num, rec_idx, found);
    if (sr != k_fs_ok)
    {
        return sr;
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
    const std::uint8_t* data = m_tree->record_data(rec_idx, data_len);
    // A corrupted node could give a matched record a data_len of 0 or 1;
    // load_be16 unconditionally reads 2 bytes and must not do so past
    // the record's own declared extent (which, at node_size-1, is also
    // the end of the underlying node buffer itself).
    if (data == nullptr || data_len < 2 || data_len > sizeof(out.record_buf))
    {
        return k_fs_err_corrupt;
    }
    std::memcpy(out.record_buf, data, data_len);
    out.record_len = data_len;
    out.record_type = static_cast<std::int16_t>(load_be16(data));

    if (out.record_type == k_catalog_folder_record)
    {
        catalog_folder_record fr{};
        const std::int32_t dr = decode_folder_record(data, data_len, fr);
        if (dr != k_fs_ok)
        {
            return dr;
        }

        out.cnid = fr.folder_id;
    }
    else if (out.record_type == k_catalog_file_record)
    {
        catalog_file_record fr{};
        const std::int32_t dr = decode_file_record(data, data_len, fr);
        if (dr != k_fs_ok)
        {
            return dr;
        }

        out.cnid = fr.file_id;
    }
    else if (is_thread_record(out.record_type))
    {
        catalog_thread_record tr{};
        const std::int32_t dr = decode_thread_record(data, data_len, tr);
        if (dr != k_fs_ok)
        {
            return dr;
        }

        out.cnid = parent_cnid;
    }
    else
    {
        return k_fs_err_corrupt;
    }
    return k_fs_ok;
}

std::int32_t catalog::lookup_thread(std::uint32_t cnid, catalog_thread_record& out)
{
    catalog_lookup_result lr{};
    const std::int32_t lk = lookup_utf16(cnid, nullptr, 0, lr);
    if (lk != k_fs_ok)
    {
        return lk;
    }

    if (!is_thread_record(lr.record_type))
    {
        return k_fs_err_corrupt;
    }
    return decode_thread_record(lr.record_buf, lr.record_len, out);
}

std::int32_t catalog::stat_path(const char* utf8_path, file_stat& out, std::uint32_t& out_cnid)
{
    const std::int32_t rc = resolve_path(utf8_path, out_cnid);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    if (utf8_path[0] == '/' && utf8_path[1] == '\0')
    {
        out.size = 0;
        out.attributes = k_attr_directory;
        out.mode = static_cast<std::uint16_t>(k_s_if_dir | 0755);
        out.uid = 0;
        out.gid = 0;
        return k_fs_ok;
    }

    const char* last_slash = utf8_path;
    for (const char* c = utf8_path; *c != '\0'; ++c)
    {
        if (*c == '/')
        {
            last_slash = c;
        }
    }
    const char* name = (last_slash == utf8_path) ? last_slash + 1 : last_slash + 1;
    std::uint32_t parent = k_cn_root_folder;
    if (last_slash != utf8_path)
    {
        char parent_path[k_max_path_len]{};
        const std::uint32_t plen = static_cast<std::uint32_t>(last_slash - utf8_path);
        if (plen >= k_max_path_len)
        {
            return k_fs_err_invalid;
        }
        std::memcpy(parent_path, utf8_path, plen);
        parent_path[plen] = '\0';
        const std::int32_t pr = resolve_path(parent_path, parent);
        if (pr != k_fs_ok)
        {
            return pr;
        }
    }

    catalog_lookup_result lr{};
    const std::int32_t lk = lookup(parent, name, lr);
    if (lk != k_fs_ok)
    {
        return lk;
    }

    if (lr.record_type == k_catalog_folder_record)
    {
        catalog_folder_record fr{};
        const std::int32_t dr = decode_folder_record(lr.record_buf, lr.record_len, fr);
        if (dr != k_fs_ok)
        {
            return dr;
        }
        out.size = 0;
        out.attributes = k_attr_directory;
        out.mode = fr.permissions.file_mode;
        out.uid = fr.permissions.owner_id;
        out.gid = fr.permissions.group_id;
    }
    else if (lr.record_type == k_catalog_file_record)
    {
        catalog_file_record fr{};
        const std::int32_t dr = decode_file_record(lr.record_buf, lr.record_len, fr);
        if (dr != k_fs_ok)
        {
            return dr;
        }
        out.size = static_cast<std::uint32_t>(fr.data_fork.logical_size);
        out.attributes = k_attr_archive;
        out.mode = fr.permissions.file_mode;
        out.uid = fr.permissions.owner_id;
        out.gid = fr.permissions.group_id;
    }
    else
    {
        return k_fs_err_not_found;
    }
    return k_fs_ok;
}

std::int32_t catalog::resolve_path(const char* utf8_path, std::uint32_t& out_cnid)
{
    return walk_path(utf8_path, out_cnid, false);
}

std::int32_t catalog::resolve_dir_path(const char* utf8_path, std::uint32_t& out_cnid)
{
    return walk_path(utf8_path, out_cnid, true);
}

// ── directories ──────────────────────────────────────────────
std::int32_t catalog::open_dir(std::uint32_t parent_cnid, catalog_dir_cursor& cur)
{
    cur = {};
    cur.parent_cnid = parent_cnid;
    if (m_tree == nullptr)
    {
        return k_fs_err_invalid;
    }

    std::uint16_t key_len = 0;
    const std::int32_t ek =
        encode_catalog_key(parent_cnid, nullptr, 0, m_key_scratch.data(),
                           static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
    if (ek != k_fs_ok)
    {
        return ek;
    }

    catalog_compare_ctx cmp_ctx{};
    cmp_ctx.case_sensitive = m_case_sensitive;
    std::uint32_t node_num = 0;
    std::uint16_t rec_index = 0;
    bool found = false;
    const std::int32_t sr = m_tree->search(m_key_scratch.data(), key_len, catalog_key_compare,
                                           &cmp_ctx, node_num, rec_index, found);
    if (sr != k_fs_ok)
    {
        return sr;
    }

    if (node_num == 0)
    {
        cur.eof = true;
        cur.active = true;
        return k_fs_ok;
    }

    cur.node_num = node_num;
    cur.record_index = rec_index;
    cur.active = true;
    cur.eof = false;
    return k_fs_ok;
}

std::int32_t catalog::read_dir(catalog_dir_cursor& cur, dir_ent& out)
{
    if (!cur.active || m_tree == nullptr)
    {
        return k_fs_err_invalid;
    }
    if (cur.eof)
    {
        return k_fs_err_not_found;
    }

    out = {};
    // Bounds the leaf-chain walk against a corrupted/crafted f_link cycle
    // (BTree::next_record has no cycle detection of its own); a real
    // catalog can never legitimately have more leaf hops than nodes.
    constexpr std::uint32_t k_max_dir_walk = 65536;
    std::uint32_t walked = 0;
    for (;;)
    {
        if (++walked > k_max_dir_walk)
        {
            cur.eof = true;
            return k_fs_err_corrupt;
        }
        const std::int32_t rn = m_tree->read_node(cur.node_num);
        if (rn != k_fs_ok)
        {
            return rn;
        }

        std::uint16_t key_len = 0;
        const std::uint8_t* key = m_tree->record_key(cur.record_index, key_len);
        if (key == nullptr || key_len < 6)
        {
            return k_fs_err_corrupt;
        }

        const std::uint32_t parent = load_be32(key);
        if (parent != cur.parent_cnid)
        {
            cur.eof = true;
            return k_fs_err_not_found;
        }

        const std::uint16_t name_units = load_be16(key + 4);
        std::uint16_t data_len = 0;
        const std::uint8_t* data = m_tree->record_data(cur.record_index, data_len);
        if (data == nullptr || data_len < 2)
        {
            return k_fs_err_corrupt;
        }
        const std::int16_t rec_type = static_cast<std::int16_t>(load_be16(data));

        auto advance_cursor = [&]() -> std::int32_t
        {
            const std::int32_t nx = m_tree->next_record(cur.node_num, cur.record_index);
            if (nx == k_fs_err_not_found)
            {
                cur.eof = true;
                return k_fs_ok;
            }
            return nx;
        };

        if (name_units == 0 || is_thread_record(rec_type))
        {
            const std::int32_t adv = advance_cursor();
            if (adv != k_fs_ok)
            {
                return adv;
            }
            if (cur.eof)
            {
                return k_fs_err_not_found;
            }
            continue;
        }

        if (key_len < static_cast<std::uint16_t>(6 + name_units * 2))
        {
            return k_fs_err_corrupt;
        }

        std::array<std::uint16_t, k_max_utf16_name> name_be{};
        if (name_units > k_max_utf16_name)
        {
            return k_fs_err_corrupt;
        }
        for (std::uint16_t i = 0; i < name_units; ++i)
        {
            name_be[i] = load_be16(key + 6 + i * 2);
        }
        const std::int32_t u8 = unicode_converter::utf16_be_to_utf8(
            name_be.data(), name_units, out.name, k_max_dir_ent_name_len);
        if (u8 < 0)
        {
            return u8;
        }
        if (u8 == 0 || out.name[0] == '\0')
        {
            // Unconvertible / empty display name — skip (still advance).
            const std::int32_t adv = advance_cursor();
            if (adv != k_fs_ok)
            {
                return adv;
            }
            if (cur.eof)
            {
                return k_fs_err_not_found;
            }
            continue;
        }

        if (rec_type == k_catalog_folder_record)
        {
            catalog_folder_record fr{};
            const std::int32_t dr = decode_folder_record(data, data_len, fr);
            if (dr != k_fs_ok)
            {
                return dr;
            }
            out.attributes = k_attr_directory;
            out.size = 0;
            out.cnid = fr.folder_id;
            const std::int32_t adv = advance_cursor();
            if (adv != k_fs_ok)
            {
                return adv;
            }
            return k_fs_ok;
        }

        if (rec_type == k_catalog_file_record)
        {
            catalog_file_record fr{};
            const std::int32_t dr = decode_file_record(data, data_len, fr);
            if (dr != k_fs_ok)
            {
                return dr;
            }
            out.attributes = k_attr_archive;
            out.size = static_cast<std::uint32_t>(fr.data_fork.logical_size > 0xFFFFFFFFull
                                                      ? 0xFFFFFFFFu
                                                      : fr.data_fork.logical_size);
            out.cnid = fr.file_id;
            const std::int32_t adv = advance_cursor();
            if (adv != k_fs_ok)
            {
                return adv;
            }
            return k_fs_ok;
        }

        // Unknown record type under this parent — skip.
        const std::int32_t adv = advance_cursor();
        if (adv != k_fs_ok)
        {
            return adv;
        }
        if (cur.eof)
        {
            return k_fs_err_not_found;
        }
    }
}

void catalog::close_dir(catalog_dir_cursor& cur)
{
    cur = {};
}

std::int32_t catalog::count_children(std::uint32_t parent_cnid, std::uint32_t& out_count)
{
    out_count = 0;
    catalog_dir_cursor cur{};
    const std::int32_t od = open_dir(parent_cnid, cur);
    if (od != k_fs_ok)
    {
        return od;
    }
    if (cur.eof)
    {
        close_dir(cur);
        return k_fs_ok;
    }

    // Bounds the leaf-chain walk against a corrupted/crafted f_link cycle
    // (BTree::next_record has no cycle detection of its own); a real
    // catalog can never legitimately have more leaf hops than nodes.
    constexpr std::uint32_t k_max_dir_walk = 65536;
    std::uint32_t walked = 0;
    for (;;)
    {
        if (++walked > k_max_dir_walk)
        {
            close_dir(cur);
            return k_fs_err_corrupt;
        }
        const std::int32_t rn = m_tree->read_node(cur.node_num);
        if (rn != k_fs_ok)
        {
            close_dir(cur);
            return rn;
        }

        std::uint16_t key_len = 0;
        const std::uint8_t* key = m_tree->record_key(cur.record_index, key_len);
        if (key == nullptr || key_len < 6)
        {
            close_dir(cur);
            return k_fs_err_corrupt;
        }

        const std::uint32_t parent = load_be32(key);
        if (parent != cur.parent_cnid)
        {
            break;
        }

        std::uint16_t data_len = 0;
        const std::uint8_t* data = m_tree->record_data(cur.record_index, data_len);
        if (data == nullptr || data_len < 2)
        {
            close_dir(cur);
            return k_fs_err_corrupt;
        }
        const std::int16_t rec_type = static_cast<std::int16_t>(load_be16(data));
        if (!is_thread_record(rec_type) &&
            (rec_type == k_catalog_folder_record || rec_type == k_catalog_file_record))
        {
            ++out_count;
        }

        const std::int32_t nx = m_tree->next_record(cur.node_num, cur.record_index);
        if (nx == k_fs_err_not_found)
        {
            break;
        }
        if (nx != k_fs_ok)
        {
            close_dir(cur);
            return nx;
        }
    }

    close_dir(cur);
    return k_fs_ok;
}

// ── records ──────────────────────────────────────────────────
std::int32_t catalog::create_file(std::uint32_t parent_cnid, const char* utf8_name,
                                  std::uint32_t file_id, const fork_data& data_fork)
{
    const std::uint16_t n = unicode_converter::utf8_to_hfs_plus_utf16(
        utf8_name, m_name_scratch.data(), static_cast<std::uint16_t>(m_name_scratch.size()));
    if (n == 0)
    {
        return k_fs_err_invalid;
    }

    catalog_lookup_result existing{};
    if (lookup_utf16(parent_cnid, m_name_scratch.data(), n, existing) == k_fs_ok)
    {
        return k_fs_err_exists;
    }

    catalog_file_record fr{};
    fr.file_id = file_id;
    fr.create_date = mac_time::now();
    fr.content_mod_date = fr.create_date;
    fr.attribute_mod_date = fr.create_date;
    fr.access_date = fr.create_date;
    fr.text_encoding = k_text_encoding_mac_unicode;
    fr.permissions = default_file_bsd_info();
    fr.data_fork = data_fork;

    std::array<std::uint8_t, k_catalog_file_record_size> rec{};
    std::uint16_t rec_len = 0;
    const std::int32_t er =
        encode_file_record(fr, rec.data(), static_cast<std::uint16_t>(rec.size()), rec_len);
    if (er != k_fs_ok)
    {
        return er;
    }

    return insert_entry(parent_cnid, m_name_scratch.data(), n, rec.data(), rec_len, file_id,
                        k_catalog_file_thread_record);
}

std::int32_t catalog::create_file_record(std::uint32_t parent_cnid, const char* utf8_name,
                                         const catalog_file_record& rec)
{
    const std::uint16_t n = unicode_converter::utf8_to_hfs_plus_utf16(
        utf8_name, m_name_scratch.data(), static_cast<std::uint16_t>(m_name_scratch.size()));
    if (n == 0)
    {
        return k_fs_err_invalid;
    }
    return create_file_record_utf16(parent_cnid, m_name_scratch.data(), n, rec);
}

std::int32_t catalog::create_file_record_utf16(std::uint32_t parent_cnid,
                                               const std::uint16_t* name_be, std::uint16_t name_len,
                                               const catalog_file_record& rec)
{
    if (name_be == nullptr || name_len == 0)
    {
        return k_fs_err_invalid;
    }

    catalog_lookup_result existing{};
    if (lookup_utf16(parent_cnid, name_be, name_len, existing) == k_fs_ok)
    {
        return k_fs_err_exists;
    }

    std::array<std::uint8_t, k_catalog_file_record_size> encoded{};
    std::uint16_t rec_len = 0;
    const std::int32_t er = encode_file_record(rec, encoded.data(),
                                               static_cast<std::uint16_t>(encoded.size()), rec_len);
    if (er != k_fs_ok)
    {
        return er;
    }

    return insert_entry(parent_cnid, name_be, name_len, encoded.data(), rec_len, rec.file_id,
                        k_catalog_file_thread_record);
}

std::int32_t catalog::create_folder_record_utf16(std::uint32_t parent_cnid,
                                                 const std::uint16_t* name_be,
                                                 std::uint16_t name_len,
                                                 const catalog_folder_record& rec)
{
    if (name_be == nullptr || name_len == 0)
    {
        return k_fs_err_invalid;
    }

    catalog_lookup_result existing{};
    if (lookup_utf16(parent_cnid, name_be, name_len, existing) == k_fs_ok)
    {
        return k_fs_err_exists;
    }

    std::array<std::uint8_t, k_catalog_folder_record_size> encoded{};
    std::uint16_t rec_len = 0;
    const std::int32_t er = encode_folder_record(
        rec, encoded.data(), static_cast<std::uint16_t>(encoded.size()), rec_len);
    if (er != k_fs_ok)
    {
        return er;
    }

    return insert_entry(parent_cnid, name_be, name_len, encoded.data(), rec_len, rec.folder_id,
                        k_catalog_folder_thread_record);
}

std::int32_t catalog::update_file_record(std::uint32_t parent_cnid, const char* utf8_name,
                                         const catalog_file_record& rec)
{
    const std::uint16_t n = unicode_converter::utf8_to_hfs_plus_utf16(
        utf8_name, m_name_scratch.data(), static_cast<std::uint16_t>(m_name_scratch.size()));
    if (n == 0)
    {
        return k_fs_err_invalid;
    }
    return update_file_record_utf16(parent_cnid, m_name_scratch.data(), n, rec);
}

std::int32_t catalog::update_file_record_utf16(std::uint32_t parent_cnid,
                                               const std::uint16_t* name_be, std::uint16_t name_len,
                                               const catalog_file_record& rec)
{
    if (name_be == nullptr || name_len == 0)
    {
        return k_fs_err_invalid;
    }

    catalog_lookup_result lr{};
    const std::int32_t lk = lookup_utf16(parent_cnid, name_be, name_len, lr);
    if (lk != k_fs_ok)
    {
        return lk;
    }
    if (lr.record_type != k_catalog_file_record)
    {
        return k_fs_err_is_dir;
    }

    std::uint16_t key_len = 0;
    const std::int32_t ek =
        encode_catalog_key(parent_cnid, name_be, name_len, m_key_scratch.data(),
                           static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
    if (ek != k_fs_ok)
    {
        return ek;
    }

    catalog_compare_ctx ctx{m_case_sensitive};
    std::uint16_t rec_len = 0;
    const std::int32_t er = encode_file_record(
        rec, m_rec_scratch.data(), static_cast<std::uint16_t>(m_rec_scratch.size()), rec_len);
    if (er != k_fs_ok)
    {
        return er;
    }

    return m_tree->replace_record_data(m_key_scratch.data(), key_len, m_rec_scratch.data(), rec_len,
                                       catalog_key_compare, &ctx);
}

std::int32_t catalog::update_folder_record(std::uint32_t parent_cnid, const char* utf8_name,
                                           const catalog_folder_record& rec)
{
    const std::uint16_t n = unicode_converter::utf8_to_hfs_plus_utf16(
        utf8_name, m_name_scratch.data(), static_cast<std::uint16_t>(m_name_scratch.size()));
    if (n == 0)
    {
        return k_fs_err_invalid;
    }

    catalog_lookup_result lr{};
    const std::int32_t lk = lookup_utf16(parent_cnid, m_name_scratch.data(), n, lr);
    if (lk != k_fs_ok)
    {
        return lk;
    }
    if (lr.record_type != k_catalog_folder_record)
    {
        return k_fs_err_invalid;
    }

    std::uint16_t key_len = 0;
    const std::int32_t ek =
        encode_catalog_key(parent_cnid, m_name_scratch.data(), n, m_key_scratch.data(),
                           static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
    if (ek != k_fs_ok)
    {
        return ek;
    }

    catalog_compare_ctx ctx{m_case_sensitive};
    std::uint16_t rec_len = 0;
    const std::int32_t er = encode_folder_record(
        rec, m_rec_scratch.data(), static_cast<std::uint16_t>(m_rec_scratch.size()), rec_len);
    if (er != k_fs_ok)
    {
        return er;
    }

    return m_tree->replace_record_data(m_key_scratch.data(), key_len, m_rec_scratch.data(), rec_len,
                                       catalog_key_compare, &ctx);
}

std::int32_t catalog::update_file_fork(std::uint32_t parent_cnid, const char* utf8_name,
                                       const fork_data& data_fork)
{
    return update_file_forks(parent_cnid, utf8_name, data_fork, nullptr);
}

std::int32_t catalog::update_file_forks(std::uint32_t parent_cnid, const char* utf8_name,
                                        const fork_data& data_fork, const fork_data* resource_fork)
{
    catalog_lookup_result lr{};
    const std::int32_t lk = lookup(parent_cnid, utf8_name, lr);
    if (lk != k_fs_ok)
    {
        return lk;
    }

    if (lr.record_type != k_catalog_file_record)
    {
        return k_fs_err_is_dir;
    }

    catalog_file_record fr{};
    const std::int32_t dr = decode_file_record(lr.record_buf, lr.record_len, fr);
    if (dr != k_fs_ok)
    {
        return dr;
    }

    fr.data_fork = data_fork;
    if (resource_fork != nullptr)
    {
        fr.resource_fork = *resource_fork;
    }
    fr.content_mod_date = mac_time::now();

    const std::uint16_t n = unicode_converter::utf8_to_hfs_plus_utf16(
        utf8_name, m_name_scratch.data(), static_cast<std::uint16_t>(m_name_scratch.size()));
    if (n == 0)
    {
        return k_fs_err_invalid;
    }

    std::uint16_t key_len = 0;
    const std::int32_t ek =
        encode_catalog_key(parent_cnid, m_name_scratch.data(), n, m_key_scratch.data(),
                           static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
    if (ek != k_fs_ok)
    {
        return ek;
    }

    catalog_compare_ctx ctx{m_case_sensitive};
    std::uint16_t rec_len = 0;
    const std::int32_t er = encode_file_record(
        fr, m_rec_scratch.data(), static_cast<std::uint16_t>(m_rec_scratch.size()), rec_len);
    if (er != k_fs_ok)
    {
        return er;
    }

    return m_tree->replace_record_data(m_key_scratch.data(), key_len, m_rec_scratch.data(), rec_len,
                                       catalog_key_compare, &ctx);
}

std::int32_t catalog::mkdir(std::uint32_t parent_cnid, const char* utf8_name,
                            std::uint32_t folder_id)
{
    const std::uint16_t n = unicode_converter::utf8_to_hfs_plus_utf16(
        utf8_name, m_name_scratch.data(), static_cast<std::uint16_t>(m_name_scratch.size()));
    if (n == 0)
    {
        return k_fs_err_invalid;
    }

    catalog_lookup_result existing{};
    if (lookup_utf16(parent_cnid, m_name_scratch.data(), n, existing) == k_fs_ok)
    {
        return k_fs_err_exists;
    }

    catalog_folder_record fr{};
    fr.folder_id = folder_id;
    fr.valence = 0;
    fr.create_date = mac_time::now();
    fr.content_mod_date = fr.create_date;
    fr.attribute_mod_date = fr.create_date;
    fr.access_date = fr.create_date;
    fr.text_encoding = k_text_encoding_mac_unicode;
    fr.permissions = default_dir_bsd_info();

    std::array<std::uint8_t, k_catalog_folder_record_size> rec{};
    std::uint16_t rec_len = 0;
    const std::int32_t er =
        encode_folder_record(fr, rec.data(), static_cast<std::uint16_t>(rec.size()), rec_len);
    if (er != k_fs_ok)
    {
        return er;
    }

    return insert_entry(parent_cnid, m_name_scratch.data(), n, rec.data(), rec_len, folder_id,
                        k_catalog_folder_thread_record);
}

std::int32_t catalog::remove(std::uint32_t parent_cnid, const char* utf8_name,
                             catalog_lookup_result* out)
{
    const std::uint16_t n = unicode_converter::utf8_to_hfs_plus_utf16(
        utf8_name, m_name_scratch.data(), static_cast<std::uint16_t>(m_name_scratch.size()));
    if (n == 0)
    {
        return k_fs_err_invalid;
    }

    catalog_lookup_result lr{};
    const std::int32_t lk = lookup_utf16(parent_cnid, m_name_scratch.data(), n, lr);
    if (lk != k_fs_ok)
    {
        return lk;
    }

    if (lr.record_type == k_catalog_folder_record)
    {
        catalog_folder_record fr{};
        const std::int32_t dr = decode_folder_record(lr.record_buf, lr.record_len, fr);
        if (dr != k_fs_ok)
        {
            return dr;
        }
        if (fr.valence != 0)
        {
            return k_fs_err_not_empty;
        }
    }

    if (out != nullptr)
    {
        *out = lr;
    }

    const std::uint32_t cnid = lr.cnid;
    catalog_compare_ctx ctx{m_case_sensitive};

    std::uint16_t key_len = 0;

    // Remove the thread record first: if this fails, the primary
    // record is untouched and the catalog is unchanged. Removing
    // them in the opposite order (as before) could delete the
    // primary record, then fail to remove its thread record,
    // leaving a dangling thread pointing at a now-nonexistent
    // entry with the parent's valence never decremented.
    if (lr.record_type == k_catalog_folder_record || lr.record_type == k_catalog_file_record)
    {
        // A zero-length name can never fail encode_catalog_key's only
        // rejection (name_len > k_max_utf16_name).
        const std::int32_t thread_key =
            encode_catalog_key(cnid, nullptr, 0, m_key_scratch.data(),
                               static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
        if (thread_key != k_fs_ok)
        {
            return thread_key;
        }
        const std::int32_t tr =
            m_tree->remove(m_key_scratch.data(), key_len, catalog_key_compare, &ctx);
        if (tr != k_fs_ok)
        {
            return tr;
        }
    }

    // n is bounded by m_nameScratch's capacity (k_max_utf16_name) via
    // utf8_to_hfs_plus_utf16 above, and already succeeded through this
    // same bound in lookup_utf16 -- cannot newly fail here.
    const std::int32_t primary_key =
        encode_catalog_key(parent_cnid, m_name_scratch.data(), n, m_key_scratch.data(),
                           static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
    if (primary_key != k_fs_ok)
    {
        return primary_key;
    }
    const std::int32_t rr =
        m_tree->remove(m_key_scratch.data(), key_len, catalog_key_compare, &ctx);
    if (rr != k_fs_ok)
    {
        // Thread is already gone. Re-insert it so the surviving primary
        // remains reachable via lookup_thread()/fsck; otherwise a failed
        // primary delete leaves a nameless CNID with no recovery path
        // short of remount+journal abort (which direct Catalog callers
        // may not have).
        if (lr.record_type == k_catalog_folder_record || lr.record_type == k_catalog_file_record)
        {
            catalog_thread_record tr{};
            tr.record_type = (lr.record_type == k_catalog_folder_record)
                                 ? k_catalog_folder_thread_record
                                 : k_catalog_file_thread_record;
            tr.parent_id = parent_cnid;
            tr.name_len = n;
            for (std::uint16_t i = 0; i < n; ++i)
            {
                tr.name_be[i] = m_name_scratch[i];
            }
            std::uint16_t t_len = 0;
            if (encode_thread_record(tr, m_rec_scratch.data(),
                                     static_cast<std::uint16_t>(m_rec_scratch.size()),
                                     t_len) == k_fs_ok)
            {
                std::uint16_t thread_key_len = 0;
                if (encode_catalog_key(cnid, nullptr, 0, m_key_scratch.data(),
                                       static_cast<std::uint16_t>(m_key_scratch.size()),
                                       thread_key_len) == k_fs_ok)
                {
                    if (m_tree->insert(m_key_scratch.data(), thread_key_len, m_rec_scratch.data(),
                                       t_len, catalog_key_compare, &ctx) != k_fs_ok)
                    {
                        // The thread record was not restored. The remove error is returned.
                    }
                }
            }
        }
        return rr;
    }

    return adjust_valence(parent_cnid, -1);
}

std::int32_t catalog::rename(std::uint32_t parent_cnid, const char* utf8_name,
                             std::uint32_t new_parent_cnid, const char* new_utf8_name)
{
    catalog_lookup_result lr{};
    const std::int32_t lk = lookup(parent_cnid, utf8_name, lr);
    if (lk != k_fs_ok)
    {
        return lk;
    }

    if (lr.record_type != k_catalog_file_record && lr.record_type != k_catalog_folder_record)
    {
        return k_fs_err_invalid;
    }

    // Re-key the record verbatim so dates, Finder info, permissions and both
    // forks survive the move.
    std::array<std::uint8_t, k_catalog_record_max> rec{};
    const std::uint16_t rec_len = lr.record_len;
    if (rec_len > rec.size())
    {
        return k_fs_err_corrupt;
    }
    std::memcpy(rec.data(), lr.record_buf, rec_len);
    const std::uint32_t cnid = lr.cnid;
    const std::int16_t thread_type = (lr.record_type == k_catalog_file_record)
                                         ? k_catalog_file_thread_record
                                         : k_catalog_folder_thread_record;

    const std::uint16_t n = unicode_converter::utf8_to_hfs_plus_utf16(
        new_utf8_name, m_name_scratch.data(), static_cast<std::uint16_t>(m_name_scratch.size()));
    if (n == 0)
    {
        return k_fs_err_invalid;
    }

    std::array<std::uint16_t, k_max_utf16_name> new_name{};
    for (std::uint16_t i = 0; i < n; ++i)
    {
        new_name[i] = m_name_scratch[i];
    }

    // Preflight destination so a conflict never deletes the source first.
    // On a case-insensitive volume, renaming an entry to a different case
    // of its own name (e.g. "a.txt" -> "A.txt") makes this lookup find the
    // source itself (same cnid) rather than a genuine collision -- that
    // must not be rejected as k_fs_err_exists.
    catalog_lookup_result dest{};
    const std::int32_t dest_lk = lookup(new_parent_cnid, new_utf8_name, dest);
    if (dest_lk == k_fs_ok && dest.cnid != cnid)
    {
        return k_fs_err_exists;
    }
    if (dest_lk != k_fs_ok && dest_lk != k_fs_err_not_found)
    {
        return dest_lk;
    }

    const std::uint16_t old_n = unicode_converter::utf8_to_hfs_plus_utf16(
        utf8_name, m_name_scratch.data(), static_cast<std::uint16_t>(m_name_scratch.size()));
    if (old_n == 0)
    {
        return k_fs_err_invalid;
    }
    std::array<std::uint16_t, k_max_utf16_name> old_name{};
    for (std::uint16_t i = 0; i < old_n; ++i)
    {
        old_name[i] = m_name_scratch[i];
    }

    const std::int32_t rm = remove(parent_cnid, utf8_name);
    if (rm != k_fs_ok)
    {
        return rm;
    }

    const std::int32_t ins =
        insert_entry(new_parent_cnid, new_name.data(), n, rec.data(), rec_len, cnid, thread_type);
    if (ins != k_fs_ok)
    {
        // Best-effort rollback: restore the source entry under its old key.
        const std::int32_t rb = insert_entry(parent_cnid, old_name.data(), old_n, rec.data(),
                                             rec_len, cnid, thread_type);
        if (rb != k_fs_ok)
        {
            // The rollback itself failed too (e.g. the volume is still
            // full): the entry is now gone from both the old and new
            // location, not merely "not moved". Report that distinctly
            // rather than `ins`, which would misleadingly suggest the
            // source is still intact under its old name.
            return k_fs_err_corrupt;
        }
        return ins;
    }
    return k_fs_ok;
}

std::int32_t catalog::encode_catalog_key(std::uint32_t parent_cnid, const std::uint16_t* name_be,
                                         std::uint16_t name_len, std::uint8_t* out,
                                         std::uint16_t out_max, std::uint16_t& out_len)
{
    // name_len is caller-supplied and, on some paths, ultimately traces back
    // to an on-disk value; reject it before the size math below, which
    // otherwise truncates (4 + 2 + name_len*2) to uint16_t and can wrap to a
    // tiny "need" that then lets the write loop run far past out_max.
    if (name_len > k_max_utf16_name)
    {
        return k_fs_err_invalid;
    }
    const std::uint16_t need = static_cast<std::uint16_t>(4 + 2 + name_len * 2);
    if (out == nullptr || out_max < need)
    {
        return k_fs_err_invalid;
    }
    if (name_len > 0 && name_be == nullptr)
    {
        return k_fs_err_invalid;
    }
    store_be32(out, parent_cnid);
    store_be16(out + 4, name_len);
    for (std::uint16_t i = 0; i < name_len; ++i)
    {
        store_be16(out + 6 + i * 2, name_be[i]);
    }
    out_len = need;
    return k_fs_ok;
}

std::int32_t catalog::decode_folder_record(const std::uint8_t* data, std::uint16_t data_len,
                                           catalog_folder_record& out)
{
    if (data == nullptr || data_len < k_catalog_folder_record_size)
    {
        return k_fs_err_corrupt;
    }
    out.record_type = static_cast<std::int16_t>(load_be16(data + 0));
    out.flags = load_be16(data + 2);
    out.valence = load_be32(data + 4);
    out.folder_id = load_be32(data + 8);
    out.create_date = load_be32(data + 12);
    out.content_mod_date = load_be32(data + 16);
    out.attribute_mod_date = load_be32(data + 20);
    out.access_date = load_be32(data + 24);
    out.backup_date = load_be32(data + 28);
    read_bsd_info(data + 32, out.permissions);
    std::memcpy(out.user_info.data(), data + 48, k_finder_info_size);
    std::memcpy(out.ext_finder_info.data(), data + 64, k_finder_info_size);
    out.text_encoding = load_be32(data + 80);
    out.reserved = load_be32(data + 84);
    return k_fs_ok;
}

std::int32_t catalog::encode_folder_record(const catalog_folder_record& rec, std::uint8_t* out,
                                           std::uint16_t out_max, std::uint16_t& out_len)
{
    if (out == nullptr || out_max < k_catalog_folder_record_size)
    {
        return k_fs_err_invalid;
    }
    std::memset(out, 0, k_catalog_folder_record_size);
    store_be16(out + 0, static_cast<std::uint16_t>(rec.record_type));
    store_be16(out + 2, rec.flags);
    store_be32(out + 4, rec.valence);
    store_be32(out + 8, rec.folder_id);
    store_be32(out + 12, rec.create_date);
    store_be32(out + 16, rec.content_mod_date);
    store_be32(out + 20, rec.attribute_mod_date);
    store_be32(out + 24, rec.access_date);
    store_be32(out + 28, rec.backup_date);
    write_bsd_info(out + 32, rec.permissions);
    std::memcpy(out + 48, rec.user_info.data(), k_finder_info_size);
    std::memcpy(out + 64, rec.ext_finder_info.data(), k_finder_info_size);
    store_be32(out + 80, rec.text_encoding);
    store_be32(out + 84, rec.reserved);
    out_len = k_catalog_folder_record_size;
    return k_fs_ok;
}

std::int32_t catalog::decode_file_record(const std::uint8_t* data, std::uint16_t data_len,
                                         catalog_file_record& out)
{
    if (data == nullptr || data_len < k_catalog_file_record_size)
    {
        return k_fs_err_corrupt;
    }
    out.record_type = static_cast<std::int16_t>(load_be16(data + 0));
    out.flags = load_be16(data + 2);
    out.reserved1 = load_be32(data + 4);
    out.file_id = load_be32(data + 8);
    out.create_date = load_be32(data + 12);
    out.content_mod_date = load_be32(data + 16);
    out.attribute_mod_date = load_be32(data + 20);
    out.access_date = load_be32(data + 24);
    out.backup_date = load_be32(data + 28);
    read_bsd_info(data + 32, out.permissions);
    std::memcpy(out.user_info.data(), data + 48, k_finder_info_size);
    std::memcpy(out.ext_finder_info.data(), data + 64, k_finder_info_size);
    out.text_encoding = load_be32(data + 80);
    out.reserved2 = load_be32(data + 84);
    read_fork_data(data + 88, out.data_fork);
    read_fork_data(data + 168, out.resource_fork);
    return k_fs_ok;
}

std::int32_t catalog::encode_file_record(const catalog_file_record& rec, std::uint8_t* out,
                                         std::uint16_t out_max, std::uint16_t& out_len)
{
    if (out == nullptr || out_max < k_catalog_file_record_size)
    {
        return k_fs_err_invalid;
    }
    std::memset(out, 0, k_catalog_file_record_size);
    store_be16(out + 0, static_cast<std::uint16_t>(rec.record_type));
    store_be16(out + 2, rec.flags);
    store_be32(out + 4, rec.reserved1);
    store_be32(out + 8, rec.file_id);
    store_be32(out + 12, rec.create_date);
    store_be32(out + 16, rec.content_mod_date);
    store_be32(out + 20, rec.attribute_mod_date);
    store_be32(out + 24, rec.access_date);
    store_be32(out + 28, rec.backup_date);
    write_bsd_info(out + 32, rec.permissions);
    std::memcpy(out + 48, rec.user_info.data(), k_finder_info_size);
    std::memcpy(out + 64, rec.ext_finder_info.data(), k_finder_info_size);
    store_be32(out + 80, rec.text_encoding);
    store_be32(out + 84, rec.reserved2);
    write_fork_data(out + 88, rec.data_fork);
    write_fork_data(out + 168, rec.resource_fork);
    out_len = k_catalog_file_record_size;
    return k_fs_ok;
}

std::int32_t catalog::decode_thread_record(const std::uint8_t* data, std::uint16_t data_len,
                                           catalog_thread_record& out)
{
    if (data == nullptr || data_len < k_catalog_thread_min_size)
    {
        return k_fs_err_corrupt;
    }
    out.record_type = static_cast<std::int16_t>(load_be16(data + 0));
    out.reserved = load_be16(data + 2);
    out.parent_id = load_be32(data + 4);
    out.name_len = load_be16(data + 8);
    if (out.name_len > k_max_utf16_name || k_catalog_thread_min_size + out.name_len * 2 > data_len)
    {
        return k_fs_err_corrupt;
    }
    for (std::uint16_t i = 0; i < out.name_len; ++i)
    {
        out.name_be[i] = load_be16(data + 10 + i * 2);
    }
    return k_fs_ok;
}

std::int32_t catalog::encode_thread_record(const catalog_thread_record& rec, std::uint8_t* out,
                                           std::uint16_t out_max, std::uint16_t& out_len)
{
    if (rec.name_len > k_max_utf16_name)
    {
        return k_fs_err_invalid;
    }
    const std::uint16_t need =
        static_cast<std::uint16_t>(k_catalog_thread_min_size + rec.name_len * 2);
    if (out == nullptr || out_max < need)
    {
        return k_fs_err_invalid;
    }
    std::memset(out, 0, need);
    store_be16(out + 0, static_cast<std::uint16_t>(rec.record_type));
    store_be16(out + 2, rec.reserved);
    store_be32(out + 4, rec.parent_id);
    store_be16(out + 8, rec.name_len);
    for (std::uint16_t i = 0; i < rec.name_len; ++i)
    {
        store_be16(out + 10 + i * 2, rec.name_be[i]);
    }
    out_len = need;
    return k_fs_ok;
}

int catalog::catalog_key_compare(const std::uint8_t* a, std::uint16_t a_len, const std::uint8_t* b,
                                 std::uint16_t b_len, void* ctx)
{
    const catalog_compare_ctx* cctx = static_cast<catalog_compare_ctx*>(ctx);
    if (a_len < 6 || b_len < 6)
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

    const std::uint32_t pa = load_be32(a);
    const std::uint32_t pb = load_be32(b);
    if (pa < pb)
    {
        return -1;
    }

    if (pa > pb)
    {
        return 1;
    }

    const std::uint16_t na_len = load_be16(a + 4);
    const std::uint16_t nb_len = load_be16(b + 4);
    // Keys are big-endian on disk; never reinterpret as host uint16_t*.
    if (a_len < 6u + static_cast<std::uint32_t>(na_len) * 2u ||
        b_len < 6u + static_cast<std::uint32_t>(nb_len) * 2u)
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

    const bool case_sensitive = cctx != nullptr && cctx->case_sensitive;
    if (case_sensitive)
    {
        const std::uint16_t n = (na_len < nb_len) ? na_len : nb_len;
        for (std::uint16_t i = 0; i < n; ++i)
        {
            const std::uint16_t ca = load_be16(a + 6 + static_cast<std::uint32_t>(i) * 2u);
            const std::uint16_t cb = load_be16(b + 6 + static_cast<std::uint32_t>(i) * 2u);
            if (ca < cb)
            {
                return -1;
            }
            if (ca > cb)
            {
                return 1;
            }
        }
        if (na_len < nb_len)
        {
            return -1;
        }
        if (na_len > nb_len)
        {
            return 1;
        }
        return 0;
    }

    // HFS+ / case-insensitive HFSX: FastUnicodeCompare (fold + skip ignorables).
    std::uint16_t ia = 0;
    std::uint16_t ib = 0;
    while (true)
    {
        std::uint16_t ca = 0;
        std::uint16_t cb = 0;
        while (ia < na_len && ca == 0)
        {
            ca = unicode_converter::case_fold(
                load_be16(a + 6 + static_cast<std::uint32_t>(ia++) * 2u));
        }
        while (ib < nb_len && cb == 0)
        {
            cb = unicode_converter::case_fold(
                load_be16(b + 6 + static_cast<std::uint32_t>(ib++) * 2u));
        }
        if (ca != cb)
        {
            return (ca < cb) ? -1 : 1;
        }
        if (ca == 0)
        {
            return 0;
        }
    }
}

std::int32_t catalog::insert_entry(std::uint32_t parent_cnid, const std::uint16_t* name_be,
                                   std::uint16_t name_len, const std::uint8_t* rec,
                                   std::uint16_t rec_len, std::uint32_t cnid,
                                   std::int16_t thread_type)
{
    if (m_tree == nullptr || rec == nullptr)
    {
        return k_fs_err_invalid;
    }

    std::uint16_t key_len = 0;
    const std::int32_t ek =
        encode_catalog_key(parent_cnid, name_be, name_len, m_key_scratch.data(),
                           static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
    if (ek != k_fs_ok)
    {
        return ek;
    }

    catalog_compare_ctx ctx{m_case_sensitive};
    const std::int32_t ir =
        m_tree->insert(m_key_scratch.data(), key_len, rec, rec_len, catalog_key_compare, &ctx);
    if (ir != k_fs_ok)
    {
        return ir;
    }

    catalog_thread_record tr{};
    tr.record_type = thread_type;
    tr.parent_id = parent_cnid;
    tr.name_len = name_len;
    for (std::uint16_t i = 0; i < name_len; ++i)
    {
        tr.name_be[i] = name_be[i];
    }

    std::uint16_t t_len = 0;
    const std::int32_t et = encode_thread_record(
        tr, m_rec_scratch.data(), static_cast<std::uint16_t>(m_rec_scratch.size()), t_len);
    if (et != k_fs_ok)
    {
        return et;
    }

    // HFS+ thread key is (cnid, empty name) — never (cnid, entry name).
    // A zero-length name can never fail encode_catalog_key's only
    // rejection (name_len > k_max_utf16_name).
    std::uint16_t thread_key_len = 0;
    const std::int32_t thread_key =
        encode_catalog_key(cnid, nullptr, 0, m_key_scratch.data(),
                           static_cast<std::uint16_t>(m_key_scratch.size()), thread_key_len);
    if (thread_key != k_fs_ok)
    {
        return thread_key;
    }

    const std::int32_t it = m_tree->insert(m_key_scratch.data(), thread_key_len,
                                           m_rec_scratch.data(), t_len, catalog_key_compare, &ctx);
    if (it != k_fs_ok)
    {
        // Roll back the primary record: a file/folder entry with no
        // matching thread record breaks lookup_thread()/rename()/fsck
        // for its CNID and leaves the parent's valence unadjusted for
        // an entry that would otherwise remain enumerable.
        // Best-effort: name_len was already validated when the primary
        // record was encoded moments ago, so this cannot newly fail;
        // if it somehow did, the rollback below is simply skipped,
        // same as the already-best-effort remove() call it feeds.
        std::uint16_t primary_key_len = 0;
        if (encode_catalog_key(parent_cnid, name_be, name_len, m_key_scratch.data(),
                               static_cast<std::uint16_t>(m_key_scratch.size()),
                               primary_key_len) == k_fs_ok)
        {
            if (m_tree->remove(m_key_scratch.data(), primary_key_len, catalog_key_compare, &ctx) !=
                k_fs_ok)
            {
                // The primary record remains. The insert error is what the caller sees.
            }
        }
        return it;
    }

    return adjust_valence(parent_cnid, 1);
}

std::int32_t catalog::adjust_valence(std::uint32_t folder_cnid, std::int32_t delta)
{
    // CNID 1 is the parent of the root folder, not a folder itself, so it has
    // no record to update.
    if (folder_cnid == k_cn_root_parent || delta == 0)
    {
        return k_fs_ok;
    }

    catalog_thread_record tr{};
    const std::int32_t lt = lookup_thread(folder_cnid, tr);
    if (lt != k_fs_ok)
    {
        return lt;
    }

    catalog_lookup_result lr{};
    const std::int32_t lk = lookup_utf16(tr.parent_id, tr.name_be.data(), tr.name_len, lr);
    if (lk != k_fs_ok)
    {
        return lk;
    }

    if (lr.record_type != k_catalog_folder_record)
    {
        return k_fs_err_corrupt;
    }

    catalog_folder_record fr{};
    const std::int32_t dr = decode_folder_record(lr.record_buf, lr.record_len, fr);
    if (dr != k_fs_ok)
    {
        return dr;
    }

    if (delta < 0 && fr.valence == 0)
    {
        return k_fs_err_corrupt;
    }
    fr.valence = static_cast<std::uint32_t>(static_cast<std::int64_t>(fr.valence) + delta);
    fr.content_mod_date = mac_time::now();

    std::uint16_t key_len = 0;
    const std::int32_t ek =
        encode_catalog_key(tr.parent_id, tr.name_be.data(), tr.name_len, m_key_scratch.data(),
                           static_cast<std::uint16_t>(m_key_scratch.size()), key_len);
    if (ek != k_fs_ok)
    {
        return ek;
    }

    std::uint16_t rec_len = 0;
    const std::int32_t er = encode_folder_record(
        fr, m_rec_scratch.data(), static_cast<std::uint16_t>(m_rec_scratch.size()), rec_len);
    if (er != k_fs_ok)
    {
        return er;
    }

    catalog_compare_ctx ctx{m_case_sensitive};
    return m_tree->replace_record_data(m_key_scratch.data(), key_len, m_rec_scratch.data(), rec_len,
                                       catalog_key_compare, &ctx);
}

std::int32_t catalog::walk_path(const char* utf8_path, std::uint32_t& out_cnid, bool want_dir)
{
    if (utf8_path == nullptr || utf8_path[0] != '/')
    {
        return k_fs_err_invalid;
    }

    if (utf8_path[1] == '\0')
    {
        out_cnid = k_cn_root_folder;
        return k_fs_ok;
    }

    std::uint32_t cnid = k_cn_root_folder;
    const char* p = utf8_path + 1;

    while (*p != '\0')
    {
        const char* start = p;
        while (*p != '\0' && *p != '/')
        {
            ++p;
        }

        const std::uint32_t seg_len = static_cast<std::uint32_t>(p - start);
        if (seg_len == 0 || seg_len >= k_max_path_len)
        {
            return k_fs_err_invalid;
        }

        char seg[k_max_path_len]{};
        std::memcpy(seg, start, seg_len);
        seg[seg_len] = '\0';

        catalog_lookup_result lr{};
        const std::int32_t lk = lookup(cnid, seg, lr);
        if (lk != k_fs_ok)
        {
            return lk;
        }

        if (*p == '/')
        {
            if (lr.record_type != k_catalog_folder_record)
            {
                return k_fs_err_not_found;
            }
            ++p;
        }
        else if (want_dir && lr.record_type != k_catalog_folder_record)
        {
            return k_fs_err_not_found;
        }

        cnid = lr.cnid;
    }

    out_cnid = cnid;
    return k_fs_ok;
}

} // namespace atlas::hfsplus
