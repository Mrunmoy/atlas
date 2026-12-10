// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/hfs_plus_volume.hpp"

#include "atlas/hfsplus/endian.hpp"
#include "atlas/hfsplus/fs_ccm_scratch.hpp"
#include "atlas/hfsplus/hot_files.hpp"
#include "atlas/hfsplus/mac_time.hpp"

#include <algorithm>
#include <cstring>

namespace atlas::hfsplus
{
namespace
{
// CCM on STM32F4 (.fatfs_buf); plain BSS on host.
// Caller-owned decmpfs_cache and hot_files_node_buf live in m_arena.

constexpr std::uint32_t k_abn_allocation = 1;
constexpr std::uint64_t k_hundred_gb = 100ull * 1024ull * 1024ull * 1024ull;
constexpr std::uint64_t k_mi_b = 1024ull * 1024ull;
constexpr std::uint64_t k_gi_b = 1024ull * k_mi_b;

void set_single_extent(fork_data& fork, std::uint32_t start_abn, std::uint32_t block_count)
{
    fork = {};
    fork.extents[0].start_block = start_abn;
    fork.extents[0].block_count = block_count;
    fork.total_blocks = block_count;
    fork.logical_size = static_cast<std::uint64_t>(block_count) * k_default_block_size;
    fork.clump_size = k_default_block_size;
}

std::uint32_t fork_end_abn(const fork_data& fork)
{
    std::uint32_t end = 0;
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        if (fork.extents[i].block_count == 0)
        {
            break;
        }
        const std::uint32_t start = fork.extents[i].start_block;
        const std::uint32_t count = fork.extents[i].block_count;
        const std::uint32_t e = start + count;
        if (e < start)
        {
            // A corrupted/crafted extent whose start_block+block_count
            // wraps past UINT32_MAX must not be reported as a small,
            // in-range end -- that would let a total_blocks bound
            // check downstream pass on wildly out-of-range input.
            return 0xFFFFFFFFu;
        }
        if (e > end)
        {
            end = e;
        }
    }
    return end;
}

// TN1150 metadata-zone contribution sum (bytes), excluding allocation bitmap
// (caller adds the physical allocation-file size).
std::uint64_t metadata_zone_extra_bytes(std::uint64_t vol_bytes)
{
    const std::uint64_t units = (vol_bytes / k_hundred_gb) + 1ull;

    std::uint64_t extents_bytes = 4ull * k_mi_b * units;
    if (extents_bytes > 128ull * k_mi_b)
    {
        extents_bytes = 128ull * k_mi_b;
    }

    std::uint64_t journal_bytes = 8ull * k_mi_b * units;
    if (journal_bytes > 512ull * k_mi_b)
    {
        journal_bytes = 512ull * k_mi_b;
    }

    std::uint64_t catalog_bytes = (vol_bytes / 1024ull) * 10ull;
    if (catalog_bytes < k_gi_b)
    {
        catalog_bytes = k_gi_b;
    }

    std::uint64_t hot_bytes = (vol_bytes / 1024ull) * 5ull;
    if (hot_bytes < 10ull * k_mi_b)
    {
        hot_bytes = 10ull * k_mi_b;
    }
    if (hot_bytes > 512ull * k_mi_b)
    {
        hot_bytes = 512ull * k_mi_b;
    }

    return extents_bytes + journal_bytes + catalog_bytes + hot_bytes;
}

// Resolve symlink target against the link path's directory (one hop).
// Rejects ".." components to keep path walking bounded on embedded.
std::int32_t resolve_symlink_target_abs(const char* link_path, const char* target, char* out,
                                        std::uint32_t out_max)
{
    if (link_path == nullptr || target == nullptr || out == nullptr || out_max == 0)
    {
        return k_fs_err_invalid;
    }
    if (target[0] == '\0' || std::strlen(target) >= out_max)
    {
        return k_fs_err_invalid;
    }
    if (target[0] == '/')
    {
        std::memcpy(out, target, std::strlen(target) + 1);
        return k_fs_ok;
    }
    if (std::strstr(target, "..") != nullptr)
    {
        return k_fs_err_invalid;
    }

    const char* last_slash = std::strrchr(link_path, '/');
    if (last_slash == nullptr)
    {
        return k_fs_err_invalid;
    }
    const std::size_t dir_len =
        (last_slash == link_path) ? 1u : static_cast<std::size_t>(last_slash - link_path);
    const std::size_t t_len = std::strlen(target);
    if (dir_len + 1u + t_len >= out_max)
    {
        return k_fs_err_invalid;
    }
    std::memcpy(out, link_path, dir_len);
    if (dir_len == 1)
    {
        std::memcpy(out + 1, target, t_len + 1);
    }
    else
    {
        out[dir_len] = '/';
        std::memcpy(out + dir_len + 1, target, t_len + 1);
    }
    return k_fs_ok;
}

void append_u32_dec(char* out, std::uint32_t out_max, std::uint32_t value, std::uint32_t& out_len)
{
    char tmp[16]{};
    std::uint32_t n = 0;
    if (value == 0)
    {
        tmp[n++] = '0';
    }
    else
    {
        while (value > 0 && n < sizeof(tmp))
        {
            tmp[n++] = static_cast<char>('0' + (value % 10));
            value /= 10;
        }
    }
    out_len = 0;
    while (n > 0 && out_len + 1 < out_max)
    {
        out[out_len++] = tmp[--n];
    }
    if (out_len < out_max)
    {
        out[out_len] = '\0';
    }
}
} // namespace

// ── lifetime ─────────────────────────────────────────────────
std::int32_t hfs_plus_volume::bind(block_device* dev, hfsplus_arena* arena)
{
    if (dev == nullptr || arena == nullptr)
    {
        return k_fs_err_invalid;
    }
    m_dev = dev;
    m_arena = arena;
    m_io.bind(dev, k_default_block_size, 0U, arena);
    m_mounted = false;
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::format(bool case_sensitive, bool journaled,
                                     std::uint64_t embed_byte_offset)
{
    if (m_dev == nullptr)
    {
        return k_fs_err_invalid;
    }

    const std::uint32_t sector_count = static_cast<std::uint32_t>(m_dev->info().sector_count);
    const std::uint64_t disk_bytes = static_cast<std::uint64_t>(sector_count) * k_sector_size;
    if (embed_byte_offset >= disk_bytes || (embed_byte_offset % k_sector_size) != 0)
    {
        return k_fs_err_invalid;
    }

    const std::uint64_t vol_bytes = disk_bytes - embed_byte_offset;
    if (vol_bytes < k_min_volume_bytes)
    {
        return k_fs_err_invalid;
    }

    m_io.bind(m_dev, k_default_block_size, embed_byte_offset);

    std::uint32_t total_blocks = static_cast<std::uint32_t>(vol_bytes / k_default_block_size);
    if (total_blocks <= 1)
    {
        return k_fs_err_invalid;
    }

    // Allocation-file size tracks the full bitmap (windowed cache on mount).
    const std::uint32_t bitmap_bytes = (total_blocks + 7u) / 8u;
    const std::uint32_t alloc_blocks =
        (bitmap_bytes + k_default_block_size - 1u) / k_default_block_size;
    const std::uint32_t abn_extents = k_abn_allocation + alloc_blocks;
    const std::uint32_t abn_catalog = abn_extents + k_format_extents_nodes;
    const std::uint32_t abn_attributes = abn_catalog + k_format_catalog_nodes;
    const std::uint32_t abn_journal_info = abn_attributes + k_format_attributes_nodes;
    const std::uint32_t abn_journal_start = abn_journal_info + 1;
    const std::uint32_t abn_hot_files = abn_journal_start + k_format_journal_blocks;
    const std::uint32_t abn_user_start = abn_hot_files + k_format_hot_files_nodes;

    if (total_blocks <= abn_user_start)
    {
        return k_fs_err_invalid;
    }

    m_mounted = false;
    m_read_only = false;
    for (auto& s : m_open_files)
    {
        s = {};
    }
    for (auto& d : m_open_dirs)
    {
        d = {};
    }

    m_vh = {};
    m_vh.signature = case_sensitive ? k_sig_hfs_x : k_sig_hfs_plus;
    m_vh.version = case_sensitive ? k_version_hfs_x : k_version_hfs_plus;
    // k_attr_unmounted marks the volume cleanly closed. When journaled, also
    // set k_attr_journaled and point journal_info_block at the Apple JIB.
    m_vh.attributes = k_attr_unmounted;
    if (journaled)
    {
        m_vh.attributes |= k_attr_journaled;
        m_vh.journal_info_block = abn_journal_info;
    }
    else
    {
        m_vh.journal_info_block = 0;
    }
    m_vh.last_mounted_version = k_mount_version_hfs_plus;
    m_vh.create_date = mac_time::now();
    m_vh.modify_date = m_vh.create_date;
    m_vh.block_size = k_default_block_size;
    m_vh.total_blocks = total_blocks;
    m_io.set_total_blocks(total_blocks);
    // The final allocation block holds the alternate volume header, so it is
    // never available to files.
    m_vh.free_blocks = total_blocks - abn_user_start - 1;
    m_vh.data_clump_size = k_default_block_size * 64u; // 256 KiB grow clumps
    m_vh.rsrc_clump_size = k_default_block_size * 64u;
    m_vh.next_catalog_id = k_cn_first_user;
    // TN1150: folder_count excludes the root folder.
    m_vh.folder_count = 0;
    m_vh.file_count = 0;
    // Catalog names are UTF-16 with text_encoding MacUnicode; bit 0 marks that
    // at least the MacRoman-compatible encoding slot has been used (TN1150).
    m_vh.encodings_bitmap = 1ull;
    // Hot-file recording times (finder_info[5]/6]) start unset; mount stamps them.
    m_vh.finder_info[k_finder_info_hot_file_start] = 0;
    m_vh.finder_info[k_finder_info_hot_file_end] = 0;

    set_single_extent(m_vh.allocation_file, k_abn_allocation, alloc_blocks);

    const std::uint32_t ext_blocks = k_format_extents_nodes;
    set_single_extent(m_vh.extents_file, abn_extents, ext_blocks);

    const std::uint32_t cat_blocks = k_format_catalog_nodes;
    set_single_extent(m_vh.catalog_file, abn_catalog, cat_blocks);

    const std::uint32_t attr_blocks = k_format_attributes_nodes;
    set_single_extent(m_vh.attributes_file, abn_attributes, attr_blocks);

    // Startup file stays empty for Apple-journaled formats (blessed boot
    // content may be placed later). Unjournaled legacy keeps JNL2 in startup_file.
    if (!journaled)
    {
        set_single_extent(m_vh.startup_file, abn_journal_info, 1 + k_format_journal_blocks);
    }

    // Metadata zone: pack forks at low ABNs; next_allocation past the zone so
    // user data prefers high ABNs while metadata can still grow into free zone.
    refresh_metadata_zone_end();
    m_vh.next_allocation = m_metadata_zone_end;

    m_alloc.bind(&m_io, &m_vh.allocation_file, total_blocks);
    const std::int32_t zr = m_alloc.zero_all();
    if (zr != k_fs_ok)
    {
        return zr;
    }

    const std::int32_t sr = m_alloc.set_range(0, abn_user_start);
    if (sr != k_fs_ok)
    {
        return sr;
    }

    // TN1150 requires the blocks holding the volume header and the
    // alternate volume header to be permanently allocated.
    const std::int32_t sa = m_alloc.set_range(total_blocks - 1, 1);
    if (sa != k_fs_ok)
    {
        return sa;
    }

    const std::int32_t af = m_alloc.flush();
    if (af != k_fs_ok)
    {
        return af;
    }

    m_catalog_tree.bind(&m_io, &m_vh.catalog_file, m_catalog_node_buf.data());
    bt_header ch{};
    ch.depth = 1;
    ch.root = 1;
    ch.first_leaf = 1;
    ch.last_leaf = 1;
    ch.node_size = k_catalog_node_size;
    ch.max_key_length = k_catalog_key_max_length;
    // total_nodes covers the whole fork; node 0 (header) and node 1 (root
    // leaf) are in use and the rest are free.
    ch.total_nodes = cat_blocks;
    ch.free_nodes = cat_blocks - 2;
    ch.clump_size = k_catalog_node_size;
    ch.btree_type = k_btree_type_hfs;
    ch.key_compare_type = case_sensitive ? static_cast<std::uint8_t>(k_hfs_plus_binary_key)
                                         : static_cast<std::uint8_t>(k_hfs_plus_hash_key);
    ch.attributes = k_bt_big_keys_mask | k_bt_variable_index_keys_mask;
    const std::int32_t wh_cat = m_catalog_tree.write_header(ch);
    if (wh_cat != k_fs_ok)
    {
        return wh_cat;
    }

    std::memset(m_catalog_node_buf.data(), 0, k_catalog_node_size);
    m_catalog_node_buf[8] = k_node_leaf;
    m_catalog_node_buf[9] = 1; // leaf height
    store_be16(m_catalog_node_buf.data() + 10, 0);
    store_be16(m_catalog_node_buf.data() + k_catalog_node_size - 2, k_bt_node_desc_size);
    const std::int32_t wn_cat = m_catalog_tree.write_node(1);
    if (wn_cat != k_fs_ok)
    {
        return wn_cat;
    }

    // Verify leaf stuck on media (zeros read back as index kind -> Corrupt on insert).
    {
        const std::int32_t vr = m_catalog_tree.read_node(1);
        if (vr != k_fs_ok)
        {
            return vr;
        }
        if (m_catalog_node_buf[8] != k_node_leaf)
        {
            return k_fs_err_io;
        }
    }

    // Extents overflow tree starts empty: header node only, no root, and
    // fixed-length keys. This is what newfs_hfs writes.
    m_extents_tree.bind(&m_io, &m_vh.extents_file, m_extents_node_buf.data());
    bt_header eh{};
    eh.depth = 0;
    eh.root = 0;
    eh.first_leaf = 0;
    eh.last_leaf = 0;
    eh.node_size = k_catalog_node_size;
    eh.max_key_length = k_extent_key_max_length;
    eh.total_nodes = ext_blocks;
    eh.free_nodes = ext_blocks - 1;
    eh.clump_size = k_catalog_node_size;
    eh.btree_type = k_btree_type_hfs;
    eh.key_compare_type = 0;
    eh.attributes = k_bt_big_keys_mask;
    const std::int32_t wh_ext = m_extents_tree.write_header(eh);
    if (wh_ext != k_fs_ok)
    {
        return wh_ext;
    }

    // Attributes tree: empty header only (variable keys, like catalog).
    m_attributes_tree.bind(&m_io, &m_vh.attributes_file, m_attributes_node_buf.data());
    bt_header ah{};
    ah.depth = 0;
    ah.root = 0;
    ah.first_leaf = 0;
    ah.last_leaf = 0;
    ah.node_size = k_catalog_node_size;
    ah.max_key_length = k_attr_key_max_length;
    ah.total_nodes = attr_blocks;
    ah.free_nodes = attr_blocks - 1;
    ah.clump_size = k_catalog_node_size;
    ah.btree_type = k_btree_type_hfs;
    ah.key_compare_type = static_cast<std::uint8_t>(k_hfs_plus_binary_key);
    ah.attributes = k_bt_big_keys_mask | k_bt_variable_index_keys_mask;
    const std::int32_t wh_attr = m_attributes_tree.write_header(ah);
    if (wh_attr != k_fs_ok)
    {
        return wh_attr;
    }

    if (journaled)
    {
        const std::uint64_t j_off =
            static_cast<std::uint64_t>(abn_journal_start) * k_default_block_size;
        const std::uint64_t j_size =
            static_cast<std::uint64_t>(k_format_journal_blocks) * k_default_block_size;
        m_journal.bind_apple(&m_io, abn_journal_info, m_journal_staging.data(), j_off, j_size);
    }
    else
    {
        const std::int32_t bj = bind_journal();
        if (bj != k_fs_ok)
        {
            return bj;
        }
    }
    const std::int32_t jn = m_journal.create_empty();
    if (jn != k_fs_ok)
    {
        return jn;
    }

    m_catalog_tree.set_journal(&m_journal);
    m_extents_tree.set_journal(&m_journal);
    m_attributes_tree.set_journal(&m_journal);
    m_alloc.set_journal(&m_journal);
    m_catalog_tree.set_extend_handler(&hfs_plus_volume::extend_catalog_handler, this);
    m_extents_tree.set_extend_handler(&hfs_plus_volume::extend_extents_handler, this);
    m_attributes_tree.set_extend_handler(&hfs_plus_volume::extend_attributes_handler, this);
    m_extent_map.bind_overflow_tree(&m_extents_tree);
    m_attributes.bind(&m_attributes_tree);

    m_catalog.bind(&m_catalog_tree, case_sensitive);

    // TN1150: the root folder record key is (kHFSRootParentID, volume name)
    // and the root thread carries the same name. macOS reads the volume name
    // from these records, so an empty name makes the volume unnamed.
    std::array<std::uint16_t, k_max_utf16_name> vol_name{};
    const std::uint16_t vol_name_len = unicode_converter::utf8_to_utf16_be(
        k_default_volume_name, vol_name.data(), static_cast<std::uint16_t>(vol_name.size()));
    if (vol_name_len == 0)
    {
        return k_fs_err_invalid;
    }

    catalog_folder_record root_folder{};
    root_folder.folder_id = k_cn_root_folder;
    root_folder.valence = 0;
    root_folder.create_date = mac_time::now();
    root_folder.content_mod_date = root_folder.create_date;
    root_folder.attribute_mod_date = root_folder.create_date;
    root_folder.access_date = root_folder.create_date;
    root_folder.text_encoding = k_text_encoding_mac_unicode;

    std::array<std::uint8_t, k_catalog_record_max> rec{};
    std::uint16_t rec_len = 0;
    const std::int32_t er = catalog::encode_folder_record(
        root_folder, rec.data(), static_cast<std::uint16_t>(rec.size()), rec_len);
    if (er != k_fs_ok)
    {
        return er;
    }

    std::array<std::uint8_t, k_catalog_key_max_length> key{};
    std::uint16_t key_len = 0;
    const std::int32_t ek =
        catalog::encode_catalog_key(k_cn_root_parent, vol_name.data(), vol_name_len, key.data(),
                                    static_cast<std::uint16_t>(key.size()), key_len);
    if (ek != k_fs_ok)
    {
        return ek;
    }

    catalog_compare_ctx ctx{};
    ctx.case_sensitive = case_sensitive;
    const std::int32_t ir = m_catalog_tree.insert(key.data(), key_len, rec.data(), rec_len,
                                                  catalog::catalog_key_compare, &ctx);
    if (ir != k_fs_ok)
    {
        return ir;
    }

    catalog_thread_record root_thread{};
    root_thread.record_type = k_catalog_folder_thread_record;
    root_thread.parent_id = k_cn_root_parent;
    root_thread.name_len = vol_name_len;
    for (std::uint16_t i = 0; i < vol_name_len; ++i)
    {
        root_thread.name_be[i] = vol_name[i];
    }
    std::uint16_t t_len = 0;
    const std::int32_t et = catalog::encode_thread_record(
        root_thread, rec.data(), static_cast<std::uint16_t>(rec.size()), t_len);
    if (et != k_fs_ok)
    {
        return et;
    }

    std::uint16_t thread_key_len = 0;
    const std::int32_t etk =
        catalog::encode_catalog_key(k_cn_root_folder, nullptr, 0, key.data(),
                                    static_cast<std::uint16_t>(key.size()), thread_key_len);
    if (etk != k_fs_ok)
    {
        return etk;
    }

    const std::int32_t it = m_catalog_tree.insert(key.data(), thread_key_len, rec.data(), t_len,
                                                  catalog::catalog_key_compare, &ctx);
    if (it != k_fs_ok)
    {
        return it;
    }

    // TN1150 Hot Files File: empty B-tree living as ".hotfiles.btree" in root.
    // Blocks are reserved in the format bitmap (abn_hot_files..); do not allocate
    // from the user pool or the extents collide after a remount reload.
    {
        std::uint32_t hot_id = 0;
        const std::int32_t aid = allocate_catalog_id(hot_id);
        if (aid != k_fs_ok)
        {
            return aid;
        }
        fork_data hot_fork{};
        set_single_extent(hot_fork, abn_hot_files, k_format_hot_files_nodes);
        hot_fork.logical_size = k_catalog_node_size * k_format_hot_files_nodes;

        b_tree hot_tree{};
        hot_tree.bind(&m_io, &hot_fork, m_attributes_node_buf.data());
        bt_header hh{};
        hh.depth = 0;
        hh.root = 0;
        hh.node_size = k_catalog_node_size;
        hh.max_key_length = k_hot_file_key_length;
        hh.total_nodes = k_format_hot_files_nodes;
        hh.free_nodes = k_format_hot_files_nodes - 1;
        hh.clump_size = k_catalog_node_size;
        hh.btree_type = k_btree_type_hfs;
        hh.key_compare_type = static_cast<std::uint8_t>(k_hfs_plus_binary_key);
        hh.attributes = k_bt_big_keys_mask;
        const std::int32_t wh_hot = hot_tree.write_header(hh);
        if (wh_hot != k_fs_ok)
        {
            return wh_hot;
        }
        // Stamp hot_files_info into the header user-data record (TN1150 / Apple).
        {
            const std::int32_t rn = hot_tree.read_node(0);
            if (rn != k_fs_ok)
            {
                return rn;
            }
            hot_files_info info{};
            info.magic = k_hot_files_info_magic;
            info.version = 1;
            info.duration = k_hot_file_default_duration;
            info.timebase = mac_time::now();
            info.timeleft = k_hot_file_default_duration;
            info.threshold = k_hot_file_default_threshold;
            info.max_file_count = k_hot_file_default_max_file_count;
            encode_hot_files_info(info, m_attributes_node_buf.data() + k_bt_header_data_offset);
            const std::int32_t wn = hot_tree.write_node(0);
            if (wn != k_fs_ok)
            {
                return wn;
            }
        }
        const std::int32_t cf =
            m_catalog.create_file(k_cn_root_folder, k_hot_files_file_name, hot_id, hot_fork);
        if (cf != k_fs_ok)
        {
            return cf;
        }
        ++m_vh.file_count;
    }

    // Apple TN1150 / hfsprogs journaled volumes must expose ".journal_info_block" and
    // ".journal" in the root catalog so fsck.hfsplus accounts for all reserved journal blocks.
    if (journaled)
    {
        std::uint32_t jib_id = 0;
        const std::int32_t ajib = allocate_catalog_id(jib_id);
        if (ajib != k_fs_ok)
        {
            return ajib;
        }
        fork_data jib_fork{};
        set_single_extent(jib_fork, abn_journal_info, 1U);
        jib_fork.logical_size = k_default_block_size;
        const std::int32_t cjib =
            m_catalog.create_file(k_cn_root_folder, ".journal_info_block", jib_id, jib_fork);
        if (cjib != k_fs_ok)
        {
            return cjib;
        }
        ++m_vh.file_count;

        std::uint32_t jnl_id = 0;
        const std::int32_t ajnl = allocate_catalog_id(jnl_id);
        if (ajnl != k_fs_ok)
        {
            return ajnl;
        }
        fork_data jnl_fork{};
        set_single_extent(jnl_fork, abn_journal_start, k_format_journal_blocks);
        jnl_fork.logical_size =
            static_cast<std::uint64_t>(k_format_journal_blocks) * k_default_block_size;
        const std::int32_t cjnl =
            m_catalog.create_file(k_cn_root_folder, ".journal", jnl_id, jnl_fork);
        if (cjnl != k_fs_ok)
        {
            return cjnl;
        }
        ++m_vh.file_count;
    }

    // Commit volume header only after catalog root is consistent (Linux create order).
    const std::int32_t wh = write_volume_header();
    if (wh != k_fs_ok)
    {
        return wh;
    }

    const std::int32_t wah = write_alternate_volume_header();
    if (wah != k_fs_ok)
    {
        return wah;
    }

    // Ensure journal is clean after any metadata writes; format must be mountable.
    const std::int32_t jclean = m_journal.create_empty();
    if (jclean != k_fs_ok)
    {
        return jclean;
    }

    // Read-back verify (catches SDIO write-fail-as-success / wrong fork layout).
    {
        const std::int32_t vr = read_volume_header();
        if (vr != k_fs_ok)
        {
            return vr;
        }
        if (journaled)
        {
            if (m_vh.journal_info_block != abn_journal_info ||
                (m_vh.attributes & k_attr_journaled) == 0)
            {
                return k_fs_err_corrupt;
            }
        }
        else if (m_vh.startup_file.extents[0].start_block != abn_journal_info ||
                 m_vh.catalog_file.extents[0].start_block != abn_catalog ||
                 m_vh.catalog_file.extents[0].block_count != cat_blocks)
        {
            return k_fs_err_corrupt;
        }

        if (m_vh.catalog_file.extents[0].start_block != abn_catalog ||
            m_vh.catalog_file.extents[0].block_count != cat_blocks)
        {
            return k_fs_err_corrupt;
        }

        m_catalog_tree.bind(&m_io, &m_vh.catalog_file, m_catalog_node_buf.data());
        bt_header verify{};
        const std::int32_t cr = m_catalog_tree.read_header(verify);
        if (cr != k_fs_ok)
        {
            return cr;
        }
        if (verify.root == 0 || verify.node_size != k_catalog_node_size ||
            verify.total_nodes != cat_blocks || verify.leaf_records < 2)
        {
            return k_fs_err_corrupt;
        }
    }

    // Leave unmounted so callers (CLI / tests) always mount() through init_modules.
    m_mounted = false;
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::format_wrapped(bool case_sensitive, bool journaled)
{
    constexpr std::uint64_t k_embed_off = 4096;
    constexpr std::uint32_t k_wrapper_al_blk_siz = 4096;
    constexpr std::uint16_t k_embed_start_abn = 1;

    const std::int32_t fr = format(case_sensitive, journaled, k_embed_off);
    if (fr != k_fs_ok)
    {
        return fr;
    }

    // Classic HFS MDB at absolute byte 1024 describing the embedded HFS+.
    block_io abs_io{};
    abs_io.bind(m_dev, k_default_block_size, 0);
    std::array<std::uint8_t, k_sector_size> mdb{};
    store_be16(mdb.data() + k_mdb_sig_offset, k_sig_hfs_mdb);
    store_be32(mdb.data() + k_mdb_al_blk_siz_offset, k_wrapper_al_blk_siz);
    store_be16(mdb.data() + k_mdb_al_bl_st_offset, 0);
    store_be16(mdb.data() + k_mdb_embed_sig_offset, case_sensitive ? k_sig_hfs_x : k_sig_hfs_plus);
    store_be16(mdb.data() + k_mdb_embed_extent_offset, k_embed_start_abn);
    store_be16(mdb.data() + k_mdb_embed_extent_offset + 2, 100);
    const std::int32_t wr = abs_io.write_bytes(k_volume_header_offset, mdb.data(), k_sector_size);
    if (wr != k_fs_ok)
    {
        return wr;
    }

    // Keep block_io aimed at the embedded volume for a subsequent mount().
    m_io.bind(m_dev, k_default_block_size, k_embed_off);
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::mount()
{
    if (m_dev == nullptr)
    {
        return k_fs_err_invalid;
    }

    if (m_mounted)
    {
        return k_fs_ok;
    }

    const std::int32_t ur = detect_and_unwrap_hfs_wrapper();
    if (ur != k_fs_ok)
    {
        return ur;
    }

    const std::int32_t vr = read_volume_header();
    if (vr != k_fs_ok)
    {
        return vr;
    }

    if (m_vh.block_size == 0 || m_vh.block_size > k_max_allocation_block_size ||
        (m_vh.block_size & (m_vh.block_size - 1)) != 0)
    {
        return k_fs_err_corrupt;
    }
    m_io.bind(m_dev, m_vh.block_size, m_io.volume_byte_offset());
    // Every subsequent read/write (B-tree nodes, extents, journal replay,
    // fork data) now trusts this bound instead of letting a corrupted
    // extent/journal entry resolve to an arbitrary out-of-range block.
    m_io.set_total_blocks(m_vh.total_blocks);

    // Validate the four core forks' own (untrusted, on-disk) extents
    // against total_blocks before init_modules() ever reads through them --
    // matches the range check bind_journal() already applies to
    // journal_info_block. A crafted/corrupted header with e.g.
    // catalog_file.extents[0].start_block set far out of range otherwise
    // reaches the block-device layer with no defense from this layer.
    if (fork_end_abn(m_vh.catalog_file) > m_vh.total_blocks ||
        fork_end_abn(m_vh.extents_file) > m_vh.total_blocks ||
        fork_end_abn(m_vh.attributes_file) > m_vh.total_blocks ||
        fork_end_abn(m_vh.allocation_file) > m_vh.total_blocks)
    {
        return k_fs_err_corrupt;
    }

    m_read_only = (m_vh.attributes & k_attr_software_lock) != 0;

    const std::int32_t im = init_modules();
    if (im != k_fs_ok)
    {
        return im;
    }

    for (auto& s : m_open_files)
    {
        s = {};
    }

    refresh_metadata_zone_end();
    if (m_vh.next_allocation < m_metadata_zone_end)
    {
        m_vh.next_allocation = m_metadata_zone_end;
    }

    m_hot_files_fork = {};
    m_hot_files_cnid = 0;
    m_hot_files_bound = false;
    {
        catalog_lookup_result hot_lr{};
        if (m_catalog.lookup(k_cn_root_folder, k_hot_files_file_name, hot_lr) == k_fs_ok &&
            hot_lr.record_type == k_catalog_file_record)
        {
            catalog_file_record hot_fr{};
            if (catalog::decode_file_record(hot_lr.record_buf, hot_lr.record_len, hot_fr) ==
                k_fs_ok)
            {
                m_hot_files_fork = hot_fr.data_fork;
                m_hot_files_cnid = hot_fr.file_id;
                m_hot_files_bound = true;

                // Age hot_files_info.timeleft on each R/W mount (TN1150 recording window).
                if (!m_read_only)
                {
                    b_tree hot_tree{};
                    hot_tree.bind(&m_io, &m_hot_files_fork, m_arena->hot_files_node_buf.data());
                    bt_header hh{};
                    if (hot_tree.read_header(hh) == k_fs_ok && hot_tree.read_node(0) == k_fs_ok)
                    {
                        hot_files_info info{};
                        decode_hot_files_info(
                            m_arena->hot_files_node_buf.data() + k_bt_header_data_offset, info);
                        if (info.magic == k_hot_files_info_magic)
                        {
                            if (info.timeleft > 0)
                            {
                                --info.timeleft;
                            }
                            else
                            {
                                info.timeleft = info.duration != 0 ? info.duration
                                                                   : k_hot_file_default_duration;
                            }
                            encode_hot_files_info(info, m_arena->hot_files_node_buf.data() +
                                                            k_bt_header_data_offset);
                            if (hot_tree.write_node(0) != k_fs_ok)
                            {
                                // The recording window stays at its previous value.
                            }
                        }
                    }
                }
            }
        }
    }

    // Hot-file recording window (VH finder_info[5]/6]).
    if (!m_read_only)
    {
        const std::uint32_t now = mac_time::now();
        if (m_vh.finder_info[k_finder_info_hot_file_start] == 0)
        {
            m_vh.finder_info[k_finder_info_hot_file_start] = now;
        }
        m_vh.finder_info[k_finder_info_hot_file_end] = now;
    }

    // Clear the unmounted bit so a power cut is visible to the next mounter
    // (macOS treats a set bit as "cleanly unmounted, safe to write").
    const std::int32_t cf = set_clean_flag(false);
    if (cf != k_fs_ok)
    {
        return cf;
    }
    // Persist hot-file finder_info even when the clean flag was already clear.
    if (!m_read_only)
    {
        const std::int32_t wh = write_volume_header();
        if (wh != k_fs_ok)
        {
            return wh;
        }
        const std::int32_t wah = write_alternate_volume_header();
        if (wah != k_fs_ok)
        {
            return wah;
        }
    }

    m_mounted = true;
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::unmount()
{
    if (!m_mounted)
    {
        return k_fs_err_not_mounted;
    }

    for (const auto& s : m_open_files)
    {
        if (s.in_use)
        {
            return k_fs_err_invalid;
        }
    }

    for (auto& d : m_open_dirs)
    {
        d = {};
    }

    if (!m_read_only)
    {
        m_vh.finder_info[k_finder_info_hot_file_end] = mac_time::now();
    }

    const std::int32_t cf = set_clean_flag(true);
    if (cf != k_fs_ok)
    {
        return cf;
    }

    m_mounted = false;
    return k_fs_ok;
}

// ── files ────────────────────────────────────────────────────
std::int32_t hfs_plus_volume::open(const char* path, std::uint32_t flags)
{
    if (!m_mounted)
    {
        return k_fs_err_not_mounted;
    }

    if (require_absolute_path(path) != k_fs_ok)
    {
        return k_fs_err_invalid;
    }

    if ((flags & (k_fs_read | k_fs_write)) == 0)
    {
        return k_fs_err_invalid;
    }

    const bool mutating = (flags & (k_fs_write | k_fs_create | k_fs_trunc | k_fs_append)) != 0;
    if (m_read_only && mutating)
    {
        return k_fs_err_read_only;
    }

    std::uint32_t cnid = 0;
    file_stat st{};
    const std::int32_t sr = m_catalog.stat_path(path, st, cnid);
    if (sr != k_fs_ok)
    {
        if ((flags & k_fs_create) == 0 || sr != k_fs_err_not_found)
        {
            return sr;
        }

        std::uint32_t parent = 0;
        char name[k_max_path_len]{};
        const std::int32_t pn = parent_and_name(path, parent, name);
        if (pn != k_fs_ok)
        {
            return pn;
        }

        std::uint32_t file_id = 0;
        const std::int32_t aid = allocate_catalog_id(file_id);
        if (aid != k_fs_ok)
        {
            return aid;
        }
        fork_data empty_fork{};
        const std::int32_t jb = m_journal.begin();
        if (jb != k_fs_ok)
        {
            return jb;
        }
        const std::int32_t cf = m_catalog.create_file(parent, name, file_id, empty_fork);
        if (cf != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return cf;
        }
        ++m_vh.file_count;
        const std::int32_t af = m_alloc.flush();
        if (af != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return af;
        }
        const std::int32_t wh = write_volume_header();
        if (wh != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return wh;
        }
        const std::int32_t jc = m_journal.commit();
        if (jc != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return jc;
        }
        cnid = file_id;
        st.size = 0;
        st.attributes = k_attr_archive;
    }

    if ((st.attributes & k_attr_directory) != 0)
    {
        return k_fs_err_is_dir;
    }

    const std::int32_t slot = find_open_slot();
    if (slot < 0)
    {
        return slot;
    }

    catalog_lookup_result lr{};
    std::uint32_t parent = k_cn_root_folder;
    char name[k_max_path_len]{};
    const std::int32_t pn2 = parent_and_name(path, parent, name);
    if (pn2 != k_fs_ok)
    {
        return pn2;
    }
    const std::int32_t lk = m_catalog.lookup(parent, name, lr);
    if (lk != k_fs_ok)
    {
        return lk;
    }

    catalog_file_record fr{};
    const std::int32_t dr = catalog::decode_file_record(lr.record_buf, lr.record_len, fr);
    if (dr != k_fs_ok)
    {
        return dr;
    }

    char open_name[k_max_path_len]{};
    std::uint32_t open_parent = parent;
    std::memcpy(open_name, name, std::strlen(name) + 1);
    bool hard_link = false;
    std::uint32_t data_parent = parent;
    char data_name[k_max_path_len]{};
    std::memcpy(data_name, name, std::strlen(name) + 1);
    catalog_file_record data_fr = fr;

    // Symlink: follow one same-volume hop (absolute or relative to link dir).
    if (is_sym_link_mode(fr.permissions.file_mode))
    {
        if (fr.data_fork.logical_size == 0 || fr.data_fork.logical_size >= k_max_path_len)
        {
            return k_fs_err_invalid;
        }
        char target[k_max_path_len]{};
        const std::uint32_t tlen = static_cast<std::uint32_t>(fr.data_fork.logical_size);
        const std::int32_t rr =
            m_extent_map.read_fork_data(m_io, fr.data_fork, fr.file_id, k_fork_type_data, 0,
                                        reinterpret_cast<std::uint8_t*>(target), tlen);
        if (rr != k_fs_ok)
        {
            return rr;
        }
        target[tlen] = '\0';

        char abs_target[k_max_path_len]{};
        const std::int32_t rj =
            resolve_symlink_target_abs(path, target, abs_target, k_max_path_len);
        if (rj != k_fs_ok)
        {
            return rj;
        }

        std::uint32_t t_parent = 0;
        char t_name[k_max_path_len]{};
        catalog_file_record t_fr{};
        const std::int32_t lf = load_file_at_path(abs_target, t_parent, t_name, t_fr);
        if (lf != k_fs_ok)
        {
            return lf;
        }
        // Do not follow a second symlink; open the resolved catalog entry as-is.
        open_parent = t_parent;
        std::memcpy(open_name, t_name, std::strlen(t_name) + 1);
        data_fr = t_fr;
        cnid = t_fr.file_id;
        parent = t_parent;
        std::memcpy(name, t_name, std::strlen(t_name) + 1);
        fr = t_fr;
    }

    if (is_hard_link_file(data_fr.user_info))
    {
        catalog_file_record inode_fr{};
        std::uint32_t inode_parent = 0;
        char inode_name[k_max_path_len]{};
        const std::int32_t rh =
            resolve_hard_link_target(data_fr, inode_fr, inode_parent, inode_name);
        if (rh != k_fs_ok)
        {
            return rh;
        }
        hard_link = true;
        data_parent = inode_parent;
        std::memcpy(data_name, inode_name, std::strlen(inode_name) + 1);
        data_fr = inode_fr;
        cnid = inode_fr.file_id;
    }

    const bool want_rsrc = (flags & k_fs_rsrc_fork) != 0;
    const std::uint8_t fork_type = want_rsrc ? k_fork_type_resource : k_fork_type_data;

    open_slot& s = m_open_files[static_cast<std::uint32_t>(slot)];
    s.in_use = true;
    s.cnid = cnid;
    s.parent_cnid = open_parent;
    s.name = {};
    const std::size_t name_len = std::strlen(open_name);
    if (name_len >= k_max_path_len)
    {
        s.in_use = false;
        return k_fs_err_invalid;
    }

    std::memcpy(s.name.data(), open_name, name_len);
    s.hard_link = hard_link;
    s.data_parent_cnid = data_parent;
    s.data_name = {};
    const std::size_t dlen = std::strlen(data_name);
    if (dlen >= k_max_path_len)
    {
        s.in_use = false;
        return k_fs_err_invalid;
    }
    std::memcpy(s.data_name.data(), data_name, dlen);
    s.resource_fork = want_rsrc;
    if (want_rsrc)
    {
        s.fork = data_fr.resource_fork;
        s.companion_fork = data_fr.data_fork;
    }
    else
    {
        s.fork = data_fr.data_fork;
        s.companion_fork = data_fr.resource_fork;
    }
    s.position = 0;
    s.flags = flags;
    s.dirty = false;
    s.compressed = false;
    s.compressed_size = 0;
    if ((flags & k_fs_trunc) != 0)
    {
        // free_fork_extents() can delete records from the extents-overflow
        // B-tree, exactly like remove()'s identical call -- wrap it in
        // the same journal protection remove() uses, instead of leaving
        // it as the one un-journaled caller of this function.
        const std::int32_t jb = m_journal.begin();
        if (jb != k_fs_ok)
        {
            s.in_use = false;
            return jb;
        }
        const std::int32_t ff = free_fork_extents(cnid, fork_type, s.fork);
        if (ff != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            s.in_use = false;
            return ff;
        }
        // free_fork_extents() only dirties the allocation window; without
        // flush()+VH the commit would apply extents-overflow deletes
        // while leaving freed ABNs marked used (and next_catalog_id /
        // free_blocks stale) until a later close(). Match remove().
        const std::int32_t af = m_alloc.flush();
        if (af != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            s.in_use = false;
            return af;
        }
        const std::int32_t wh = write_volume_header();
        if (wh != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            s.in_use = false;
            return wh;
        }
        const std::int32_t jc = m_journal.commit();
        if (jc != k_fs_ok)
        {
            s.in_use = false;
            return jc;
        }
        s.fork = {};
        s.dirty = true;
    }

    if (!want_rsrc && (flags & k_fs_trunc) == 0)
    {
        const std::int32_t dc = load_decmpfs_into_slot(s);
        if (dc != k_fs_ok && dc != k_fs_err_not_found)
        {
            s.in_use = false;
            return dc;
        }
        if (dc == k_fs_ok)
        {
            m_decmpfs_owner = slot;
        }
    }

    if ((flags & k_fs_append) != 0)
    {
        s.position = s.fork.logical_size;
    }
    return slot;
}

std::int32_t hfs_plus_volume::close(std::int32_t handle)
{
    open_slot* s = slot_for_handle(handle);
    if (s == nullptr)
    {
        return k_fs_err_no_handle;
    }

    if (s->dirty && !m_read_only)
    {
        const std::int32_t jb = m_journal.begin();
        if (jb != k_fs_ok)
        {
            return jb;
        }
        std::int32_t up = k_fs_ok;
        const std::uint32_t upd_parent = s->hard_link ? s->data_parent_cnid : s->parent_cnid;
        const char* upd_name = s->hard_link ? s->data_name.data() : s->name.data();
        if (s->resource_fork)
        {
            up = m_catalog.update_file_forks(upd_parent, upd_name, s->companion_fork, &s->fork);
        }
        else
        {
            up = m_catalog.update_file_fork(upd_parent, upd_name, s->fork);
        }
        if (up != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            s->in_use = false;
            return up;
        }
        const std::int32_t wh = write_volume_header();
        if (wh != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            s->in_use = false;
            return wh;
        }
        const std::int32_t af = m_alloc.flush();
        if (af != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            s->in_use = false;
            return af;
        }
        const std::int32_t jc = m_journal.commit();
        if (jc != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            s->in_use = false;
            return jc;
        }
    }
    else if (s->accessed && !m_read_only)
    {
        // Refresh access_date without rewriting forks.
        const std::uint32_t upd_parent = s->hard_link ? s->data_parent_cnid : s->parent_cnid;
        const char* upd_name = s->hard_link ? s->data_name.data() : s->name.data();
        catalog_lookup_result lr{};
        if (m_catalog.lookup(upd_parent, upd_name, lr) == k_fs_ok &&
            lr.record_type == k_catalog_file_record)
        {
            catalog_file_record fr{};
            if (catalog::decode_file_record(lr.record_buf, lr.record_len, fr) == k_fs_ok)
            {
                const std::int32_t jb = m_journal.begin();
                if (jb == k_fs_ok)
                {
                    fr.access_date = mac_time::now();
                    if (m_catalog.update_file_record(upd_parent, upd_name, fr) == k_fs_ok)
                    {
                        if (m_journal.commit() != k_fs_ok)
                        {
                            // The access-time update was not committed.
                        }
                    }
                    else
                    {
                        if (m_journal.abort() != k_fs_ok)
                        {
                            // The journal was not aborted. The original error is returned.
                        }
                    }
                }
            }
        }
    }

    s->in_use = false;
    s->dirty = false;
    s->accessed = false;
    s->compressed = false;
    s->compressed_size = 0;
    if (m_decmpfs_owner == handle)
    {
        m_decmpfs_owner = -1;
    }
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::read(std::int32_t handle, std::uint8_t* buf, std::uint32_t count)
{
    open_slot* s = slot_for_handle(handle);
    if (s == nullptr || buf == nullptr)
    {
        return k_fs_err_no_handle;
    }

    if ((s->flags & k_fs_read) == 0)
    {
        return k_fs_err_invalid;
    }

    if (s->position >= s->fork.logical_size)
    {
        return 0;
    }

    const std::uint64_t remain = s->fork.logical_size - s->position;
    const std::uint32_t to_read =
        static_cast<std::uint32_t>(std::min(static_cast<std::uint64_t>(count), remain));

    if (s->compressed)
    {
        if (m_decmpfs_owner < 0)
        {
            return k_fs_err_invalid;
        }
        std::memcpy(buf, m_arena->decmpfs_cache.data() + static_cast<std::size_t>(s->position),
                    to_read);
        s->position += to_read;
        if (!m_read_only)
        {
            s->accessed = true;
            if (record_hot_file_access(s->cnid, k_fork_type_data) != k_fs_ok)
            {
                // The read succeeded. A missed hot-file update does not fail it.
            }
        }
        return static_cast<std::int32_t>(to_read);
    }

    const std::uint8_t fork_type = s->resource_fork ? k_fork_type_resource : k_fork_type_data;
    const std::int32_t rr =
        m_extent_map.read_fork_data(m_io, s->fork, s->cnid, fork_type, s->position, buf, to_read);
    if (rr != k_fs_ok)
    {
        return rr;
    }
    s->position += to_read;
    if (!m_read_only)
    {
        s->accessed = true;
        if (record_hot_file_access(s->cnid, fork_type) != k_fs_ok)
        {
            // The read succeeded. A missed hot-file update does not fail it.
        }
    }
    return static_cast<std::int32_t>(to_read);
}

std::int32_t hfs_plus_volume::write(std::int32_t handle, const std::uint8_t* buf,
                                    std::uint32_t count)
{
    if (m_read_only)
    {
        return k_fs_err_read_only;
    }
    open_slot* s = slot_for_handle(handle);
    if (s == nullptr || buf == nullptr)
    {
        return k_fs_err_no_handle;
    }

    if ((s->flags & k_fs_write) == 0)
    {
        return k_fs_err_invalid;
    }

    // Writes always store uncompressed data forks; refuse in-place rewrite of
    // a decmpfs-backed open (caller should trunc/create without the xattr).
    if (s->compressed)
    {
        return k_fs_err_invalid;
    }

    const std::uint8_t fork_type = s->resource_fork ? k_fork_type_resource : k_fork_type_data;
    const std::uint64_t end = s->position + count;

    // grow_fork() can allocate blocks and insert into the extents-overflow
    // B-tree once the fork exceeds its 8 inline extents. Keep grow + data
    // write + bitmap flush + VH in one transaction so a crash cannot
    // apply overflow inserts without the matching allocation bits, and
    // so a failed write after grow does not leave committed metadata
    // without a dirty catalog fork.
    const fork_data fork_snap = s->fork;
    const std::uint32_t free_snap = m_vh.free_blocks;
    const std::uint32_t next_alloc_snap = m_vh.next_allocation;

    auto rollback_write = [&]()
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        s->fork = fork_snap;
        m_vh.free_blocks = free_snap;
        m_vh.next_allocation = next_alloc_snap;
        m_alloc.discard_window();
        bt_header eh{};
        if (m_extents_tree.read_header(eh) != k_fs_ok)
        {
            // The cached header stays as it was. The original error is returned.
        }
    };

    const std::int32_t jb = m_journal.begin();
    if (jb != k_fs_ok)
    {
        return jb;
    }

    const std::int32_t gr = grow_fork(s->fork, s->cnid, fork_type, end);
    if (gr != k_fs_ok)
    {
        rollback_write();
        return gr;
    }

    // Zero-fill any seek-past-EOF gap [old_logical_size, s->position) so previously
    // used disk blocks are never exposed as stale data.
    if (s->position > fork_snap.logical_size)
    {
        std::array<std::uint8_t, 512> zero_buf{};
        std::uint64_t gap_pos = fork_snap.logical_size;
        while (gap_pos < s->position)
        {
            const std::uint32_t chunk = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(zero_buf.size(), s->position - gap_pos));
            const std::int32_t zr = m_extent_map.write_fork_data(m_io, s->fork, s->cnid, fork_type,
                                                                 gap_pos, zero_buf.data(), chunk);
            if (zr != k_fs_ok)
            {
                rollback_write();
                return zr;
            }
            gap_pos += chunk;
        }
    }

    const std::int32_t wr =
        m_extent_map.write_fork_data(m_io, s->fork, s->cnid, fork_type, s->position, buf, count);
    if (wr != k_fs_ok)
    {
        rollback_write();
        return wr;
    }

    const std::int32_t af = m_alloc.flush();
    if (af != k_fs_ok)
    {
        rollback_write();
        return af;
    }
    const std::int32_t wh = write_volume_header();
    if (wh != k_fs_ok)
    {
        rollback_write();
        return wh;
    }
    const std::int32_t jc = m_journal.commit();
    if (jc != k_fs_ok)
    {
        rollback_write();
        return jc;
    }
    s->position += count;
    s->dirty = true;
    return static_cast<std::int32_t>(count);
}

std::int32_t hfs_plus_volume::seek(std::int32_t handle, std::int32_t offset, std::uint32_t whence)
{
    open_slot* s = slot_for_handle(handle);
    if (s == nullptr)
    {
        return k_fs_err_no_handle;
    }

    std::int64_t pos = static_cast<std::int64_t>(s->position);
    switch (whence)
    {
        case k_seek_set: pos = offset; break;
        case k_seek_cur: pos += offset; break;
        case k_seek_end: pos = static_cast<std::int64_t>(s->fork.logical_size) + offset; break;
        default: return k_fs_err_invalid;
    }

    if (pos < 0)
    {
        return k_fs_err_invalid;
    }
    s->position = static_cast<std::uint64_t>(pos);
    return static_cast<std::int32_t>(s->position);
}

std::int32_t hfs_plus_volume::truncate(std::int32_t handle, std::uint64_t new_size)
{
    if (!m_mounted)
    {
        return k_fs_err_not_mounted;
    }
    if (m_read_only)
    {
        return k_fs_err_read_only;
    }
    open_slot* s = slot_for_handle(handle);
    if (s == nullptr)
    {
        return k_fs_err_no_handle;
    }
    if ((s->flags & k_fs_write) == 0 || s->compressed)
    {
        return k_fs_err_read_only;
    }
    if (new_size > 0xFFFFFFFFULL)
    {
        return k_fs_err_invalid;
    }

    const std::uint64_t old_size = s->fork.logical_size;
    if (new_size == old_size)
    {
        return k_fs_ok;
    }

    // Extension path: zero-fill [old_size, new_size) through the tested write() path
    if (new_size > old_size)
    {
        const std::uint64_t saved_pos = s->position;
        s->position = old_size;
        std::uint8_t zeros[512]{};
        std::uint64_t remaining = new_size - old_size;
        while (remaining > 0)
        {
            const std::uint32_t chunk = (remaining > sizeof(zeros))
                                            ? static_cast<std::uint32_t>(sizeof(zeros))
                                            : static_cast<std::uint32_t>(remaining);
            const std::int32_t w = write(handle, zeros, chunk);
            if (w < 0)
            {
                s->position = saved_pos;
                return w;
            }
            if (static_cast<std::uint32_t>(w) != chunk)
            {
                s->position = saved_pos;
                return k_fs_err_no_space;
            }
            remaining -= chunk;
        }
        s->position = saved_pos;
    }
    else
    {
        // Shrink path: free tail extents beyond keep_blocks under a journal transaction
        const std::uint32_t block_size = m_io.block_size();
        const std::uint32_t keep_blocks =
            static_cast<std::uint32_t>((new_size + block_size - 1U) / block_size);
        const std::uint8_t fork_type = s->resource_fork ? k_fork_type_resource : k_fork_type_data;
        const std::uint32_t cnid = s->cnid;

        const auto saved_fork = s->fork;
        const std::uint64_t saved_pos = s->position;
        const std::uint32_t saved_free = m_vh.free_blocks;
        auto rollback_shrink = [&]() noexcept
        {
            (void)m_journal.abort();
            m_alloc.discard_window();
            s->fork = saved_fork;
            s->position = saved_pos;
            m_vh.free_blocks = saved_free;
        };

        const std::int32_t jb = m_journal.begin();
        if (jb != k_fs_ok)
        {
            return jb;
        }

        if (keep_blocks == 0U)
        {
            const std::int32_t ff = free_fork_extents(cnid, fork_type, s->fork);
            if (ff != k_fs_ok)
            {
                rollback_shrink();
                return ff;
            }
            s->fork.logical_size = 0U;
            s->fork.total_blocks = 0U;
            for (std::size_t i = 0; i < s->fork.extents.size(); ++i)
            {
                s->fork.extents[i].start_block = 0U;
                s->fork.extents[i].block_count = 0U;
            }
        }
        else
        {
            std::uint32_t seen_blocks = 0U;
            for (std::size_t i = 0; i < s->fork.extents.size(); ++i)
            {
                auto& ext = s->fork.extents[i];
                if (ext.block_count == 0U)
                {
                    break;
                }
                if (seen_blocks >= keep_blocks)
                {
                    if (ext.start_block < first_user_abn())
                    {
                        rollback_shrink();
                        return k_fs_err_corrupt;
                    }
                    const std::int32_t cr = m_alloc.clear_range(ext.start_block, ext.block_count);
                    if (cr != k_fs_ok)
                    {
                        rollback_shrink();
                        return cr;
                    }
                    m_vh.free_blocks += ext.block_count;
                    ext.start_block = 0U;
                    ext.block_count = 0U;
                }
                else if (seen_blocks + ext.block_count > keep_blocks)
                {
                    const std::uint32_t keep = keep_blocks - seen_blocks;
                    const std::uint32_t drop = ext.block_count - keep;
                    if (ext.start_block + keep < first_user_abn())
                    {
                        rollback_shrink();
                        return k_fs_err_corrupt;
                    }
                    const std::int32_t cr = m_alloc.clear_range(ext.start_block + keep, drop);
                    if (cr != k_fs_ok)
                    {
                        rollback_shrink();
                        return cr;
                    }
                    m_vh.free_blocks += drop;
                    ext.block_count = keep;
                    seen_blocks = keep_blocks;
                }
                else
                {
                    seen_blocks += ext.block_count;
                }
            }

            struct overflow_ctx
            {
                hfs_plus_volume* vol;
                std::int32_t rc;
            } walk{this, k_fs_ok};

            const auto visit = [](std::uint32_t start_abn, std::uint32_t block_count,
                                  void* vctx) -> bool
            {
                auto* c = static_cast<overflow_ctx*>(vctx);
                if (start_abn < c->vol->first_user_abn())
                {
                    c->rc = k_fs_err_corrupt;
                    return false;
                }
                const std::int32_t cr = c->vol->m_alloc.clear_range(start_abn, block_count);
                if (cr != k_fs_ok)
                {
                    c->rc = cr;
                    return false;
                }
                c->vol->m_vh.free_blocks += block_count;
                return true;
            };

            if (seen_blocks < keep_blocks)
            {
                // Target still spans into the Extents Overflow B-tree: reclaim freed tail
                // overflow extents and update the last kept overflow record in place.
                const std::int32_t to =
                    m_extent_map.truncate_overflow(cnid, fork_type, keep_blocks, visit, &walk);
                if (walk.rc != k_fs_ok || to != k_fs_ok)
                {
                    rollback_shrink();
                    return (walk.rc != k_fs_ok) ? walk.rc : to;
                }
            }
            else if (s->fork.total_blocks > seen_blocks)
            {
                // All kept blocks fit within inline extents; release all overflow extents too.
                const std::int32_t fo =
                    m_extent_map.for_each_overflow_extent(cnid, fork_type, visit, &walk);
                if (walk.rc != k_fs_ok || fo != k_fs_ok)
                {
                    rollback_shrink();
                    return (walk.rc != k_fs_ok) ? walk.rc : fo;
                }
                const std::int32_t ro = m_extent_map.remove_overflow_for_file(cnid, fork_type);
                if (ro != k_fs_ok)
                {
                    rollback_shrink();
                    return ro;
                }
            }
            s->fork.total_blocks = keep_blocks;
            s->fork.logical_size = new_size;
        }

        if (s->position > new_size)
        {
            s->position = new_size;
        }

        // Persist updated fork metadata in the catalog B-tree immediately
        const std::uint32_t upd_parent = s->hard_link ? s->data_parent_cnid : s->parent_cnid;
        const char* upd_name = s->hard_link ? s->data_name.data() : s->name.data();
        const std::int32_t up =
            s->resource_fork
                ? m_catalog.update_file_forks(upd_parent, upd_name, s->companion_fork, &s->fork)
                : m_catalog.update_file_fork(upd_parent, upd_name, s->fork);
        if (up != k_fs_ok)
        {
            rollback_shrink();
            return up;
        }
        const std::int32_t af = m_alloc.flush();
        if (af != k_fs_ok)
        {
            rollback_shrink();
            return af;
        }
        const std::int32_t wh = write_volume_header();
        if (wh != k_fs_ok)
        {
            rollback_shrink();
            return wh;
        }
        const std::int32_t jc = m_journal.commit();
        if (jc != k_fs_ok)
        {
            rollback_shrink();
            return jc;
        }
        s->dirty = false;
        return k_fs_ok;
    }

    // Persist extended fork metadata immediately so stat() observes new_size before close()
    const std::int32_t jb = m_journal.begin();
    if (jb != k_fs_ok)
    {
        return jb;
    }
    const std::uint32_t upd_parent = s->hard_link ? s->data_parent_cnid : s->parent_cnid;
    const char* upd_name = s->hard_link ? s->data_name.data() : s->name.data();
    const std::int32_t up =
        s->resource_fork
            ? m_catalog.update_file_forks(upd_parent, upd_name, s->companion_fork, &s->fork)
            : m_catalog.update_file_fork(upd_parent, upd_name, s->fork);
    if (up != k_fs_ok)
    {
        (void)m_journal.abort();
        return up;
    }
    const std::int32_t af = m_alloc.flush();
    if (af != k_fs_ok)
    {
        (void)m_journal.abort();
        return af;
    }
    const std::int32_t wh = write_volume_header();
    if (wh != k_fs_ok)
    {
        (void)m_journal.abort();
        return wh;
    }
    const std::int32_t jc = m_journal.commit();
    if (jc != k_fs_ok)
    {
        (void)m_journal.abort();
        return jc;
    }
    s->dirty = false;
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::stat(const char* path, file_stat& out)
{
    if (!m_mounted)
    {
        return k_fs_err_not_mounted;
    }
    std::uint32_t cnid = 0;
    const std::int32_t sr = m_catalog.stat_path(path, out, cnid);
    if (sr != k_fs_ok)
    {
        return sr;
    }
    out.cnid = cnid;
    if ((out.attributes & k_attr_directory) != 0)
    {
        return k_fs_ok;
    }

    std::uint32_t parent = 0;
    char name[k_max_path_len]{};
    const std::int32_t pn = parent_and_name(path, parent, name);
    if (pn != k_fs_ok)
    {
        return pn;
    }
    catalog_lookup_result lr{};
    const std::int32_t lk = m_catalog.lookup(parent, name, lr);
    if (lk != k_fs_ok)
    {
        return lk;
    }
    catalog_file_record fr{};
    const std::int32_t dr = catalog::decode_file_record(lr.record_buf, lr.record_len, fr);
    if (dr != k_fs_ok)
    {
        return dr;
    }
    std::uint32_t size_cnid = fr.file_id;
    if (is_hard_link_file(fr.user_info))
    {
        catalog_file_record inode_fr{};
        std::uint32_t inode_parent = 0;
        char inode_name[k_max_path_len]{};
        const std::int32_t rh = resolve_hard_link_target(fr, inode_fr, inode_parent, inode_name);
        if (rh != k_fs_ok)
        {
            return rh;
        }
        out.size = static_cast<std::uint32_t>(inode_fr.data_fork.logical_size);
        out.mode = inode_fr.permissions.file_mode;
        out.uid = inode_fr.permissions.owner_id;
        out.gid = inode_fr.permissions.group_id;
        size_cnid = inode_fr.file_id;
    }

    // Prefer decmpfs uncompressed size when the attribute is present.
    const std::int32_t need = m_attributes.get(size_cnid, k_decmpfs_xattr_name, nullptr, 0);
    if (need >= static_cast<std::int32_t>(k_decmpfs_header_size) &&
        static_cast<std::uint32_t>(need) <= k_attr_inline_max_size)
    {
        std::array<std::uint8_t, k_attr_inline_max_size> attr{};
        const std::int32_t gx = m_attributes.get(size_cnid, k_decmpfs_xattr_name, attr.data(),
                                                 static_cast<std::uint32_t>(need));
        if (gx >= static_cast<std::int32_t>(k_decmpfs_header_size))
        {
            decmpfs_header hdr{};
            if (parse_decmpfs_header(attr.data(), static_cast<std::uint32_t>(gx), hdr) == k_fs_ok)
            {
                out.size = static_cast<std::uint32_t>(hdr.uncompressed_size);
            }
        }
    }
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::mkdir(const char* path)
{
    if (!m_mounted || m_read_only)
    {
        return m_read_only ? k_fs_err_read_only : k_fs_err_not_mounted;
    }

    if (require_absolute_path(path) != k_fs_ok)
    {
        return k_fs_err_invalid;
    }

    std::uint32_t parent = 0;
    char name[k_max_path_len]{};
    const std::int32_t pn = parent_and_name(path, parent, name);
    if (pn != k_fs_ok)
    {
        return pn;
    }

    std::uint32_t folder_id = 0;
    const std::int32_t aid = allocate_catalog_id(folder_id);
    if (aid != k_fs_ok)
    {
        return aid;
    }
    const std::int32_t jb = m_journal.begin();
    if (jb != k_fs_ok)
    {
        return jb;
    }
    const std::int32_t mk = m_catalog.mkdir(parent, name, folder_id);
    if (mk != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return mk;
    }
    ++m_vh.folder_count;
    const std::int32_t af = m_alloc.flush();
    if (af != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return af;
    }
    const std::int32_t wh = write_volume_header();
    if (wh != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return wh;
    }
    return m_journal.commit();
}

std::int32_t hfs_plus_volume::remove(const char* path)
{
    if (!m_mounted || m_read_only)
    {
        return m_read_only ? k_fs_err_read_only : k_fs_err_not_mounted;
    }

    std::uint32_t parent = 0;
    char name[k_max_path_len]{};
    const std::int32_t pn = parent_and_name(path, parent, name);
    if (pn != k_fs_ok)
    {
        return pn;
    }

    catalog_lookup_result existing{};
    const std::int32_t lk = m_catalog.lookup(parent, name, existing);
    if (lk != k_fs_ok)
    {
        return lk;
    }
    if (is_file_open(existing.cnid, parent, name))
    {
        return k_fs_err_busy;
    }

    const std::int32_t jb = m_journal.begin();
    if (jb != k_fs_ok)
    {
        return jb;
    }
    catalog_lookup_result lr{};
    const std::int32_t rm = m_catalog.remove(parent, name, &lr);
    if (rm != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return rm;
    }

    if (lr.record_type == k_catalog_file_record)
    {
        catalog_file_record fr{};
        const std::int32_t dr = catalog::decode_file_record(lr.record_buf, lr.record_len, fr);
        if (dr != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return dr;
        }

        if (is_hard_link_file(fr.user_info))
        {
            catalog_file_record inode_fr{};
            std::uint32_t inode_parent = 0;
            char inode_name[k_max_path_len]{};
            const std::int32_t rh =
                resolve_hard_link_target(fr, inode_fr, inode_parent, inode_name);
            if (rh != k_fs_ok)
            {
                if (m_journal.abort() != k_fs_ok)
                {
                    // The journal was not aborted. The original error is returned.
                }
                return rh;
            }

            std::uint32_t link_count = inode_fr.permissions.special;
            if (link_count > 0)
            {
                --link_count;
            }
            inode_fr.permissions.special = link_count;
            inode_fr.attribute_mod_date = mac_time::now();

            if (link_count == 0)
            {
                const std::int32_t fd =
                    free_fork_extents(inode_fr.file_id, k_fork_type_data, inode_fr.data_fork);
                if (fd != k_fs_ok)
                {
                    if (m_journal.abort() != k_fs_ok)
                    {
                        // The journal was not aborted. The original error is returned.
                    }
                    return fd;
                }
                const std::int32_t frc = free_fork_extents(inode_fr.file_id, k_fork_type_resource,
                                                           inode_fr.resource_fork);
                if (frc != k_fs_ok)
                {
                    if (m_journal.abort() != k_fs_ok)
                    {
                        // The journal was not aborted. The original error is returned.
                    }
                    return frc;
                }
                const std::int32_t ar =
                    m_attributes.remove(inode_fr.file_id, k_first_link_xattr_name);
                if (ar != k_fs_ok)
                {
                    if (m_journal.abort() != k_fs_ok)
                    {
                        // The journal was not aborted. The original error is returned.
                    }
                    return ar;
                }
                const std::int32_t ri = m_catalog.remove(inode_parent, inode_name, nullptr);
                if (ri != k_fs_ok)
                {
                    if (m_journal.abort() != k_fs_ok)
                    {
                        // The journal was not aborted. The original error is returned.
                    }
                    return ri;
                }
                if (m_vh.file_count > 0)
                {
                    --m_vh.file_count;
                }
            }
            else
            {
                const std::int32_t ui =
                    m_catalog.update_file_record(inode_parent, inode_name, inode_fr);
                if (ui != k_fs_ok)
                {
                    if (m_journal.abort() != k_fs_ok)
                    {
                        // The journal was not aborted. The original error is returned.
                    }
                    return ui;
                }
            }

            if (m_vh.file_count > 0)
            {
                --m_vh.file_count;
            }
        }
        else
        {
            const std::int32_t fd = free_fork_extents(fr.file_id, k_fork_type_data, fr.data_fork);
            if (fd != k_fs_ok)
            {
                if (m_journal.abort() != k_fs_ok)
                {
                    // The journal was not aborted. The original error is returned.
                }
                return fd;
            }
            const std::int32_t frc =
                free_fork_extents(fr.file_id, k_fork_type_resource, fr.resource_fork);
            if (frc != k_fs_ok)
            {
                if (m_journal.abort() != k_fs_ok)
                {
                    // The journal was not aborted. The original error is returned.
                }
                return frc;
            }

            if (m_vh.file_count > 0)
            {
                --m_vh.file_count;
            }
        }
    }
    else if (lr.record_type == k_catalog_folder_record)
    {
        if (m_vh.folder_count > 0)
        {
            --m_vh.folder_count;
        }
    }

    const std::int32_t af = m_alloc.flush();
    if (af != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return af;
    }
    const std::int32_t wh = write_volume_header();
    if (wh != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return wh;
    }
    return m_journal.commit();
}

std::int32_t hfs_plus_volume::rename(const char* old_path, const char* new_path)
{
    if (!m_mounted || m_read_only)
    {
        return m_read_only ? k_fs_err_read_only : k_fs_err_not_mounted;
    }

    std::uint32_t old_parent = 0;
    char old_name[k_max_path_len]{};
    std::uint32_t new_parent = 0;
    char new_name[k_max_path_len]{};
    const std::int32_t op = parent_and_name(old_path, old_parent, old_name);
    const std::int32_t np = parent_and_name(new_path, new_parent, new_name);
    if (op != k_fs_ok || np != k_fs_ok)
    {
        return k_fs_err_invalid;
    }

    catalog_lookup_result src{};
    const std::int32_t lk = m_catalog.lookup(old_parent, old_name, src);
    if (lk != k_fs_ok)
    {
        return lk;
    }

    // Renaming a path to itself is a harmless no-op per POSIX rename()
    // semantics, not a collision with itself. Only short-circuits on an
    // exact byte-identical (parent, name) pair -- a same-parent rename
    // that only changes case (legitimate on a case-insensitive volume,
    // to fix stored casing) still goes through the real rename below.
    if (old_parent == new_parent && std::strcmp(old_name, new_name) == 0)
    {
        return k_fs_ok;
    }

    if (src.record_type == k_catalog_folder_record)
    {
        const std::int32_t cy = rename_would_cycle(src.cnid, new_parent);
        if (cy != k_fs_ok)
        {
            return cy;
        }
    }

    const std::int32_t jb = m_journal.begin();
    if (jb != k_fs_ok)
    {
        return jb;
    }
    const std::int32_t rn = m_catalog.rename(old_parent, old_name, new_parent, new_name);
    if (rn != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return rn;
    }

    // Keep open handles pointing at the renamed entry.
    for (auto& s : m_open_files)
    {
        if (!s.in_use)
        {
            continue;
        }
        const bool match_cnid = (src.cnid != 0 && s.cnid == src.cnid);
        const bool match_name =
            (s.parent_cnid == old_parent && std::strcmp(s.name.data(), old_name) == 0);
        if (!match_cnid && !match_name)
        {
            continue;
        }
        s.parent_cnid = new_parent;
        s.name = {};
        const std::size_t nlen = std::strlen(new_name);
        if (nlen >= k_max_path_len)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return k_fs_err_invalid;
        }
        std::memcpy(s.name.data(), new_name, nlen);
    }

    return m_journal.commit();
}

std::int32_t hfs_plus_volume::free_space(std::uint32_t& free_bytes)
{
    if (!m_mounted)
    {
        return k_fs_err_not_mounted;
    }
    // Prefer the volume-header counter (O(1)); uint32 saturates above 4 GiB.
    const std::uint64_t bytes = static_cast<std::uint64_t>(m_vh.free_blocks) * m_io.block_size();
    free_bytes = bytes > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<std::uint32_t>(bytes);
    return k_fs_ok;
}

// ── directories ──────────────────────────────────────────────
std::int32_t hfs_plus_volume::opendir(const char* path)
{
    if (!m_mounted)
    {
        return k_fs_err_not_mounted;
    }
    const std::int32_t ap = require_absolute_path(path);
    if (ap != k_fs_ok)
    {
        return ap;
    }

    std::uint32_t dir_cnid = 0;
    const std::int32_t rd = m_catalog.resolve_dir_path(path, dir_cnid);
    if (rd != k_fs_ok)
    {
        return rd;
    }

    std::int32_t slot = -1;
    for (std::uint32_t i = 0; i < m_open_dirs.size(); ++i)
    {
        if (!m_open_dirs[i].in_use)
        {
            slot = static_cast<std::int32_t>(i);
            break;
        }
    }
    if (slot < 0)
    {
        return k_fs_err_no_handle;
    }

    dir_slot& d = m_open_dirs[static_cast<std::uint32_t>(slot)];
    const std::int32_t od = m_catalog.open_dir(dir_cnid, d.cursor);
    if (od != k_fs_ok)
    {
        return od;
    }
    d.in_use = true;
    return slot;
}

std::int32_t hfs_plus_volume::readdir(std::int32_t dir_handle, dir_ent& out)
{
    if (!m_mounted)
    {
        return k_fs_err_not_mounted;
    }
    if (dir_handle < 0 || static_cast<std::uint32_t>(dir_handle) >= m_open_dirs.size())
    {
        return k_fs_err_no_handle;
    }
    dir_slot& d = m_open_dirs[static_cast<std::uint32_t>(dir_handle)];
    if (!d.in_use)
    {
        return k_fs_err_no_handle;
    }
    return m_catalog.read_dir(d.cursor, out);
}

std::int32_t hfs_plus_volume::closedir(std::int32_t dir_handle)
{
    if (dir_handle < 0 || static_cast<std::uint32_t>(dir_handle) >= m_open_dirs.size())
    {
        return k_fs_err_no_handle;
    }
    dir_slot& d = m_open_dirs[static_cast<std::uint32_t>(dir_handle)];
    if (!d.in_use)
    {
        return k_fs_err_no_handle;
    }
    m_catalog.close_dir(d.cursor);
    d = {};
    return k_fs_ok;
}

// ── attributes ───────────────────────────────────────────────
std::int32_t hfs_plus_volume::listxattr(const char* path, char* buf, std::uint32_t buf_size)
{
    std::uint32_t cnid = 0;
    const std::int32_t rp = resolve_xattr_cnid(path, cnid);
    if (rp != k_fs_ok)
    {
        return rp;
    }
    if (!m_attributes.is_bound())
    {
        return 0;
    }
    return m_attributes.list(cnid, buf, buf_size);
}

std::int32_t hfs_plus_volume::getxattr(const char* path, const char* name, std::uint8_t* buf,
                                       std::uint32_t buf_size)
{
    std::uint32_t cnid = 0;
    const std::int32_t rp = resolve_xattr_cnid(path, cnid);
    if (rp != k_fs_ok)
    {
        return rp;
    }
    if (!m_attributes.is_bound())
    {
        return k_fs_err_not_found;
    }

    std::uint32_t rec_type = 0;
    fork_data fork{};
    const std::int32_t ir = m_attributes.inspect(cnid, name, rec_type, fork);
    if (ir != k_fs_ok)
    {
        return ir;
    }

    if (rec_type == k_attr_rec_fork_data)
    {
        if (buf_size == 0 || buf == nullptr)
        {
            return static_cast<std::int32_t>(fork.logical_size);
        }
        if (buf_size < fork.logical_size)
        {
            return k_fs_err_no_space;
        }
        if (fork.logical_size == 0)
        {
            return 0;
        }
        const std::int32_t rr =
            read_attr_fork(fork, cnid, name, buf, static_cast<std::uint32_t>(fork.logical_size));
        if (rr != k_fs_ok)
        {
            return rr;
        }
        return static_cast<std::int32_t>(fork.logical_size);
    }

    return m_attributes.get(cnid, name, buf, buf_size);
}

std::int32_t hfs_plus_volume::setxattr(const char* path, const char* name, const std::uint8_t* buf,
                                       std::uint32_t buf_size)
{
    if (m_read_only)
    {
        return k_fs_err_read_only;
    }
    if (buf_size > 0 && buf == nullptr)
    {
        return k_fs_err_invalid;
    }
    std::uint32_t cnid = 0;
    const std::int32_t rp = resolve_xattr_cnid(path, cnid);
    if (rp != k_fs_ok)
    {
        return rp;
    }

    std::uint32_t old_type = 0;
    fork_data old_fork{};
    bool had_old = false;
    {
        const std::int32_t ir = m_attributes.inspect(cnid, name, old_type, old_fork);
        if (ir == k_fs_ok)
        {
            had_old = true;
        }
        else if (ir != k_fs_err_not_found)
        {
            return ir;
        }
    }

    const std::int32_t jb = m_journal.begin();
    if (jb != k_fs_ok)
    {
        return jb;
    }

    if (had_old && old_type == k_attr_rec_fork_data)
    {
        const std::int32_t fr = free_attr_fork(cnid, name, old_fork);
        if (fr != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return fr;
        }
    }

    fork_data new_fork{};
    std::int32_t sx = k_fs_ok;
    if (buf_size <= k_attr_inline_max_size)
    {
        sx = m_attributes.set(cnid, name, buf, buf_size);
    }
    else
    {
        sx = allocate_attr_fork(buf_size, cnid, name, new_fork);
        if (sx == k_fs_ok)
        {
            sx = write_attr_fork(new_fork, cnid, name, buf, buf_size);
        }
        if (sx == k_fs_ok)
        {
            sx = m_attributes.set_fork_data(cnid, name, new_fork);
        }
        if (sx != k_fs_ok && new_fork.total_blocks != 0)
        {
            if (free_attr_fork(cnid, name, new_fork) != k_fs_ok)
            {
                // The attribute fork blocks stay allocated. The set error is returned.
            }
        }
    }
    if (sx != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return sx;
    }

    // Reflect attribute presence in the catalog file flags (TN1150 / Apple).
    {
        std::uint32_t parent = 0;
        char fname[k_max_path_len]{};
        catalog_file_record fr{};
        if (load_file_at_path(path, parent, fname, fr) == k_fs_ok)
        {
            std::uint32_t upd_parent = parent;
            char upd_name[k_max_path_len]{};
            std::memcpy(upd_name, fname, std::strlen(fname) + 1);
            catalog_file_record* target = &fr;
            catalog_file_record inode_fr{};
            if (is_hard_link_file(fr.user_info))
            {
                std::uint32_t inode_parent = 0;
                if (resolve_hard_link_target(fr, inode_fr, inode_parent, upd_name) == k_fs_ok)
                {
                    upd_parent = inode_parent;
                    target = &inode_fr;
                }
            }
            target->flags |= k_catalog_has_attributes_mask;
            if (name != nullptr && std::strcmp(name, k_acl_security_xattr_name) == 0)
            {
                target->flags |= k_catalog_has_security_mask;
            }
            target->attribute_mod_date = mac_time::now();
            const std::int32_t uf = m_catalog.update_file_record(upd_parent, upd_name, *target);
            if (uf != k_fs_ok)
            {
                if (m_journal.abort() != k_fs_ok)
                {
                    // The journal was not aborted. The original error is returned.
                }
                return uf;
            }
        }
    }

    const std::int32_t af = m_alloc.flush();
    if (af != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return af;
    }
    const std::int32_t wh = write_volume_header();
    if (wh != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return wh;
    }
    return m_journal.commit();
}

std::int32_t hfs_plus_volume::removexattr(const char* path, const char* name)
{
    if (m_read_only)
    {
        return k_fs_err_read_only;
    }
    std::uint32_t cnid = 0;
    const std::int32_t rp = resolve_xattr_cnid(path, cnid);
    if (rp != k_fs_ok)
    {
        return rp;
    }

    std::uint32_t rec_type = 0;
    fork_data fork{};
    const std::int32_t ir = m_attributes.inspect(cnid, name, rec_type, fork);
    if (ir != k_fs_ok)
    {
        return ir;
    }

    const std::int32_t jb = m_journal.begin();
    if (jb != k_fs_ok)
    {
        return jb;
    }
    const std::int32_t rx = m_attributes.remove(cnid, name);
    if (rx != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return rx;
    }
    if (rec_type == k_attr_rec_fork_data)
    {
        const std::int32_t fr = free_attr_fork(cnid, name, fork);
        if (fr != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return fr;
        }
    }
    const std::int32_t af = m_alloc.flush();
    if (af != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return af;
    }
    const std::int32_t wh = write_volume_header();
    if (wh != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return wh;
    }
    return m_journal.commit();
}

std::int32_t hfs_plus_volume::set_acl_blob(const char* path, const std::uint8_t* buf,
                                           std::uint32_t buf_size)
{
    return setxattr(path, k_acl_security_xattr_name, buf, buf_size);
}

std::int32_t hfs_plus_volume::get_acl_blob(const char* path, std::uint8_t* buf,
                                           std::uint32_t buf_size)
{
    return getxattr(path, k_acl_security_xattr_name, buf, buf_size);
}

// ── links ────────────────────────────────────────────────────
std::int32_t hfs_plus_volume::symlink(const char* target, const char* link_path)
{
    if (!m_mounted || m_read_only)
    {
        return m_read_only ? k_fs_err_read_only : k_fs_err_not_mounted;
    }
    if (target == nullptr || target[0] == '\0' || require_absolute_path(link_path) != k_fs_ok)
    {
        return k_fs_err_invalid;
    }

    const std::uint32_t target_len = static_cast<std::uint32_t>(std::strlen(target));
    if (target_len == 0 || target_len >= k_max_path_len)
    {
        return k_fs_err_invalid;
    }

    std::uint32_t parent = 0;
    char name[k_max_path_len]{};
    const std::int32_t pn = parent_and_name(link_path, parent, name);
    if (pn != k_fs_ok)
    {
        return pn;
    }

    catalog_lookup_result existing{};
    if (m_catalog.lookup(parent, name, existing) == k_fs_ok)
    {
        return k_fs_err_exists;
    }

    std::uint32_t file_id = 0;
    const std::int32_t aid = allocate_catalog_id(file_id);
    if (aid != k_fs_ok)
    {
        return aid;
    }
    catalog_file_record fr{};
    fr.file_id = file_id;
    fr.create_date = mac_time::now();
    fr.content_mod_date = fr.create_date;
    fr.attribute_mod_date = fr.create_date;
    fr.access_date = fr.create_date;
    fr.text_encoding = k_text_encoding_mac_unicode;
    fr.permissions = default_symlink_bsd_info();
    set_finder_file_type_creator(fr.user_info, k_sym_link_file_type, k_sym_link_creator);

    const std::int32_t jb = m_journal.begin();
    if (jb != k_fs_ok)
    {
        return jb;
    }
    const std::int32_t cf = m_catalog.create_file_record(parent, name, fr);
    if (cf != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return cf;
    }
    const std::int32_t wt = write_target_fork(parent, name, file_id, target, target_len);
    if (wt != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return wt;
    }
    ++m_vh.file_count;
    const std::int32_t af = m_alloc.flush();
    if (af != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return af;
    }
    const std::int32_t wh = write_volume_header();
    if (wh != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return wh;
    }
    return m_journal.commit();
}

std::int32_t hfs_plus_volume::readlink(const char* path, char* buf, std::uint32_t buf_size)
{
    if (!m_mounted)
    {
        return k_fs_err_not_mounted;
    }
    if (require_absolute_path(path) != k_fs_ok)
    {
        return k_fs_err_invalid;
    }

    std::uint32_t parent = 0;
    char name[k_max_path_len]{};
    catalog_file_record fr{};
    const std::int32_t lf = load_file_at_path(path, parent, name, fr);
    if (lf != k_fs_ok)
    {
        return lf;
    }
    if (!is_sym_link_mode(fr.permissions.file_mode))
    {
        return k_fs_err_invalid;
    }

    const std::uint32_t need = static_cast<std::uint32_t>(fr.data_fork.logical_size);
    if (buf_size == 0 || buf == nullptr)
    {
        return static_cast<std::int32_t>(need);
    }
    if (buf_size < need)
    {
        return k_fs_err_invalid;
    }
    const std::int32_t rr =
        m_extent_map.read_fork_data(m_io, fr.data_fork, fr.file_id, k_fork_type_data, 0,
                                    reinterpret_cast<std::uint8_t*>(buf), need);
    if (rr != k_fs_ok)
    {
        return rr;
    }
    if (need < buf_size)
    {
        buf[need] = '\0';
    }
    return static_cast<std::int32_t>(need);
}

std::int32_t hfs_plus_volume::link(const char* existing_path, const char* new_path)
{
    if (!m_mounted || m_read_only)
    {
        return m_read_only ? k_fs_err_read_only : k_fs_err_not_mounted;
    }
    if (require_absolute_path(existing_path) != k_fs_ok ||
        require_absolute_path(new_path) != k_fs_ok)
    {
        return k_fs_err_invalid;
    }

    std::uint32_t old_parent = 0;
    char old_name[k_max_path_len]{};
    catalog_file_record old_fr{};
    const std::int32_t lf = load_file_at_path(existing_path, old_parent, old_name, old_fr);
    if (lf != k_fs_ok)
    {
        return lf;
    }
    if (is_sym_link_mode(old_fr.permissions.file_mode))
    {
        return k_fs_err_invalid;
    }
    // link() moves the source's catalog entry into the Private Data
    // folder (or bumps an existing inode's link count) -- exactly the
    // kind of catalog-identity change remove() also guards against
    // racing with an open, dirty open_slot that still targets the old
    // (parent, name) and would splice a stale write into the wrong
    // record on close().
    // link() moves the source's catalog entry into the Private Data
    // folder (or bumps an existing inode's link count) -- exactly the
    // kind of catalog-identity change remove() also guards against
    // racing with an open, dirty open_slot that still targets the old
    // (parent, name) and would splice a stale write into the wrong
    // record on close().
    if (is_file_open(old_fr.file_id, old_parent, old_name))
    {
        return k_fs_err_busy;
    }

    std::uint32_t new_parent = 0;
    char new_name[k_max_path_len]{};
    const std::int32_t np = parent_and_name(new_path, new_parent, new_name);
    if (np != k_fs_ok)
    {
        return np;
    }
    catalog_lookup_result clash{};
    if (m_catalog.lookup(new_parent, new_name, clash) == k_fs_ok)
    {
        return k_fs_err_exists;
    }

    const std::int32_t jb = m_journal.begin();
    if (jb != k_fs_ok)
    {
        return jb;
    }

    std::uint32_t private_cnid = 0;
    std::uint32_t link_ref = 0;
    std::uint32_t inode_parent = 0;
    char inode_name[k_max_path_len]{};
    catalog_file_record inode_fr{};
    std::uint32_t first_link_cnid = old_fr.file_id;

    if (is_hard_link_file(old_fr.user_info))
    {
        const std::int32_t rh =
            resolve_hard_link_target(old_fr, inode_fr, inode_parent, inode_name);
        if (rh != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return rh;
        }
        link_ref = old_fr.permissions.special;
        private_cnid = inode_parent;
        inode_fr.permissions.special += 1;
        inode_fr.attribute_mod_date = mac_time::now();
        const std::int32_t ui = m_catalog.update_file_record(inode_parent, inode_name, inode_fr);
        if (ui != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return ui;
        }
    }
    else
    {
        const std::int32_t ep = ensure_private_data_folder(private_cnid);
        if (ep != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return ep;
        }

        // Move the original into Private Data as iNodeN (keeps CNID + extents).
        link_ref = old_fr.file_id;
        if (link_ref < k_min_link_reference)
        {
            link_ref = k_min_link_reference + old_fr.file_id;
        }

        inode_name[0] = 'i';
        inode_name[1] = 'N';
        inode_name[2] = 'o';
        inode_name[3] = 'd';
        inode_name[4] = 'e';
        std::uint32_t dlen = 0;
        append_u32_dec(inode_name + 5, k_max_path_len - 5, link_ref, dlen);

        const std::int32_t rn = m_catalog.rename(old_parent, old_name, private_cnid, inode_name);
        if (rn != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return rn;
        }
        inode_parent = private_cnid;

        catalog_lookup_result inode_lr{};
        const std::int32_t il = m_catalog.lookup(private_cnid, inode_name, inode_lr);
        if (il != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return il;
        }
        const std::int32_t idr =
            catalog::decode_file_record(inode_lr.record_buf, inode_lr.record_len, inode_fr);
        if (idr != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return idr;
        }
        inode_fr.permissions.special = 2;
        inode_fr.flags |= k_catalog_has_link_chain_mask | k_catalog_has_attributes_mask;
        inode_fr.attribute_mod_date = mac_time::now();
        const std::int32_t ui = m_catalog.update_file_record(private_cnid, inode_name, inode_fr);
        if (ui != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return ui;
        }

        std::uint32_t first_link_id = 0;
        const std::int32_t aid = allocate_catalog_id(first_link_id);
        if (aid != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return aid;
        }
        catalog_file_record first_link{};
        const std::int32_t first_made =
            make_hard_link_record(first_link, first_link_id, link_ref, old_fr.create_date);
        if (first_made != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The record error is returned.
            }
            return first_made;
        }
        first_link.permissions.owner_id = old_fr.permissions.owner_id;
        first_link.permissions.group_id = old_fr.permissions.group_id;
        const std::int32_t cf = m_catalog.create_file_record(old_parent, old_name, first_link);
        if (cf != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return cf;
        }
        ++m_vh.file_count;
        first_link_cnid = first_link_id;

        char first_ascii[16]{};
        std::uint32_t flen = 0;
        append_u32_dec(first_ascii, sizeof(first_ascii), first_link_cnid, flen);
        const std::int32_t sx =
            m_attributes.set(inode_fr.file_id, k_first_link_xattr_name,
                             reinterpret_cast<const std::uint8_t*>(first_ascii), flen);
        if (sx != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return sx;
        }
    }

    std::uint32_t new_id = 0;
    const std::int32_t aid2 = allocate_catalog_id(new_id);
    if (aid2 != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return aid2;
    }
    catalog_file_record new_link{};
    const std::int32_t new_made =
        make_hard_link_record(new_link, new_id, link_ref, mac_time::now());
    if (new_made != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The record error is returned.
        }
        return new_made;
    }
    const std::int32_t cn = m_catalog.create_file_record(new_parent, new_name, new_link);
    if (cn != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return cn;
    }
    ++m_vh.file_count;

    const std::int32_t af = m_alloc.flush();
    if (af != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return af;
    }
    const std::int32_t wh = write_volume_header();
    if (wh != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return wh;
    }
    return m_journal.commit();
}

std::int32_t hfs_plus_volume::chmod(const char* path, std::uint16_t mode)
{
    return update_permissions_at_path(path, true, mode, false, 0, 0);
}

std::int32_t hfs_plus_volume::chown(const char* path, std::uint32_t uid, std::uint32_t gid)
{
    return update_permissions_at_path(path, false, 0, true, uid, gid);
}

// ── queries ──────────────────────────────────────────────────
std::int32_t hfs_plus_volume::spare_block(std::uint32_t abn)
{
    if (!m_mounted || m_read_only)
    {
        return m_read_only ? k_fs_err_read_only : k_fs_err_not_mounted;
    }
    if (abn == 0 || abn >= m_vh.total_blocks - 1 || abn < first_user_abn())
    {
        return k_fs_err_invalid;
    }
    if (m_alloc.is_used(abn))
    {
        return k_fs_err_invalid;
    }

    const std::int32_t jb = m_journal.begin();
    if (jb != k_fs_ok)
    {
        return jb;
    }

    const std::int32_t sr = m_alloc.set_range(abn, 1);
    if (sr != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return sr;
    }
    if (m_vh.free_blocks > 0)
    {
        --m_vh.free_blocks;
    }

    const std::int32_t be = m_extent_map.add_bad_block_extent(abn, 1);
    if (be != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return be;
    }

    m_vh.attributes |= k_attr_spared_blocks;
    const std::int32_t af = m_alloc.flush();
    if (af != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return af;
    }
    const std::int32_t wh = write_volume_header();
    if (wh != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return wh;
    }
    const std::int32_t wah = write_alternate_volume_header();
    if (wah != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return wah;
    }
    return m_journal.commit();
}

std::int32_t hfs_plus_volume::volume_name(char* out, std::uint32_t out_max)
{
    if (out == nullptr || out_max == 0 || !m_mounted)
    {
        return k_fs_err_invalid;
    }

    catalog_thread_record tr{};
    const std::int32_t lk = m_catalog.lookup_thread(k_cn_root_folder, tr);
    if (lk != k_fs_ok)
    {
        return lk;
    }

    return unicode_converter::utf16_be_to_utf8(tr.name_be.data(), tr.name_len, out, out_max);
}

std::uint32_t hfs_plus_volume::first_user_abn() const
{
    std::uint32_t end = 1;
    const std::uint32_t a = fork_end_abn(m_vh.allocation_file);
    const std::uint32_t e = fork_end_abn(m_vh.extents_file);
    const std::uint32_t c = fork_end_abn(m_vh.catalog_file);
    const std::uint32_t s = fork_end_abn(m_vh.startup_file);
    const std::uint32_t t = fork_end_abn(m_vh.attributes_file);
    if (a > end)
    {
        end = a;
    }
    if (e > end)
    {
        end = e;
    }
    if (c > end)
    {
        end = c;
    }
    if (s > end)
    {
        end = s;
    }
    if (t > end)
    {
        end = t;
    }
    // Contiguous Apple journal layout: JIB at journal_info_block, then
    // k_format_journal_blocks of JNLx buffer (reserved in the bitmap).
    if (m_vh.journal_info_block != 0)
    {
        const std::uint32_t j_end = m_vh.journal_info_block + 1 + k_format_journal_blocks;
        if (j_end > end)
        {
            end = j_end;
        }
    }
    return end;
}

std::int32_t hfs_plus_volume::record_hot_file_access(std::uint32_t cnid, std::uint8_t fork_type)
{
    if (m_read_only)
    {
        return k_fs_err_read_only;
    }
    if (!m_hot_files_bound || cnid < k_cn_first_user || cnid == m_hot_files_cnid)
    {
        return k_fs_err_invalid;
    }

    const std::int32_t jb = m_journal.begin();
    if (jb != k_fs_ok)
    {
        return jb;
    }

    b_tree hot_tree{};
    hot_tree.bind(&m_io, &m_hot_files_fork, m_arena->hot_files_node_buf.data());
    hot_tree.set_journal(&m_journal);
    bt_header hh{};
    const std::int32_t rh = hot_tree.read_header(hh);
    if (rh != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return rh;
    }

    std::uint8_t thread_key[k_hot_file_key_length]{};
    encode_hot_file_key(fork_type, k_hot_file_lookup_tag, cnid, thread_key);
    std::uint32_t node_num = 0;
    std::uint16_t rec_idx = 0;
    bool found = false;
    const std::int32_t sr = hot_tree.search(thread_key, k_hot_file_key_length, hot_file_key_compare,
                                            nullptr, node_num, rec_idx, found);
    if (sr != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return sr;
    }
    if (found)
    {
        // Re-access: bump temperature (remove old hot key, insert new, update thread).
        std::uint16_t data_len = 0;
        const std::uint8_t* data = hot_tree.record_data(rec_idx, data_len);
        if (data == nullptr || data_len < 4)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return k_fs_err_corrupt;
        }
        std::uint32_t temp = load_be32(data);
        if (temp < 0xFFFFFFFEu)
        {
            ++temp;
        }
        std::uint8_t old_hot_key[k_hot_file_key_length]{};
        encode_hot_file_key(fork_type, load_be32(data), cnid, old_hot_key);
        const std::int32_t removed =
            hot_tree.remove(old_hot_key, k_hot_file_key_length, hot_file_key_compare, nullptr);
        if (removed != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return removed;
        }

        std::uint8_t temp_be[4]{};
        store_be32(temp_be, temp);
        std::uint8_t hot_key[k_hot_file_key_length]{};
        encode_hot_file_key(fork_type, temp, cnid, hot_key);
        const std::int32_t ih = hot_tree.insert(hot_key, k_hot_file_key_length, temp_be, 4,
                                                hot_file_key_compare, nullptr);
        if (ih != k_fs_ok && ih != k_fs_err_exists)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return ih;
        }
        const std::int32_t rp = hot_tree.replace_record_data(
            thread_key, k_hot_file_key_length, temp_be, 4, hot_file_key_compare, nullptr);
        if (rp != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return rp;
        }
        return m_journal.commit();
    }

    std::uint8_t temp_be[4]{};
    store_be32(temp_be, k_hot_file_min_temperature);
    const std::int32_t it = hot_tree.insert(thread_key, k_hot_file_key_length, temp_be, 4,
                                            hot_file_key_compare, nullptr);
    if (it != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return it;
    }
    std::uint8_t hot_key[k_hot_file_key_length]{};
    encode_hot_file_key(fork_type, k_hot_file_min_temperature, cnid, hot_key);
    const std::int32_t ih =
        hot_tree.insert(hot_key, k_hot_file_key_length, temp_be, 4, hot_file_key_compare, nullptr);
    if (ih != k_fs_ok && ih != k_fs_err_exists)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return ih;
    }
    return m_journal.commit();
}

// ── helpers ──────────────────────────────────────────────────
std::int32_t hfs_plus_volume::read_volume_header()
{
    const std::int32_t rc =
        m_io.read_bytes(k_volume_header_offset, m_block_scratch.data(), k_volume_header_size);
    if (rc != k_fs_ok)
    {
        return rc;
    }

    if (!decode_volume_header(m_block_scratch.data(), m_vh))
    {
        return k_fs_err_corrupt;
    }
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::write_volume_header()
{
    m_vh.modify_date = mac_time::now();
    return persist_volume_header_at(k_volume_header_offset);
}

std::int32_t hfs_plus_volume::write_alternate_volume_header()
{
    // TN1150: the alternate volume header starts 1024 bytes before the end
    // of the volume, leaving the final 512 bytes reserved.
    const std::uint64_t vol_bytes = static_cast<std::uint64_t>(m_vh.total_blocks) * m_vh.block_size;
    if (vol_bytes < k_volume_header_offset + k_volume_header_size)
    {
        return k_fs_err_invalid;
    }
    const std::uint64_t alt_off = vol_bytes - k_alternate_volume_header_offset;
    return persist_volume_header_at(alt_off);
}

std::int32_t hfs_plus_volume::init_modules()
{
    m_alloc.bind(&m_io, &m_vh.allocation_file, m_vh.total_blocks);
    m_catalog_tree.bind(&m_io, &m_vh.catalog_file, m_catalog_node_buf.data());
    m_extents_tree.bind(&m_io, &m_vh.extents_file, m_extents_node_buf.data());
    m_extent_map.bind_overflow_tree(&m_extents_tree);
    m_attributes.bind(nullptr);

    bt_header ch{};
    const std::int32_t cr = m_catalog_tree.read_header(ch);
    if (cr != k_fs_ok)
    {
        return cr;
    }

    bt_header eh{};
    const std::int32_t er = m_extents_tree.read_header(eh);
    if (er != k_fs_ok)
    {
        return er;
    }

    if (m_vh.attributes_file.total_blocks > 0)
    {
        m_attributes_tree.bind(&m_io, &m_vh.attributes_file, m_attributes_node_buf.data());
        bt_header ah{};
        const std::int32_t atr = m_attributes_tree.read_header(ah);
        if (atr != k_fs_ok)
        {
            return atr;
        }
        m_attributes.bind(&m_attributes_tree);
    }

    // Honor on-disk compare type even if signature is still H+ (Mac quirks).
    const bool case_sensitive =
        (m_vh.signature == k_sig_hfs_x) ||
        (ch.key_compare_type == static_cast<std::uint8_t>(k_hfs_plus_binary_key));
    m_catalog.bind(&m_catalog_tree, case_sensitive);

    const std::int32_t jr = bind_journal();
    if (jr != k_fs_ok)
    {
        return jr;
    }
    m_catalog_tree.set_journal(&m_journal);
    m_extents_tree.set_journal(&m_journal);
    m_attributes_tree.set_journal(&m_journal);
    m_alloc.set_journal(&m_journal);
    m_catalog_tree.set_extend_handler(&hfs_plus_volume::extend_catalog_handler, this);
    m_extents_tree.set_extend_handler(&hfs_plus_volume::extend_extents_handler, this);
    m_attributes_tree.set_extend_handler(&hfs_plus_volume::extend_attributes_handler, this);

    const std::int32_t ar = m_alloc.load();
    if (ar != k_fs_ok)
    {
        return ar;
    }

    const std::int32_t jr2 = m_journal.replay();
    if (jr2 != k_fs_ok)
    {
        // Dirty Apple journal we cannot replay: mount read-only rather than
        // refuse the volume. JNL2 replay failures remain hard errors.
        if (m_journal.mode() == journal_mode::apple)
        {
            m_read_only = true;
            return k_fs_ok;
        }
        return jr2;
    }
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::bind_journal()
{
    // Prefer Apple journal when the volume header says journaled.
    if ((m_vh.attributes & k_attr_journaled) != 0)
    {
        if (m_vh.journal_info_block == 0 || m_vh.journal_info_block >= m_vh.total_blocks)
        {
            return k_fs_err_corrupt;
        }

        const std::int32_t ri =
            m_io.read_block(m_vh.journal_info_block, m_block_scratch.data(), m_io.block_size());
        if (ri != k_fs_ok)
        {
            return ri;
        }

        const std::uint32_t flags = load_be32(m_block_scratch.data() + k_jib_flags_offset);
        if ((flags & k_ji_journal_in_fs_mask) == 0)
        {
            // External journal: cannot bind; leave disabled (mount may go RO).
            m_journal.bind(&m_io, 0, m_journal_staging.data(), 0, 0);
            return k_fs_ok;
        }

        const std::uint64_t offset = load_be64(m_block_scratch.data() + k_jib_offset_offset);
        const std::uint64_t size = load_be64(m_block_scratch.data() + k_jib_size_offset);
        const std::uint64_t vol_bytes =
            static_cast<std::uint64_t>(m_vh.total_blocks) * m_vh.block_size;
        // Hostile JIBs can claim an offset/size that wraps past the
        // volume end (or wraps uint64 entirely). Binding that would let
        // journal I/O land on the volume header / catalog via wrap.
        if (size < (k_apple_jnl_hdr_size + k_apple_blhdr_size + k_sector_size) ||
            offset > vol_bytes || size > vol_bytes - offset)
        {
            return k_fs_err_corrupt;
        }
        m_journal.bind_apple(&m_io, m_vh.journal_info_block, m_journal_staging.data(), offset,
                             size);
        return k_fs_ok;
    }

    // Legacy ms-os JNL2 in startup_file (pre-M14 formats). Disabled when the
    // Apple journal is present or the startup fork has no JNL2 magic.
    const std::uint32_t info_abn = m_vh.startup_file.extents[0].start_block;
    const std::uint32_t blocks = m_vh.startup_file.extents[0].block_count;
    // `info_abn + blocks` would overflow in uint32_t arithmetic for a
    // corrupted/crafted info_abn near UINT32_MAX, wrapping past the
    // total_blocks check and binding the journal to a wildly
    // out-of-range block. Compare via subtraction instead.
    if (info_abn == 0 || blocks < 2 || blocks > m_vh.total_blocks ||
        info_abn > m_vh.total_blocks - blocks)
    {
        m_journal.bind(&m_io, 0, m_journal_staging.data(), 0, 0);
        return k_fs_ok;
    }

    m_journal.bind(&m_io, info_abn, m_journal_staging.data(), info_abn + 1, blocks - 1);
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::set_clean_flag(bool clean)
{
    if (m_read_only)
    {
        return k_fs_ok;
    }

    const std::uint32_t before = m_vh.attributes;
    if (clean)
    {
        m_vh.attributes |= k_attr_unmounted;
    }
    else
    {
        m_vh.attributes &= ~k_attr_unmounted;
    }

    if (m_vh.attributes == before)
    {
        return k_fs_ok;
    }

    const std::int32_t wh = write_volume_header();
    if (wh != k_fs_ok)
    {
        return wh;
    }
    return write_alternate_volume_header();
}

std::int32_t hfs_plus_volume::detect_and_unwrap_hfs_wrapper()
{
    // Probe absolute disk offset 1024 (ignore any prior unwrap offset).
    m_io.bind(m_dev, k_default_block_size, 0);

    std::array<std::uint8_t, k_sector_size> probe{};
    const std::int32_t rr = m_io.read_bytes(k_volume_header_offset, probe.data(), k_sector_size);
    if (rr != k_fs_ok)
    {
        return rr;
    }

    const std::uint16_t sig = load_be16(probe.data() + k_mdb_sig_offset);
    if (sig == k_sig_hfs_plus || sig == k_sig_hfs_x)
    {
        // Native HFS+/HFSX volume header at the usual offset.
        return k_fs_ok;
    }
    if (sig != k_sig_hfs_mdb)
    {
        return k_fs_err_corrupt;
    }

    const std::uint16_t embed_sig = load_be16(probe.data() + k_mdb_embed_sig_offset);
    if (embed_sig != k_sig_hfs_plus && embed_sig != k_sig_hfs_x)
    {
        return k_fs_err_corrupt;
    }

    const std::uint32_t al_blk_siz = load_be32(probe.data() + k_mdb_al_blk_siz_offset);
    const std::uint16_t al_bl_st = load_be16(probe.data() + k_mdb_al_bl_st_offset);
    const std::uint16_t embed_start = load_be16(probe.data() + k_mdb_embed_extent_offset);
    if (al_blk_siz == 0 || (al_blk_siz % k_sector_size) != 0)
    {
        return k_fs_err_corrupt;
    }

    const std::uint64_t embed_byte_offset = static_cast<std::uint64_t>(al_bl_st) * k_sector_size +
                                            static_cast<std::uint64_t>(embed_start) * al_blk_siz;
    m_io.bind(m_dev, k_default_block_size, embed_byte_offset);
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::allocate_catalog_id(std::uint32_t& out_id)
{
    // TN1150: wrap sets k_attr_catalog_node_ids_reused; when set, skip in-use CNIDs.
    constexpr std::uint32_t k_max_attempts = 1024u * 1024u;
    for (std::uint32_t attempt = 0; attempt < k_max_attempts; ++attempt)
    {
        if (m_vh.next_catalog_id < k_cn_first_user)
        {
            m_vh.attributes |= k_attr_catalog_node_ids_reused;
            m_vh.next_catalog_id = k_cn_first_user;
        }

        const std::uint32_t candidate = m_vh.next_catalog_id;
        if (m_vh.next_catalog_id == 0xFFFFFFFFu)
        {
            m_vh.next_catalog_id = 0;
        }
        else
        {
            ++m_vh.next_catalog_id;
        }
        if (m_vh.next_catalog_id < k_cn_first_user)
        {
            m_vh.attributes |= k_attr_catalog_node_ids_reused;
            m_vh.next_catalog_id = k_cn_first_user;
        }

        if ((m_vh.attributes & k_attr_catalog_node_ids_reused) == 0)
        {
            out_id = candidate;
            return k_fs_ok;
        }

        catalog_thread_record tr{};
        const std::int32_t lt = m_catalog.lookup_thread(candidate, tr);
        if (lt == k_fs_err_not_found)
        {
            out_id = candidate;
            return k_fs_ok;
        }
        if (lt != k_fs_ok)
        {
            return lt;
        }
    }
    return k_fs_err_no_space;
}

std::int32_t hfs_plus_volume::allocate_blocks(std::uint32_t count, std::uint32_t hint,
                                              std::uint32_t& start)
{
    const std::int32_t ff = m_alloc.find_free(count, hint, start);
    if (ff != k_fs_ok)
    {
        return ff;
    }
    // Never hand out metadata ABNs even if the bitmap is wrong — that overwrites
    // catalog/extents and remounts as Corrupt.
    if (start < first_user_abn() || start + count < start || start + count > m_vh.total_blocks)
    {
        return k_fs_err_corrupt;
    }
    const std::int32_t sr = m_alloc.set_range(start, count);
    if (sr != k_fs_ok)
    {
        return sr;
    }

    if (m_vh.free_blocks >= count)
    {
        m_vh.free_blocks -= count;
    }
    return k_fs_ok;
}

void hfs_plus_volume::refresh_metadata_zone_end()
{
    const std::uint32_t meta_end = first_user_abn();
    const std::uint64_t vol_bytes = static_cast<std::uint64_t>(m_vh.total_blocks) * m_vh.block_size;
    const std::uint64_t alloc_bytes =
        static_cast<std::uint64_t>(m_vh.allocation_file.total_blocks) * m_vh.block_size;
    const std::uint64_t zone_bytes = alloc_bytes + metadata_zone_extra_bytes(vol_bytes);
    std::uint32_t zone_blocks =
        static_cast<std::uint32_t>((zone_bytes + m_vh.block_size - 1) / m_vh.block_size);

    // Clamp so small host-test volumes still keep user space; zone always
    // covers the packed metadata forks.
    const std::uint32_t max_zone = (m_vh.total_blocks > 4) ? (m_vh.total_blocks / 2u) : meta_end;
    if (zone_blocks > max_zone)
    {
        zone_blocks = max_zone;
    }
    if (zone_blocks < meta_end)
    {
        zone_blocks = meta_end;
    }
    // Leave the final ABN for the alternate VH.
    if (zone_blocks >= m_vh.total_blocks)
    {
        zone_blocks = (m_vh.total_blocks > 1) ? (m_vh.total_blocks - 1) : meta_end;
    }
    m_metadata_zone_end = zone_blocks;
}

std::int32_t hfs_plus_volume::free_inline_fork_extents(const fork_data& fork)
{
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        if (fork.extents[i].block_count == 0)
        {
            continue;
        }
        if (fork.extents[i].start_block < first_user_abn())
        {
            return k_fs_err_corrupt;
        }
        const std::int32_t cr =
            m_alloc.clear_range(fork.extents[i].start_block, fork.extents[i].block_count);
        if (cr != k_fs_ok)
        {
            return cr;
        }
        m_vh.free_blocks += fork.extents[i].block_count;
    }
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::free_fork_extents(std::uint32_t cnid, std::uint8_t fork_type,
                                                const fork_data& fork)
{
    const std::int32_t fi = free_inline_fork_extents(fork);
    if (fi != k_fs_ok)
    {
        return fi;
    }

    struct ctx
    {
        hfs_plus_volume* vol;
        std::int32_t rc;
    } walk{this, k_fs_ok};

    const auto visit = [](std::uint32_t start_abn, std::uint32_t block_count, void* vctx) -> bool
    {
        ctx* c = static_cast<ctx*>(vctx);
        if (start_abn < c->vol->first_user_abn())
        {
            c->rc = k_fs_err_corrupt;
            return false;
        }
        const std::int32_t cr = c->vol->m_alloc.clear_range(start_abn, block_count);
        if (cr != k_fs_ok)
        {
            c->rc = cr;
            return false;
        }
        c->vol->m_vh.free_blocks += block_count;
        return true;
    };

    const std::int32_t fo = m_extent_map.for_each_overflow_extent(cnid, fork_type, visit, &walk);
    if (walk.rc != k_fs_ok)
    {
        return walk.rc;
    }
    if (fo != k_fs_ok)
    {
        return fo;
    }
    return m_extent_map.remove_overflow_for_file(cnid, fork_type);
}

std::int32_t hfs_plus_volume::grow_fork(fork_data& fork, std::uint32_t cnid, std::uint8_t fork_type,
                                        std::uint64_t new_logical_size)
{
    const std::uint32_t block_size = m_io.block_size();
    const std::uint32_t need_blocks =
        static_cast<std::uint32_t>((new_logical_size + block_size - 1) / block_size);
    if (need_blocks <= fork.total_blocks)
    {
        fork.logical_size = new_logical_size;
        return k_fs_ok;
    }

    const std::uint32_t extra_needed = need_blocks - fork.total_blocks;
    const std::uint32_t clump_bytes =
        (fork_type == k_fork_type_resource) ? m_vh.rsrc_clump_size : m_vh.data_clump_size;
    std::uint32_t clump_blocks = clump_bytes / block_size;
    if (clump_blocks == 0)
    {
        clump_blocks = 1;
    }

    // Grow by whole clumps only once the fork is already clump-sized. Small
    // files then grow exactly, which matters on the 1 MiB class of media
    // where a 256 KiB clump per file exhausts the volume after a handful of
    // creates. Sequential growth is contiguous, so append_extent coalesces it
    // into a single extent either way.
    std::uint32_t extra = extra_needed;
    if (fork.total_blocks >= clump_blocks && extra < clump_blocks)
    {
        extra = clump_blocks;
    }

    if (m_vh.free_blocks < extra_needed)
    {
        return k_fs_err_disk_full;
    }

    std::uint32_t start = 0;
    const bool metadata_cnid = cnid == k_cn_extents_file || cnid == k_cn_catalog_file ||
                               cnid == k_cn_allocation_file || cnid == k_cn_startup_file ||
                               cnid == k_cn_attributes_file || cnid == k_cn_bad_block_file;
    const std::uint32_t hint = metadata_cnid ? first_user_abn() : m_vh.next_allocation;
    const std::uint32_t next_alloc_snap = m_vh.next_allocation;
    std::int32_t al = allocate_blocks(extra, hint, start);
    if (al != k_fs_ok && extra != extra_needed)
    {
        // Fall back to exact need if a full clump is unavailable.
        extra = extra_needed;
        al = allocate_blocks(extra, hint, start);
    }

    if (al == k_fs_ok)
    {
        if (!metadata_cnid)
        {
            m_vh.next_allocation = start + extra;
            if (m_vh.next_allocation < m_metadata_zone_end)
            {
                m_vh.next_allocation = m_metadata_zone_end;
            }
        }

        const std::int32_t ae =
            m_extent_map.append_extent_for_file(fork, cnid, fork_type, start, extra);
        if (ae != k_fs_ok)
        {
            if (m_alloc.clear_range(start, extra) == k_fs_ok)
            {
                m_vh.free_blocks += extra;
            }
            m_vh.next_allocation = next_alloc_snap;
            return ae;
        }

        // free_blocks already adjusted in allocate_blocks().
        fork.logical_size = new_logical_size;
        return k_fs_ok;
    }

    if (al != k_fs_err_disk_full)
    {
        return al;
    }

    // Fragmented volume: no single contiguous run satisfies extra_needed, so allocate across
    // multiple extents (inline + overflow) in a bounded loop.
    const fork_data fork_snap = fork;
    const std::uint32_t orig_total_blocks = fork.total_blocks;
    const std::uint32_t free_snap = m_vh.free_blocks;
    const std::uint32_t min_abn = first_user_abn();

    auto rollback_fragmented = [&]()
    {
        // Clear any blocks appended beyond orig_total_blocks so unjournaled callers also stay
        // clean.
        std::uint32_t seen = 0;
        for (std::uint32_t i = 0; i < 8; ++i)
        {
            const extent& e = fork.extents[i];
            if (e.block_count == 0)
            {
                break;
            }
            if (seen >= orig_total_blocks)
            {
                (void)m_alloc.clear_range(e.start_block, e.block_count);
            }
            else if (seen + e.block_count > orig_total_blocks)
            {
                const std::uint32_t keep = orig_total_blocks - seen;
                (void)m_alloc.clear_range(e.start_block + keep, e.block_count - keep);
            }
            seen += e.block_count;
        }
        if (fork.total_blocks > seen)
        {
            const auto free_cb = [](std::uint32_t start_abn, std::uint32_t block_count,
                                    void* vctx) -> bool
            {
                auto* self = static_cast<hfs_plus_volume*>(vctx);
                (void)self->m_alloc.clear_range(start_abn, block_count);
                return true;
            };
            if (orig_total_blocks > seen)
            {
                (void)m_extent_map.truncate_overflow(cnid, fork_type, orig_total_blocks, free_cb,
                                                     this);
            }
            else
            {
                (void)m_extent_map.for_each_overflow_extent(cnid, fork_type, free_cb, this);
                (void)m_extent_map.remove_overflow_for_file(cnid, fork_type);
            }
        }
        fork = fork_snap;
        m_vh.free_blocks = free_snap;
        m_vh.next_allocation = next_alloc_snap;
    };

    std::uint32_t remaining = extra_needed;
    std::uint32_t cur_hint = hint;
    while (remaining > 0)
    {
        std::uint32_t run_start = 0;
        std::uint32_t run_count = 0;
        const std::int32_t fp =
            m_alloc.find_free_partial(remaining, cur_hint, run_start, run_count);
        if (fp != k_fs_ok)
        {
            rollback_fragmented();
            return fp;
        }
        if (run_start < min_abn || run_start + run_count < run_start ||
            run_start + run_count > m_vh.total_blocks)
        {
            rollback_fragmented();
            return k_fs_err_corrupt;
        }
        const std::int32_t sr = m_alloc.set_range(run_start, run_count);
        if (sr != k_fs_ok)
        {
            rollback_fragmented();
            return sr;
        }
        if (m_vh.free_blocks >= run_count)
        {
            m_vh.free_blocks -= run_count;
        }

        const std::int32_t ae =
            m_extent_map.append_extent_for_file(fork, cnid, fork_type, run_start, run_count);
        if (ae != k_fs_ok)
        {
            if (m_alloc.clear_range(run_start, run_count) == k_fs_ok)
            {
                m_vh.free_blocks += run_count;
            }
            rollback_fragmented();
            return ae;
        }

        remaining -= run_count;
        cur_hint = run_start + run_count;
        if (!metadata_cnid)
        {
            m_vh.next_allocation = cur_hint;
            if (m_vh.next_allocation < m_metadata_zone_end)
            {
                m_vh.next_allocation = m_metadata_zone_end;
            }
        }
    }

    fork.logical_size = new_logical_size;
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::extend_b_tree_fork(fork_data& fork, std::uint32_t cnid,
                                                 std::uint32_t add_nodes, std::uint16_t node_size)
{
    if (add_nodes == 0 || node_size == 0)
    {
        return k_fs_err_invalid;
    }

    const std::uint32_t current_nodes = static_cast<std::uint32_t>(fork.logical_size / node_size);
    const std::uint64_t need_bytes =
        static_cast<std::uint64_t>(current_nodes + add_nodes) * node_size;
    return grow_fork(fork, cnid, k_fork_type_data, need_bytes);
}

std::int32_t hfs_plus_volume::extend_catalog_handler(void* ctx, std::uint32_t add_nodes)
{
    hfs_plus_volume* self = static_cast<hfs_plus_volume*>(ctx);
    return self->extend_b_tree_fork(self->m_vh.catalog_file, k_cn_catalog_file, add_nodes,
                                    k_catalog_node_size);
}

std::int32_t hfs_plus_volume::extend_extents_handler(void* ctx, std::uint32_t add_nodes)
{
    hfs_plus_volume* self = static_cast<hfs_plus_volume*>(ctx);
    return self->extend_b_tree_fork(self->m_vh.extents_file, k_cn_extents_file, add_nodes,
                                    k_catalog_node_size);
}

std::int32_t hfs_plus_volume::extend_attributes_handler(void* ctx, std::uint32_t add_nodes)
{
    hfs_plus_volume* self = static_cast<hfs_plus_volume*>(ctx);
    return self->extend_b_tree_fork(self->m_vh.attributes_file, k_cn_attributes_file, add_nodes,
                                    k_catalog_node_size);
}

std::int32_t hfs_plus_volume::persist_volume_header_at(std::uint64_t byte_offset)
{
    if (m_journal.enabled() && m_journal.in_transaction())
    {
        const std::uint32_t bs = m_io.block_size();
        if (bs == 0 || bs > k_max_allocation_block_size)
        {
            return k_fs_err_corrupt;
        }
        const std::uint32_t abn = static_cast<std::uint32_t>(byte_offset / bs);
        const std::uint32_t off_in_block = static_cast<std::uint32_t>(byte_offset % bs);
        if (off_in_block + k_volume_header_size > bs)
        {
            return k_fs_err_corrupt;
        }

        const std::int32_t rr = m_io.read_block(abn, m_block_scratch.data(), bs);
        if (rr != k_fs_ok)
        {
            return rr;
        }
        encode_volume_header(m_block_scratch.data() + off_in_block, m_vh);
        const std::int32_t lr = m_journal.log_block(abn, m_block_scratch.data(), bs);
        if (lr != k_fs_ok)
        {
            return lr;
        }
        // Home write deferred until Journal::commit() applies logged blocks.
        return k_fs_ok;
    }

    encode_volume_header(m_block_scratch.data(), m_vh);
    return m_io.write_bytes(byte_offset, m_block_scratch.data(), k_volume_header_size);
}

std::int32_t hfs_plus_volume::resolve_xattr_cnid(const char* path, std::uint32_t& out_cnid)
{
    out_cnid = 0;
    if (!m_mounted)
    {
        return k_fs_err_not_mounted;
    }
    if (!m_attributes.is_bound())
    {
        return k_fs_err_invalid;
    }
    if (require_absolute_path(path) != k_fs_ok)
    {
        return k_fs_err_invalid;
    }
    return m_catalog.resolve_path(path, out_cnid);
}

std::int32_t hfs_plus_volume::allocate_attr_fork(std::uint32_t byte_size, std::uint32_t file_id,
                                                 const char* utf8_name, fork_data& out_fork)
{
    out_fork = {};
    if (byte_size == 0 || m_io.block_size() == 0 || utf8_name == nullptr)
    {
        return k_fs_err_invalid;
    }
    if (byte_size > k_attr_fork_data_max_size)
    {
        return k_fs_err_no_space;
    }

    const std::uint32_t bs = m_io.block_size();
    const std::uint32_t need_blocks = (byte_size + bs - 1) / bs;

    std::array<extent, 8> overflow{};
    std::uint32_t overflow_count = 0;
    std::uint32_t overflow_start = 0;
    std::uint32_t assigned = 0;

    auto flush_overflow = [&]() -> std::int32_t
    {
        if (overflow_count == 0)
        {
            return k_fs_ok;
        }
        while (overflow_count < 8)
        {
            overflow[overflow_count++] = {};
        }
        const std::int32_t se =
            m_attributes.set_attr_extents(file_id, utf8_name, overflow_start, overflow);
        overflow = {};
        overflow_count = 0;
        return se;
    };

    auto push_extent = [&](std::uint32_t start, std::uint32_t count) -> std::int32_t
    {
        const std::int32_t ae = extent_map::append_extent(out_fork, start, count);
        if (ae == k_fs_ok)
        {
            assigned += count;
            return k_fs_ok;
        }
        if (ae != k_fs_err_no_space)
        {
            return ae;
        }
        // Inline descriptors full — spill to AttrExtents (start_block > 0).
        if (overflow_count == 0)
        {
            overflow_start = assigned;
        }
        if (overflow_count > 0)
        {
            extent& prev = overflow[overflow_count - 1];
            if (prev.block_count != 0 && prev.start_block + prev.block_count == start)
            {
                prev.block_count += count;
                assigned += count;
                out_fork.total_blocks += count;
                return k_fs_ok;
            }
        }
        if (overflow_count == 8)
        {
            const std::int32_t fo = flush_overflow();
            if (fo != k_fs_ok)
            {
                return fo;
            }
            overflow_start = assigned;
        }
        overflow[overflow_count].start_block = start;
        overflow[overflow_count].block_count = count;
        ++overflow_count;
        assigned += count;
        out_fork.total_blocks += count;
        return k_fs_ok;
    };

    std::uint32_t remaining = need_blocks;
    while (remaining > 0)
    {
        std::uint32_t want = remaining;
        std::uint32_t start = 0;
        std::int32_t al = k_fs_err_disk_full;
        while (want >= 1)
        {
            al = allocate_blocks(want, m_vh.next_allocation, start);
            if (al == k_fs_ok)
            {
                break;
            }
            if (want == 1)
            {
                break;
            }
            want = want / 2;
            if (want == 0)
            {
                want = 1;
            }
        }
        if (al != k_fs_ok)
        {
            if (flush_overflow() != k_fs_ok ||
                free_attr_fork(file_id, utf8_name, out_fork) != k_fs_ok)
            {
                // The partial attribute fork remains. The allocation error is returned.
            }
            return al;
        }
        m_vh.next_allocation = start + want;
        const std::int32_t pe = push_extent(start, want);
        if (pe != k_fs_ok)
        {
            if (m_alloc.clear_range(start, want) != k_fs_ok)
            {
                // The extent bits stay set. The push error is returned.
            }
            m_vh.free_blocks += want;
            if (flush_overflow() != k_fs_ok ||
                free_attr_fork(file_id, utf8_name, out_fork) != k_fs_ok)
            {
                // The partial attribute fork remains. The push error is returned.
            }
            return pe;
        }
        remaining -= want;
    }

    const std::int32_t fo = flush_overflow();
    if (fo != k_fs_ok)
    {
        if (free_attr_fork(file_id, utf8_name, out_fork) != k_fs_ok)
        {
            // The partial attribute fork remains. The flush error is returned.
        }
        return fo;
    }

    out_fork.logical_size = byte_size;
    out_fork.clump_size = bs;
    // total_blocks already accounts for inline + overflow pushes.
    if (out_fork.total_blocks != need_blocks)
    {
        out_fork.total_blocks = need_blocks;
    }
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::resolve_attr_abn(const fork_data& fork, std::uint32_t file_id,
                                               const char* utf8_name, std::uint32_t logical_block,
                                               std::uint32_t& out_abn)
{
    out_abn = 0;
    const std::int32_t ir = extent_map::resolve(fork, logical_block, out_abn);
    if (ir == k_fs_ok)
    {
        return k_fs_ok;
    }

    // Past inline descriptors: walk AttrExtents records in start_block order.
    std::uint32_t covered = 0;
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        if (fork.extents[i].block_count > UINT32_MAX - covered)
        {
            return k_fs_err_corrupt;
        }
        covered += fork.extents[i].block_count;
    }
    if (logical_block < covered)
    {
        return ir;
    }

    std::uint32_t cursor = covered;
    while (cursor <= logical_block)
    {
        std::array<extent, 8> extents{};
        bool found = false;
        const std::int32_t lk =
            m_attributes.lookup_attr_extents(file_id, utf8_name, cursor, extents, found);
        if (lk != k_fs_ok)
        {
            return lk;
        }
        if (!found)
        {
            return k_fs_err_invalid;
        }
        for (std::uint32_t i = 0; i < 8; ++i)
        {
            if (extents[i].block_count == 0)
            {
                break;
            }
            if (extents[i].block_count > UINT32_MAX - cursor)
            {
                return k_fs_err_corrupt;
            }
            if (logical_block >= cursor && logical_block < cursor + extents[i].block_count)
            {
                const std::uint32_t delta = logical_block - cursor;
                if (extents[i].start_block > UINT32_MAX - delta)
                {
                    return k_fs_err_corrupt;
                }
                out_abn = extents[i].start_block + delta;
                return k_fs_ok;
            }
            cursor += extents[i].block_count;
        }
        if (cursor == covered)
        {
            return k_fs_err_corrupt;
        }
        covered = cursor;
    }
    return k_fs_err_invalid;
}

std::int32_t hfs_plus_volume::read_attr_fork(const fork_data& fork, std::uint32_t file_id,
                                             const char* utf8_name, std::uint8_t* buf,
                                             std::uint32_t len)
{
    if (buf == nullptr || len == 0)
    {
        return (buf == nullptr && len > 0) ? k_fs_err_invalid : k_fs_ok;
    }
    const std::uint32_t bs = m_io.block_size();
    std::uint32_t done = 0;
    while (done < len)
    {
        const std::uint32_t logical = done / bs;
        const std::uint32_t off = done % bs;
        const std::uint32_t chunk = std::min(bs - off, len - done);
        std::uint32_t abn = 0;
        const std::int32_t rr = resolve_attr_abn(fork, file_id, utf8_name, logical, abn);
        if (rr != k_fs_ok)
        {
            return rr;
        }
        if (off == 0 && chunk == bs)
        {
            const std::int32_t br = m_io.read_block(abn, buf + done, bs);
            if (br != k_fs_ok)
            {
                return br;
            }
        }
        else
        {
            std::array<std::uint8_t, k_max_allocation_block_size>& scratch = m_arena->io_scratch();
            const std::int32_t br = m_io.read_block(abn, scratch.data(), bs);
            if (br != k_fs_ok)
            {
                return br;
            }
            std::memcpy(buf + done, scratch.data() + off, chunk);
        }
        done += chunk;
    }
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::write_attr_fork(fork_data& fork, std::uint32_t file_id,
                                              const char* utf8_name, const std::uint8_t* buf,
                                              std::uint32_t len)
{
    if (buf == nullptr || len == 0)
    {
        return (buf == nullptr && len > 0) ? k_fs_err_invalid : k_fs_ok;
    }
    const std::uint32_t bs = m_io.block_size();
    std::uint32_t done = 0;
    while (done < len)
    {
        const std::uint32_t logical = done / bs;
        const std::uint32_t off = done % bs;
        const std::uint32_t chunk = std::min(bs - off, len - done);
        std::uint32_t abn = 0;
        const std::int32_t rr = resolve_attr_abn(fork, file_id, utf8_name, logical, abn);
        if (rr != k_fs_ok)
        {
            return rr;
        }
        if (off == 0 && chunk == bs)
        {
            const std::int32_t bw = m_io.write_block(abn, buf + done, bs);
            if (bw != k_fs_ok)
            {
                return bw;
            }
        }
        else
        {
            std::array<std::uint8_t, k_max_allocation_block_size>& scratch = m_arena->io_scratch();
            const std::int32_t br = m_io.read_block(abn, scratch.data(), bs);
            if (br != k_fs_ok)
            {
                return br;
            }
            std::memcpy(scratch.data() + off, buf + done, chunk);
            const std::int32_t bw = m_io.write_block(abn, scratch.data(), bs);
            if (bw != k_fs_ok)
            {
                return bw;
            }
        }
        done += chunk;
    }
    if (len > fork.logical_size)
    {
        fork.logical_size = len;
    }
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::free_attr_fork(std::uint32_t file_id, const char* utf8_name,
                                             const fork_data& fork)
{
    const std::int32_t fi = free_inline_fork_extents(fork);
    if (fi != k_fs_ok)
    {
        return fi;
    }

    std::uint32_t covered = 0;
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        covered += fork.extents[i].block_count;
    }
    std::uint32_t cursor = covered;
    while (cursor < fork.total_blocks)
    {
        std::array<extent, 8> extents{};
        bool found = false;
        const std::int32_t lk =
            m_attributes.lookup_attr_extents(file_id, utf8_name, cursor, extents, found);
        if (lk != k_fs_ok)
        {
            return lk;
        }
        if (!found)
        {
            break;
        }
        std::uint32_t advanced = 0;
        for (std::uint32_t i = 0; i < 8; ++i)
        {
            if (extents[i].block_count == 0)
            {
                break;
            }
            const std::int32_t cr =
                m_alloc.clear_range(extents[i].start_block, extents[i].block_count);
            if (cr != k_fs_ok)
            {
                return cr;
            }
            m_vh.free_blocks += extents[i].block_count;
            advanced += extents[i].block_count;
        }
        if (advanced == 0)
        {
            break;
        }
        cursor += advanced;
    }
    return m_attributes.remove_attr_extents(file_id, utf8_name);
}

std::int32_t hfs_plus_volume::load_decmpfs_into_slot(open_slot& slot)
{
    if (!m_attributes.is_bound())
    {
        return k_fs_err_not_found;
    }
    std::array<std::uint8_t, k_attr_inline_max_size> attr{};
    const std::int32_t need = m_attributes.get(slot.cnid, k_decmpfs_xattr_name, nullptr, 0);
    if (need == k_fs_err_not_found)
    {
        return k_fs_err_not_found;
    }
    if (need < 0)
    {
        return need;
    }
    if (m_decmpfs_owner >= 0)
    {
        return k_fs_err_busy;
    }
    if (static_cast<std::uint32_t>(need) > attr.size())
    {
        return k_fs_err_invalid;
    }
    const std::int32_t got = m_attributes.get(slot.cnid, k_decmpfs_xattr_name, attr.data(),
                                              static_cast<std::uint32_t>(need));
    if (got < 0)
    {
        return got;
    }

    decmpfs_header hdr{};
    const std::int32_t ph = parse_decmpfs_header(attr.data(), static_cast<std::uint32_t>(got), hdr);
    if (ph != k_fs_ok)
    {
        return ph;
    }

    std::int32_t n = k_fs_err_invalid;
    if (decmpfs_type_is_inline(hdr.compression_type))
    {
        n = decompress_decmpfs_inline(
            attr.data(), static_cast<std::uint32_t>(got), m_arena->decmpfs_cache.data(),
            static_cast<std::uint32_t>(m_arena->decmpfs_cache.size()), m_arena->scratch.data(),
            static_cast<std::uint32_t>(m_arena->scratch.size()));
    }
    else if (decmpfs_type_is_resource(hdr.compression_type))
    {
        // Resource-fork payload: stage compressed bytes in the catalog
        // node buffer (idle during this path), then expand into cache.
        const std::uint64_t rsrc_size = slot.companion_fork.logical_size;
        if (rsrc_size == 0 || rsrc_size > m_catalog_node_buf.size())
        {
            return k_fs_err_invalid;
        }
        const std::uint32_t rsrc_len = static_cast<std::uint32_t>(rsrc_size);
        const std::int32_t rr =
            m_extent_map.read_fork_data(m_io, slot.companion_fork, slot.cnid, k_fork_type_resource,
                                        0, m_catalog_node_buf.data(), rsrc_len);
        if (rr != k_fs_ok)
        {
            return rr;
        }
        n = decompress_decmpfs_resource(
            hdr.compression_type, hdr.uncompressed_size, m_catalog_node_buf.data(), rsrc_len,
            m_arena->decmpfs_cache.data(),
            static_cast<std::uint32_t>(m_arena->decmpfs_cache.size()), m_arena->scratch.data(),
            static_cast<std::uint32_t>(m_arena->scratch.size()));
    }
    if (n < 0)
    {
        return n;
    }
    slot.compressed = true;
    slot.compressed_size = static_cast<std::uint32_t>(n);
    slot.fork.logical_size = static_cast<std::uint64_t>(n);
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::parent_and_name(const char* path, std::uint32_t& parent,
                                              char* name_out)
{
    if (path == nullptr || path[0] != '/' || name_out == nullptr)
    {
        return k_fs_err_invalid;
    }

    const char* last_slash = path;
    for (const char* c = path; *c != '\0'; ++c)
    {
        if (*c == '/')
        {
            last_slash = c;
        }
    }

    const char* name = last_slash + 1;
    if (name[0] == '\0')
    {
        return k_fs_err_invalid;
    }

    if (last_slash == path)
    {
        parent = k_cn_root_folder;
    }
    else
    {
        char parent_path[k_max_path_len]{};
        const std::uint32_t plen = static_cast<std::uint32_t>(last_slash - path);
        if (plen >= k_max_path_len)
        {
            return k_fs_err_invalid;
        }
        std::memcpy(parent_path, path, plen);
        parent_path[plen] = '\0';
        const std::int32_t pr = m_catalog.resolve_dir_path(parent_path, parent);
        if (pr != k_fs_ok)
        {
            return pr;
        }
    }

    if (std::strlen(name) >= k_max_path_len)
    {
        return k_fs_err_invalid;
    }
    std::strcpy(name_out, name);
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::find_open_slot()
{
    for (std::uint32_t i = 0; i < m_open_files.size(); ++i)
    {
        if (!m_open_files[i].in_use)
        {
            return static_cast<std::int32_t>(i);
        }
    }
    return k_fs_err_no_handle;
}

open_slot* hfs_plus_volume::slot_for_handle(std::int32_t handle)
{
    if (handle < 0 || static_cast<std::uint32_t>(handle) >= m_open_files.size())
    {
        return nullptr;
    }

    if (!m_open_files[static_cast<std::uint32_t>(handle)].in_use)
    {
        return nullptr;
    }
    return &m_open_files[static_cast<std::uint32_t>(handle)];
}

bool hfs_plus_volume::is_file_open(std::uint32_t cnid, std::uint32_t parent_cnid,
                                   const char* name) const
{
    for (const auto& s : m_open_files)
    {
        if (!s.in_use)
        {
            continue;
        }
        if (cnid != 0 && s.cnid == cnid)
        {
            return true;
        }
        if (name != nullptr && s.parent_cnid == parent_cnid &&
            std::strcmp(s.name.data(), name) == 0)
        {
            return true;
        }
    }
    return false;
}

std::int32_t hfs_plus_volume::rename_would_cycle(std::uint32_t moving_cnid,
                                                 std::uint32_t new_parent)
{
    if (moving_cnid == 0)
    {
        return k_fs_ok;
    }
    if (new_parent == moving_cnid)
    {
        return k_fs_err_invalid;
    }

    // Bound by the volume's actual folder count, not next_catalog_id: that
    // counter only ever grows (it never resets, even across deletions),
    // so on a long-lived or heavily soak-tested volume it can reach
    // into the millions while the real ancestor chain a valid tree can
    // ever produce is at most one hop per existing folder.
    std::uint32_t cur = new_parent;
    for (std::uint32_t steps = 0; steps < m_vh.folder_count + 8u; ++steps)
    {
        if (cur == 0 || cur == k_cn_root_folder)
        {
            return k_fs_ok;
        }
        if (cur == moving_cnid)
        {
            return k_fs_err_invalid;
        }
        catalog_thread_record tr{};
        const std::int32_t lt = m_catalog.lookup_thread(cur, tr);
        if (lt != k_fs_ok)
        {
            return lt;
        }
        cur = tr.parent_id;
    }
    return k_fs_err_corrupt;
}

std::int32_t hfs_plus_volume::ensure_private_data_folder(std::uint32_t& out_cnid)
{
    std::array<std::uint16_t, k_private_data_name_len> name{};
    std::uint16_t name_len = 0;
    fill_private_data_folder_name(name.data(), static_cast<std::uint16_t>(name.size()), name_len);
    if (name_len == 0)
    {
        return k_fs_err_invalid;
    }

    catalog_lookup_result lr{};
    if (m_catalog.lookup_utf16(k_cn_root_folder, name.data(), name_len, lr) == k_fs_ok)
    {
        if (lr.record_type != k_catalog_folder_record)
        {
            return k_fs_err_corrupt;
        }
        out_cnid = lr.cnid;
        return k_fs_ok;
    }

    // Not found: this is a mutating path (creates a new catalog folder
    // record) reachable from read-only callers too (open()/stat()
    // resolving a hard link whose Private Data folder is missing).
    // Refuse on a read-only mount, and open our own journal
    // transaction only if the caller (e.g. link()) hasn't already
    // begun one -- a nested begin() would reset the outer
    // transaction's already-staged blocks (Journal::begin() always
    // clears m_entryCount).
    if (m_read_only)
    {
        return k_fs_err_read_only;
    }
    const bool own_transaction = !m_journal.in_transaction();
    if (own_transaction)
    {
        const std::int32_t jb = m_journal.begin();
        if (jb != k_fs_ok)
        {
            return jb;
        }
    }

    catalog_folder_record fr{};
    const std::int32_t aid = allocate_catalog_id(fr.folder_id);
    if (aid != k_fs_ok)
    {
        if (own_transaction)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
        }
        return aid;
    }
    fr.create_date = mac_time::now();
    fr.content_mod_date = fr.create_date;
    fr.attribute_mod_date = fr.create_date;
    fr.access_date = fr.create_date;
    fr.text_encoding = k_text_encoding_mac_unicode;
    fr.permissions = default_dir_bsd_info();
    set_finder_flags(fr.user_info,
                     static_cast<std::uint16_t>(k_finder_is_invisible | k_finder_name_locked));
    store_be16(fr.user_info.data() + 10, 22460);
    store_be16(fr.user_info.data() + 12, 22460);

    const std::int32_t cr =
        m_catalog.create_folder_record_utf16(k_cn_root_folder, name.data(), name_len, fr);
    if (cr != k_fs_ok)
    {
        if (own_transaction)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
        }
        return cr;
    }
    ++m_vh.folder_count;
    out_cnid = fr.folder_id;

    if (own_transaction)
    {
        // allocate_catalog_id() advanced next_catalog_id and folder_count in
        // RAM; persist VH with the catalog create or a remount can reuse
        // the same CNID for a later create.
        const std::int32_t af = m_alloc.flush();
        if (af != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return af;
        }
        const std::int32_t wh = write_volume_header();
        if (wh != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return wh;
        }
        const std::int32_t jc = m_journal.commit();
        if (jc != k_fs_ok)
        {
            return jc;
        }
    }
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::lookup_indirect_node(std::uint32_t link_ref,
                                                   catalog_lookup_result& out,
                                                   std::uint32_t& private_cnid,
                                                   char* inode_name_out)
{
    const std::int32_t ep = ensure_private_data_folder(private_cnid);
    if (ep != k_fs_ok)
    {
        return ep;
    }

    char name[k_max_path_len]{};
    name[0] = 'i';
    name[1] = 'N';
    name[2] = 'o';
    name[3] = 'd';
    name[4] = 'e';
    std::uint32_t dlen = 0;
    append_u32_dec(name + 5, k_max_path_len - 5, link_ref, dlen);
    if (inode_name_out != nullptr)
    {
        std::memcpy(inode_name_out, name, std::strlen(name) + 1);
    }
    return m_catalog.lookup(private_cnid, name, out);
}

std::int32_t hfs_plus_volume::make_hard_link_record(catalog_file_record& out, std::uint32_t file_id,
                                                    std::uint32_t link_ref,
                                                    std::uint32_t create_date)
{
    out = {};
    out.record_type = k_catalog_file_record;
    out.flags = k_catalog_thread_exists_mask | k_catalog_has_link_chain_mask;
    out.file_id = file_id;
    out.create_date = create_date;
    out.content_mod_date = create_date;
    out.attribute_mod_date = create_date;
    out.access_date = create_date;
    out.text_encoding = k_text_encoding_mac_unicode;
    out.permissions = default_file_bsd_info();
    out.permissions.special = link_ref;
    set_finder_file_type_creator(out.user_info, k_hard_link_file_type, k_hfs_plus_creator);
    set_finder_flags(out.user_info, k_finder_has_been_inited);
    return k_fs_ok;
}

std::int32_t hfs_plus_volume::write_target_fork(std::uint32_t parent, const char* name,
                                                std::uint32_t cnid, const char* target,
                                                std::uint32_t target_len)
{
    fork_data fork{};
    const std::int32_t gr = grow_fork(fork, cnid, k_fork_type_data, target_len);
    if (gr != k_fs_ok)
    {
        return gr;
    }
    const std::int32_t wr =
        m_extent_map.write_fork_data(m_io, fork, cnid, k_fork_type_data, 0,
                                     reinterpret_cast<const std::uint8_t*>(target), target_len);
    if (wr != k_fs_ok)
    {
        return wr;
    }
    return m_catalog.update_file_fork(parent, name, fork);
}

std::int32_t hfs_plus_volume::load_file_at_path(const char* path, std::uint32_t& parent,
                                                char* name_out, catalog_file_record& fr)
{
    const std::int32_t pn = parent_and_name(path, parent, name_out);
    if (pn != k_fs_ok)
    {
        return pn;
    }
    catalog_lookup_result lr{};
    const std::int32_t lk = m_catalog.lookup(parent, name_out, lr);
    if (lk != k_fs_ok)
    {
        return lk;
    }
    if (lr.record_type != k_catalog_file_record)
    {
        return k_fs_err_is_dir;
    }
    return catalog::decode_file_record(lr.record_buf, lr.record_len, fr);
}

std::int32_t hfs_plus_volume::resolve_hard_link_target(const catalog_file_record& link_fr,
                                                       catalog_file_record& inode_fr,
                                                       std::uint32_t& inode_parent,
                                                       char* inode_name_out)
{
    const std::uint32_t link_ref = link_fr.permissions.special;
    if (link_ref == 0)
    {
        return k_fs_err_corrupt;
    }
    catalog_lookup_result lr{};
    const std::int32_t lk = lookup_indirect_node(link_ref, lr, inode_parent, inode_name_out);
    if (lk != k_fs_ok)
    {
        return lk;
    }
    return catalog::decode_file_record(lr.record_buf, lr.record_len, inode_fr);
}

std::int32_t hfs_plus_volume::update_permissions_at_path(const char* path, bool set_mode,
                                                         std::uint16_t mode, bool set_owner,
                                                         std::uint32_t uid, std::uint32_t gid)
{
    if (!m_mounted || m_read_only)
    {
        return m_read_only ? k_fs_err_read_only : k_fs_err_not_mounted;
    }
    if (require_absolute_path(path) != k_fs_ok)
    {
        return k_fs_err_invalid;
    }

    std::uint32_t parent = 0;
    char name[k_max_path_len]{};
    const std::int32_t pn = parent_and_name(path, parent, name);
    if (pn != k_fs_ok)
    {
        return pn;
    }

    catalog_lookup_result lr{};
    const std::int32_t lk = m_catalog.lookup(parent, name, lr);
    if (lk != k_fs_ok)
    {
        return lk;
    }

    const std::int32_t jb = m_journal.begin();
    if (jb != k_fs_ok)
    {
        return jb;
    }

    if (lr.record_type == k_catalog_folder_record)
    {
        catalog_folder_record fr{};
        const std::int32_t dr = catalog::decode_folder_record(lr.record_buf, lr.record_len, fr);
        if (dr != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return dr;
        }
        if (set_mode)
        {
            fr.permissions.file_mode =
                static_cast<std::uint16_t>((fr.permissions.file_mode & k_s_ifmt) | (mode & 07777));
        }
        if (set_owner)
        {
            fr.permissions.owner_id = uid;
            fr.permissions.group_id = gid;
        }
        fr.attribute_mod_date = mac_time::now();

        const std::int32_t ur = m_catalog.update_folder_record(parent, name, fr);
        if (ur != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return ur;
        }
        const std::int32_t wh = write_volume_header();
        if (wh != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return wh;
        }
        return m_journal.commit();
    }

    catalog_file_record fr{};
    const std::int32_t dr = catalog::decode_file_record(lr.record_buf, lr.record_len, fr);
    if (dr != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return dr;
    }

    std::uint32_t upd_parent = parent;
    char upd_name[k_max_path_len]{};
    std::memcpy(upd_name, name, std::strlen(name) + 1);
    catalog_file_record* target = &fr;

    catalog_file_record inode_fr{};
    if (is_hard_link_file(fr.user_info))
    {
        std::uint32_t inode_parent = 0;
        const std::int32_t rh = resolve_hard_link_target(fr, inode_fr, inode_parent, upd_name);
        if (rh != k_fs_ok)
        {
            if (m_journal.abort() != k_fs_ok)
            {
                // The journal was not aborted. The original error is returned.
            }
            return rh;
        }
        upd_parent = inode_parent;
        target = &inode_fr;
    }

    if (set_mode)
    {
        target->permissions.file_mode =
            static_cast<std::uint16_t>((target->permissions.file_mode & k_s_ifmt) | (mode & 07777));
        if ((mode & 0222) == 0)
        {
            target->flags |= k_catalog_file_locked_mask;
        }
        else
        {
            target->flags = static_cast<std::uint16_t>(target->flags & ~k_catalog_file_locked_mask);
        }
    }
    if (set_owner)
    {
        target->permissions.owner_id = uid;
        target->permissions.group_id = gid;
    }
    target->attribute_mod_date = mac_time::now();

    const std::int32_t ur = m_catalog.update_file_record(upd_parent, upd_name, *target);
    if (ur != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return ur;
    }
    const std::int32_t wh = write_volume_header();
    if (wh != k_fs_ok)
    {
        if (m_journal.abort() != k_fs_ok)
        {
            // The journal was not aborted. The original error is returned.
        }
        return wh;
    }
    return m_journal.commit();
}

} // namespace atlas::hfsplus
