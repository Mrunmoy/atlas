// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/fsck.hpp"

#include "atlas/hfsplus/endian.hpp"
#include "atlas/hfsplus/hfs_plus_volume.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace atlas::hfsplus
{
// ── file-local ───────────────────────────────────────────────
namespace
{
void note_error(std::uint32_t& error_count)
{
    if (error_count < 0xFFFFFFFFu)
    {
        ++error_count;
    }
}

void mark_fork_used(allocation_bitmap& alloc, const fork_data& fork, std::uint32_t& errors)
{
    const std::uint32_t total_blocks = alloc.total_blocks();
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        const extent& e = fork.extents[i];
        if (e.block_count == 0)
        {
            break;
        }
        // block_count is an untrusted on-disk field (up to 4 billion);
        // no legitimate extent ever needs more iterations than the
        // volume's own total block count, so cap the walk there
        // instead of looping for an effectively unbounded time.
        const std::uint32_t count = std::min(e.block_count, total_blocks);
        if (count < e.block_count)
        {
            note_error(errors);
        }
        for (std::uint32_t b = 0; b < count; ++b)
        {
            if (!alloc.is_used(e.start_block + b))
            {
                note_error(errors);
            }
        }
    }
}

bool signatures_ok(const volume_header& vh)
{
    if (vh.signature == k_sig_hfs_plus && vh.version == k_version_hfs_plus)
    {
        return true;
    }
    if (vh.signature == k_sig_hfs_x && vh.version == k_version_hfs_x)
    {
        return true;
    }
    return false;
}

bool headers_match(const volume_header& a, const volume_header& b)
{
    // Alternate VH is refreshed on clean unmount / format; mid-session
    // primary commits intentionally skip the alt to keep journal room.
    return a.signature == b.signature && a.version == b.version && a.block_size == b.block_size &&
           a.total_blocks == b.total_blocks;
}
} // namespace

// ── check ────────────────────────────────────────────────────
std::int32_t hfs_plus_volume::check(std::uint32_t& error_count)
{
    error_count = 0;
    if (!m_mounted)
    {
        return k_fs_err_not_mounted;
    }

    if (!signatures_ok(m_vh))
    {
        note_error(error_count);
    }

    // Alternate VH at end-1024 must match primary on key fields.
    {
        const std::uint64_t vol_bytes =
            static_cast<std::uint64_t>(m_vh.total_blocks) * m_vh.block_size;
        if (vol_bytes < k_alternate_volume_header_offset + k_volume_header_size)
        {
            note_error(error_count);
        }
        else
        {
            std::array<std::uint8_t, k_volume_header_size> raw{};
            const std::uint64_t alt_off = vol_bytes - k_alternate_volume_header_offset;
            const std::int32_t rr = m_io.read_bytes(alt_off, raw.data(), k_volume_header_size);
            if (rr != k_fs_ok)
            {
                note_error(error_count);
            }
            else
            {
                volume_header alt{};
                if (!decode_volume_header(raw.data(), alt) || !headers_match(m_vh, alt))
                {
                    note_error(error_count);
                }
            }
        }
    }

    // Special-file extents must be marked allocated.
    mark_fork_used(m_alloc, m_vh.allocation_file, error_count);
    mark_fork_used(m_alloc, m_vh.extents_file, error_count);
    mark_fork_used(m_alloc, m_vh.catalog_file, error_count);
    mark_fork_used(m_alloc, m_vh.attributes_file, error_count);
    mark_fork_used(m_alloc, m_vh.startup_file, error_count);
    if (m_vh.total_blocks > 0 && !m_alloc.is_used(m_vh.total_blocks - 1))
    {
        note_error(error_count);
    }

    // B-tree header nodes: read_header validates kind == k_node_header.
    {
        bt_header ch{};
        const std::int32_t cr = m_catalog_tree.read_header(ch);
        if (cr != k_fs_ok || ch.node_size == 0 || (ch.root == 0 && ch.leaf_records != 0))
        {
            note_error(error_count);
        }

        bt_header eh{};
        const std::int32_t er = m_extents_tree.read_header(eh);
        if (er != k_fs_ok || eh.node_size == 0)
        {
            note_error(error_count);
        }

        if (m_vh.attributes_file.total_blocks > 0)
        {
            bt_header ah{};
            const std::int32_t ar = m_attributes_tree.read_header(ah);
            if (ar != k_fs_ok || ah.node_size == 0)
            {
                note_error(error_count);
            }
        }
    }

    // Sample: root folder valence vs raw child-record count (includes
    // null-prefixed Private Data names that readdir hides).
    {
        std::uint32_t children = 0;
        const std::int32_t cc = m_catalog.count_children(k_cn_root_folder, children);
        if (cc != k_fs_ok)
        {
            note_error(error_count);
        }
        else
        {
            catalog_thread_record tr{};
            const std::int32_t lt = m_catalog.lookup_thread(k_cn_root_folder, tr);
            if (lt != k_fs_ok)
            {
                note_error(error_count);
            }
            else
            {
                catalog_lookup_result lr{};
                const std::int32_t lk =
                    m_catalog.lookup_utf16(tr.parent_id, tr.name_be.data(), tr.name_len, lr);
                if (lk != k_fs_ok || lr.record_type != k_catalog_folder_record)
                {
                    note_error(error_count);
                }
                else
                {
                    catalog_folder_record fr{};
                    if (catalog::decode_folder_record(lr.record_buf, lr.record_len, fr) !=
                            k_fs_ok ||
                        fr.valence != children)
                    {
                        note_error(error_count);
                    }
                }
            }
        }
    }

    // Volume header free_blocks must match the allocation bitmap's actual free count.
    if (m_alloc.free_count() != m_vh.free_blocks)
    {
        note_error(error_count);
    }

    // Extents Overflow B-tree leaf walk: every overflow extent must be marked allocated.
    {
        bt_header eh{};
        if (m_extents_tree.read_header(eh) == k_fs_ok && eh.first_leaf != 0)
        {
            std::uint32_t node_num = eh.first_leaf;
            std::uint16_t rec_idx = 0;
            std::uint64_t walked = 0;
            const std::uint64_t max_ext_walk =
                std::min<std::uint64_t>(static_cast<std::uint64_t>(eh.leaf_records) + 1024u,
                                        static_cast<std::uint64_t>(eh.total_nodes) * 255u + 1024u);
            if (m_extents_tree.read_node(node_num) == k_fs_ok)
            {
                for (;;)
                {
                    if (walked >= max_ext_walk)
                    {
                        note_error(error_count);
                        break;
                    }
                    ++walked;

                    std::uint16_t data_len = 0;
                    const std::uint8_t* data = m_extents_tree.record_data(rec_idx, data_len);
                    if (data != nullptr && data_len >= k_extent_overflow_record_size)
                    {
                        fork_data overflow_fork{};
                        for (std::uint32_t i = 0; i < 8; ++i)
                        {
                            overflow_fork.extents[i].start_block = load_be32(data + i * 8);
                            overflow_fork.extents[i].block_count = load_be32(data + i * 8 + 4);
                            overflow_fork.total_blocks += overflow_fork.extents[i].block_count;
                        }
                        mark_fork_used(m_alloc, overflow_fork, error_count);
                    }
                    else
                    {
                        note_error(error_count);
                    }

                    const std::int32_t nx = m_extents_tree.next_record(node_num, rec_idx);
                    if (nx == k_fs_err_not_found)
                    {
                        break;
                    }
                    if (nx != k_fs_ok)
                    {
                        note_error(error_count);
                        break;
                    }
                }
            }
        }
    }

    // Catalog leaf walk: file/folder counts vs VH + thread pairing.
    {
        bt_header ch{};
        if (m_catalog_tree.read_header(ch) == k_fs_ok && ch.first_leaf != 0)
        {
            std::uint32_t files = 0;
            std::uint32_t folders = 0;
            std::uint32_t node_num = ch.first_leaf;
            std::uint16_t rec_idx = 0;
            std::uint64_t walked = 0;
            const std::uint64_t max_walk =
                std::min<std::uint64_t>(static_cast<std::uint64_t>(ch.leaf_records) + 1024u,
                                        static_cast<std::uint64_t>(ch.total_nodes) * 255u + 1024u);

            // Position at first record of first leaf.
            if (m_catalog_tree.read_node(node_num) == k_fs_ok)
            {
                for (;;)
                {
                    if (walked >= max_walk)
                    {
                        break;
                    }
                    ++walked;

                    std::uint16_t data_len = 0;
                    const std::uint8_t* data = m_catalog_tree.record_data(rec_idx, data_len);
                    if (data != nullptr && data_len >= 2)
                    {
                        const std::int16_t rec_type = static_cast<std::int16_t>(load_be16(data));
                        if (rec_type == k_catalog_file_record)
                        {
                            ++files;
                            catalog_file_record fr{};
                            if (catalog::decode_file_record(data, data_len, fr) == k_fs_ok)
                            {
                                catalog_thread_record thr{};
                                if (m_catalog.lookup_thread(fr.file_id, thr) != k_fs_ok)
                                {
                                    note_error(error_count);
                                }
                                mark_fork_used(m_alloc, fr.data_fork, error_count);
                                mark_fork_used(m_alloc, fr.resource_fork, error_count);
                            }
                            else
                            {
                                note_error(error_count);
                            }
                        }
                        else if (rec_type == k_catalog_folder_record)
                        {
                            // Root folder is not counted in VH folder_count.
                            catalog_folder_record fr{};
                            if (catalog::decode_folder_record(data, data_len, fr) == k_fs_ok)
                            {
                                if (fr.folder_id != k_cn_root_folder)
                                {
                                    ++folders;
                                }
                                catalog_thread_record thr{};
                                if (m_catalog.lookup_thread(fr.folder_id, thr) != k_fs_ok)
                                {
                                    note_error(error_count);
                                }
                            }
                            else
                            {
                                note_error(error_count);
                            }
                        }
                    }

                    const std::int32_t nx = m_catalog_tree.next_record(node_num, rec_idx);
                    if (nx == k_fs_err_not_found)
                    {
                        break;
                    }
                    if (nx != k_fs_ok)
                    {
                        note_error(error_count);
                        break;
                    }
                }
            }

            if (walked < max_walk)
            {
                if (files != m_vh.file_count)
                {
                    note_error(error_count);
                }
                if (folders != m_vh.folder_count)
                {
                    note_error(error_count);
                }
            }
            else
            {
                // Walk exceeded cycle-guard bound; report inconsistency.
                note_error(error_count);
            }
        }
    }

    // Attributes leaf walk: AttrForkData extents must be allocated.
    if (m_vh.attributes_file.total_blocks > 0)
    {
        bt_header ah{};
        if (m_attributes_tree.read_header(ah) == k_fs_ok && ah.first_leaf != 0)
        {
            std::uint32_t node_num = ah.first_leaf;
            std::uint16_t rec_idx = 0;
            std::uint64_t walked = 0;
            const std::uint64_t max_attr_walk =
                std::min<std::uint64_t>(static_cast<std::uint64_t>(ah.leaf_records) + 1024u,
                                        static_cast<std::uint64_t>(ah.total_nodes) * 255u + 1024u);
            if (m_attributes_tree.read_node(node_num) == k_fs_ok)
            {
                for (;;)
                {
                    if (walked >= max_attr_walk)
                    {
                        note_error(error_count);
                        break;
                    }
                    ++walked;

                    std::uint16_t key_len = 0;
                    const std::uint8_t* key = m_attributes_tree.record_key(rec_idx, key_len);
                    std::uint16_t data_len = 0;
                    const std::uint8_t* data = m_attributes_tree.record_data(rec_idx, data_len);
                    if (key != nullptr && key_len >= 10 && data != nullptr && data_len >= 4)
                    {
                        const std::uint32_t start_block = load_be32(key + 6);
                        const std::uint32_t rec_type = load_be32(data);
                        if (start_block == 0)
                        {
                            if (rec_type == k_attr_rec_fork_data)
                            {
                                fork_data fork{};
                                if (attributes::decode_fork_data_record(data, data_len, fork) ==
                                    k_fs_ok)
                                {
                                    mark_fork_used(m_alloc, fork, error_count);
                                }
                                else
                                {
                                    note_error(error_count);
                                }
                            }
                            else if (rec_type != k_attr_rec_inline_data)
                            {
                                note_error(error_count);
                            }
                        }
                        else if (rec_type == k_attr_rec_extents)
                        {
                            std::array<extent, 8> extents{};
                            if (attributes::decode_attr_extents_record(data, data_len, extents) ==
                                k_fs_ok)
                            {
                                fork_data overflow_fork{};
                                overflow_fork.extents = extents;
                                for (std::uint32_t i = 0; i < 8; ++i)
                                {
                                    overflow_fork.total_blocks += extents[i].block_count;
                                }
                                mark_fork_used(m_alloc, overflow_fork, error_count);
                            }
                            else
                            {
                                note_error(error_count);
                            }
                        }
                        else
                        {
                            note_error(error_count);
                        }
                    }

                    const std::int32_t nx = m_attributes_tree.next_record(node_num, rec_idx);
                    if (nx == k_fs_err_not_found)
                    {
                        break;
                    }
                    if (nx != k_fs_ok)
                    {
                        note_error(error_count);
                        break;
                    }
                }
            }
        }
    }

    // Hot Files btree header when present.
    if (m_hot_files_bound)
    {
        mark_fork_used(m_alloc, m_hot_files_fork, error_count);
        b_tree hot_tree{};
        hot_tree.bind(&m_io, &m_hot_files_fork, m_attributes_node_buf.data());
        bt_header hh{};
        // P3-7: previously only checked read_header()'s own success and
        // node_size != 0, with no cross-check of the header's internal
        // consistency (free_nodes/total_nodes) or the root node itself --
        // unlike the catalog/attributes walks above, which read
        // through their trees and so benefit from BTree's own
        // record-table validation catching a hostile/corrupted node.
        if (hot_tree.read_header(hh) != k_fs_ok || hh.node_size == 0 ||
            hh.free_nodes > hh.total_nodes)
        {
            note_error(error_count);
        }
        else if (hh.root != 0 && hot_tree.read_node(hh.root) != k_fs_ok)
        {
            note_error(error_count);
        }
    }

    return error_count == 0 ? k_fs_ok : k_fs_err_corrupt;
}

} // namespace atlas::hfsplus
