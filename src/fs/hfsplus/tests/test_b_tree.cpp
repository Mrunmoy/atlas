// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/b_tree.hpp"
#include "atlas/hfsplus/catalog.hpp"
#include "atlas/hfsplus/endian.hpp"
#include "atlas/hfsplus/extents.hpp"
#include "atlas/hfsplus/hfs_plus_volume.hpp"
#include "atlas/hfsplus/on_disk.hpp"
#include "hfsplus_test_disk.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstring>

// ── file-local ───────────────────────────────────────────────
namespace
{
using node_buf = std::array<std::uint8_t, atlas::hfsplus::k_catalog_node_size>;

// ── fixture ──────────────────────────────────────────────────
class b_tree_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        atlas::hfsplus::test_support::init_test_disk(2048);
        ASSERT_EQ(m_vol.bind(&atlas::hfsplus::test_support::g_test_disk,
                             &atlas::hfsplus::test_support::g_test_arena),
                  atlas::hfsplus::k_fs_ok);
        ASSERT_EQ(m_vol.format(), atlas::hfsplus::k_fs_ok);
        ASSERT_EQ(m_vol.mount(), atlas::hfsplus::k_fs_ok);
    }

    void TearDown() override
    {
        if (m_vol.is_mounted())
        {
            const std::int32_t unmounted = m_vol.unmount();
            EXPECT_TRUE(unmounted == atlas::hfsplus::k_fs_ok ||
                        unmounted == atlas::hfsplus::k_fs_err_not_mounted);
        }
    }

    // Reads a catalog node straight off the mock disk so assertions see the
    // real on-disk bytes rather than anything the BTree accessors derive.
    void read_raw_node(std::uint32_t node_num, node_buf& out)
    {
        const std::uint64_t offset =
            static_cast<std::uint64_t>(node_num) * atlas::hfsplus::k_catalog_node_size;
        ASSERT_EQ(atlas::hfsplus::extent_map::read_fork(
                      m_vol.get_block_io(), m_vol.get_volume_header().catalog_file, offset,
                      out.data(), atlas::hfsplus::k_catalog_node_size),
                  atlas::hfsplus::k_fs_ok);
    }

    static std::uint16_t raw_record_offset(const node_buf& node, std::uint16_t index)
    {
        return atlas::hfsplus::load_be16(node.data() + atlas::hfsplus::k_catalog_node_size -
                                         2 * (index + 1));
    }

    // Writes a catalog node's raw bytes straight to the mock disk, bypassing
    // BTree entirely, so tests can inject a hostile/corrupted node exactly as
    // a bad SD card or crafted foreign volume would present one.
    void write_raw_node(std::uint32_t node_num, const node_buf& in)
    {
        const std::uint64_t offset =
            static_cast<std::uint64_t>(node_num) * atlas::hfsplus::k_catalog_node_size;
        ASSERT_EQ(atlas::hfsplus::extent_map::write_fork(
                      m_vol.get_block_io(), m_vol.get_volume_header().catalog_file, offset,
                      in.data(), atlas::hfsplus::k_catalog_node_size),
                  atlas::hfsplus::k_fs_ok);
    }

    atlas::hfsplus::hfs_plus_volume m_vol;
};
} // namespace

// ── cases ────────────────────────────────────────────────────
TEST_F(b_tree_test, search_finds_root_folder_record)
{
    atlas::hfsplus::file_stat st{};
    EXPECT_EQ(m_vol.stat("/", st), atlas::hfsplus::k_fs_ok);
    EXPECT_TRUE((st.attributes & atlas::hfsplus::k_attr_directory) != 0);
}

TEST_F(b_tree_test, insert_many_keys_via_catalog_forces_search)
{
    for (std::uint32_t i = 0; i < 40; ++i)
    {
        char path[32];
        std::snprintf(path, sizeof(path), "/file%03u.txt", i);
        const std::int32_t h =
            m_vol.open(path, atlas::hfsplus::k_fs_create | atlas::hfsplus::k_fs_write);
        ASSERT_GE(h, 0) << path;
        const std::uint8_t byte = static_cast<std::uint8_t>(i);
        ASSERT_EQ(m_vol.write(h, &byte, 1), 1);
        ASSERT_EQ(m_vol.close(h), atlas::hfsplus::k_fs_ok);
    }

    ASSERT_EQ(m_vol.unmount(), atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), atlas::hfsplus::k_fs_ok);

    for (std::uint32_t i = 0; i < 40; ++i)
    {
        char path[32];
        std::snprintf(path, sizeof(path), "/file%03u.txt", i);
        atlas::hfsplus::file_stat st{};
        EXPECT_EQ(m_vol.stat(path, st), atlas::hfsplus::k_fs_ok);
        EXPECT_EQ(st.size, 1u);
    }

    char last_path[32];
    std::snprintf(last_path, sizeof(last_path), "/file039.txt");
    const std::int32_t h = m_vol.open(last_path, atlas::hfsplus::k_fs_read);
    ASSERT_GE(h, 0);
    std::uint8_t byte = 0;
    EXPECT_EQ(m_vol.read(h, &byte, 1), 1);
    EXPECT_EQ(byte, 39u);
    EXPECT_EQ(m_vol.close(h), atlas::hfsplus::k_fs_ok);
}

TEST_F(b_tree_test, direct_b_tree_insert_and_search)
{
    atlas::hfsplus::block_io& io = m_vol.get_block_io();
    atlas::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    std::array<std::uint8_t, atlas::hfsplus::k_catalog_node_size> node_buf{};

    atlas::hfsplus::b_tree tree;
    tree.bind(&io, &fork, node_buf.data());

    atlas::hfsplus::bt_header hdr{};
    ASSERT_EQ(tree.read_header(hdr), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(hdr.root, 1u);
    EXPECT_GE(hdr.depth, 1u);

    std::array<std::uint16_t, 4> name_be = {0x0061, 0x0062, 0x0063, 0x0064};
    std::array<std::uint8_t, 520> key{};
    std::uint16_t key_len = 0;
    ASSERT_EQ(atlas::hfsplus::catalog::encode_catalog_key(
                  atlas::hfsplus::k_cn_root_folder, name_be.data(), 4, key.data(),
                  static_cast<std::uint16_t>(key.size()), key_len),
              atlas::hfsplus::k_fs_ok);

    atlas::hfsplus::catalog_file_record rec{};
    rec.file_id = 99;
    std::array<std::uint8_t, 512> rec_buf{};
    std::uint16_t rec_len = 0;
    ASSERT_EQ(atlas::hfsplus::catalog::encode_file_record(
                  rec, rec_buf.data(), static_cast<std::uint16_t>(rec_buf.size()), rec_len),
              atlas::hfsplus::k_fs_ok);

    atlas::hfsplus::catalog_compare_ctx ctx{};
    ctx.case_sensitive = false;
    ASSERT_EQ(tree.insert(key.data(), key_len, rec_buf.data(), rec_len,
                          atlas::hfsplus::catalog::catalog_key_compare, &ctx),
              atlas::hfsplus::k_fs_ok);

    std::uint32_t node_num = 0;
    std::uint16_t rec_index = 0;
    bool found = false;
    ASSERT_EQ(tree.search(key.data(), key_len, atlas::hfsplus::catalog::catalog_key_compare, &ctx,
                          node_num, rec_index, found),
              atlas::hfsplus::k_fs_ok);
    EXPECT_TRUE(found);
}

TEST_F(b_tree_test, header_node_uses_tn1150_three_record_layout)
{
    node_buf node{};
    read_raw_node(0, node);

    // BTNodeDescriptor: no siblings, kind = header, height 0, 3 records.
    EXPECT_EQ(atlas::hfsplus::load_be32(node.data() + 0), 0u);
    EXPECT_EQ(atlas::hfsplus::load_be32(node.data() + 4), 0u);
    EXPECT_EQ(node[8], atlas::hfsplus::k_node_header);
    EXPECT_EQ(node[9], 0);
    EXPECT_EQ(atlas::hfsplus::load_be16(node.data() + 10),
              atlas::hfsplus::k_bt_header_node_records);

    // Header record at 14, user data record at 120, map record at 248, and the
    // free-space offset closes the node just above the offset table.
    EXPECT_EQ(raw_record_offset(node, 0), atlas::hfsplus::k_bt_node_desc_size);
    EXPECT_EQ(raw_record_offset(node, 1), atlas::hfsplus::k_bt_header_data_offset);
    EXPECT_EQ(raw_record_offset(node, 2), atlas::hfsplus::k_bt_map_rec_offset);
    EXPECT_EQ(raw_record_offset(node, 3), atlas::hfsplus::k_catalog_node_size - 8);
}

TEST_F(b_tree_test, header_record_fields_are_at_tn1150_offsets)
{
    node_buf node{};
    read_raw_node(0, node);
    const std::uint8_t* h = node.data() + atlas::hfsplus::k_bt_node_desc_size;

    EXPECT_EQ(atlas::hfsplus::load_be16(h + 18), atlas::hfsplus::k_catalog_node_size);
    EXPECT_EQ(atlas::hfsplus::load_be16(h + 20), atlas::hfsplus::k_catalog_key_max_length);
    EXPECT_EQ(atlas::hfsplus::load_be32(h + 22), atlas::hfsplus::k_format_catalog_nodes);
    EXPECT_EQ(atlas::hfsplus::load_be32(h + 26), atlas::hfsplus::k_format_catalog_nodes - 2);
    // btree_type at 36, key_compare_type at 37, attributes at 38 -- not 33/34.
    EXPECT_EQ(h[36], atlas::hfsplus::k_btree_type_hfs);
    EXPECT_EQ(h[37], 0xCF);
    EXPECT_EQ(atlas::hfsplus::load_be32(h + 38),
              atlas::hfsplus::k_bt_big_keys_mask | atlas::hfsplus::k_bt_variable_index_keys_mask);
}

TEST_F(b_tree_test, header_node_map_record_marks_used_nodes)
{
    node_buf node{};
    read_raw_node(0, node);
    const std::uint8_t* map = node.data() + atlas::hfsplus::k_bt_map_rec_offset;

    // Node 0 (header) and node 1 (root leaf) are allocated, node 2 onward is free.
    EXPECT_EQ(map[0], 0xC0);
    EXPECT_EQ(map[1], 0x00);
}

TEST_F(b_tree_test, leaf_records_have_no_data_length_field)
{
    // TN1150 record framing is [key_len u16][key][pad to even][data]; the data
    // length comes from the next record's offset. The root folder record is the
    // first leaf record, so its 88-byte payload must start right after the key.
    node_buf node{};
    read_raw_node(1, node);

    ASSERT_EQ(node[8], atlas::hfsplus::k_node_leaf);
    ASSERT_EQ(atlas::hfsplus::load_be16(node.data() + 10), 8u);

    const std::uint16_t rec0 = raw_record_offset(node, 0);
    EXPECT_EQ(rec0, atlas::hfsplus::k_bt_node_desc_size);

    const std::uint16_t key_len = atlas::hfsplus::load_be16(node.data() + rec0);
    EXPECT_EQ(atlas::hfsplus::load_be32(node.data() + rec0 + 2), atlas::hfsplus::k_cn_root_parent);

    const std::uint16_t data_off = static_cast<std::uint16_t>(rec0 + 2 + key_len);
    ASSERT_EQ(data_off % 2, 0);
    // Under the old framing this held the u16 data length instead.
    EXPECT_EQ(static_cast<std::int16_t>(atlas::hfsplus::load_be16(node.data() + data_off)),
              atlas::hfsplus::k_catalog_folder_record);

    const std::uint16_t rec1 = raw_record_offset(node, 1);
    EXPECT_EQ(rec1 - data_off, atlas::hfsplus::k_catalog_folder_record_size);

    // Record 1 is the root thread: key (root folder id, empty name).
    const std::uint16_t thread_key_len = atlas::hfsplus::load_be16(node.data() + rec1);
    EXPECT_EQ(thread_key_len, 6u);
    EXPECT_EQ(atlas::hfsplus::load_be32(node.data() + rec1 + 2), atlas::hfsplus::k_cn_root_folder);
    const std::uint16_t thread_data_off = static_cast<std::uint16_t>(rec1 + 2 + thread_key_len);
    EXPECT_EQ(static_cast<std::int16_t>(atlas::hfsplus::load_be16(node.data() + thread_data_off)),
              atlas::hfsplus::k_catalog_folder_thread_record);
}

TEST_F(b_tree_test, index_record_data_is_four_byte_child_node)
{
    // Force at least one leaf split so the root becomes an index node, then check
    // that each index record carries exactly a 4-byte child node number.
    char path[32];
    for (int i = 0; i < 60; ++i)
    {
        std::snprintf(path, sizeof(path), "/idx%03d", i);
        ASSERT_EQ(m_vol.mkdir(path), atlas::hfsplus::k_fs_ok) << path;
    }

    atlas::hfsplus::block_io& io = m_vol.get_block_io();
    atlas::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf nodes{};
    atlas::hfsplus::b_tree tree;
    tree.bind(&io, &fork, nodes.data());

    atlas::hfsplus::bt_header hdr{};
    ASSERT_EQ(tree.read_header(hdr), atlas::hfsplus::k_fs_ok);
    ASSERT_GE(hdr.depth, 2u) << "expected a split to promote an index root";

    node_buf root{};
    read_raw_node(hdr.root, root);
    ASSERT_EQ(root[8], atlas::hfsplus::k_node_index);

    const std::uint16_t num_records = atlas::hfsplus::load_be16(root.data() + 10);
    ASSERT_GE(num_records, 2u);
    for (std::uint16_t i = 0; i < num_records; ++i)
    {
        const std::uint16_t off = raw_record_offset(root, i);
        const std::uint16_t key_len = atlas::hfsplus::load_be16(root.data() + off);
        const std::uint16_t data_off = static_cast<std::uint16_t>((off + 2 + key_len + 1) & ~1);
        const std::uint16_t next = raw_record_offset(root, static_cast<std::uint16_t>(i + 1));
        EXPECT_EQ(next - data_off, 4) << "index record " << i;

        const std::uint32_t child = atlas::hfsplus::load_be32(root.data() + data_off);
        EXPECT_GT(child, 0u);
        EXPECT_LT(child, hdr.total_nodes);
    }
}

TEST_F(b_tree_test, allocated_nodes_track_free_node_count)
{
    atlas::hfsplus::block_io& io = m_vol.get_block_io();
    atlas::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf nodes{};
    atlas::hfsplus::b_tree tree;
    tree.bind(&io, &fork, nodes.data());

    atlas::hfsplus::bt_header before{};
    ASSERT_EQ(tree.read_header(before), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(before.total_nodes, atlas::hfsplus::k_format_catalog_nodes);
    EXPECT_EQ(before.free_nodes, atlas::hfsplus::k_format_catalog_nodes - 2);

    char path[32];
    for (int i = 0; i < 60; ++i)
    {
        std::snprintf(path, sizeof(path), "/free%03d", i);
        ASSERT_EQ(m_vol.mkdir(path), atlas::hfsplus::k_fs_ok) << path;
    }

    atlas::hfsplus::bt_header after{};
    ASSERT_EQ(tree.read_header(after), atlas::hfsplus::k_fs_ok);
    // total_nodes is the fork size and never changes; splits consume free nodes.
    EXPECT_EQ(after.total_nodes, atlas::hfsplus::k_format_catalog_nodes);
    EXPECT_LT(after.free_nodes, before.free_nodes);

    node_buf hdr{};
    read_raw_node(0, hdr);
    const std::uint8_t* map = hdr.data() + atlas::hfsplus::k_bt_map_rec_offset;
    std::uint32_t set_bits = 0;
    for (std::uint32_t n = 0; n < after.total_nodes; ++n)
    {
        if ((map[n >> 3] & static_cast<std::uint8_t>(0x80u >> (n & 7u))) != 0)
        {
            ++set_bits;
        }
    }
    EXPECT_EQ(set_bits, after.total_nodes - after.free_nodes);
}

TEST_F(b_tree_test, insert_over_hundred_records_causes_index_split_and_grows_depth)
{
    // Paths are capped at k_max_path_len (64). Use near-max names so leaves/index
    // fill quickly and the root index splits within the catalog node budget.
    char path[atlas::hfsplus::k_max_path_len];
    for (int i = 0; i < 350; ++i)
    {
        // 3 + 3 digits + 1 + 50 pad = 57 chars under the 63-usable limit.
        std::snprintf(path, sizeof(path),
                      "/L%03d_XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX", i);
        ASSERT_LT(std::strlen(path), atlas::hfsplus::k_max_path_len);
        ASSERT_EQ(m_vol.mkdir(path), atlas::hfsplus::k_fs_ok) << path << " i=" << i;
    }

    atlas::hfsplus::block_io& io = m_vol.get_block_io();
    atlas::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf nodes{};
    atlas::hfsplus::b_tree tree;
    tree.bind(&io, &fork, nodes.data());

    atlas::hfsplus::bt_header hdr{};
    ASSERT_EQ(tree.read_header(hdr), atlas::hfsplus::k_fs_ok);
    EXPECT_GE(hdr.depth, 3u) << "index split should grow depth beyond 2; freeNodes="
                             << hdr.free_nodes << " leafRecords=" << hdr.leaf_records
                             << " depth=" << hdr.depth;

    for (int i : {0, 175, 349})
    {
        std::snprintf(path, sizeof(path),
                      "/L%03d_XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX", i);
        atlas::hfsplus::file_stat st{};
        EXPECT_EQ(m_vol.stat(path, st), atlas::hfsplus::k_fs_ok) << path;
        EXPECT_TRUE((st.attributes & atlas::hfsplus::k_attr_directory) != 0);
    }
}

TEST_F(b_tree_test, delete_all_records_in_leaf_collapses_and_reclaims_node)
{
    char path[32];
    for (int i = 0; i < 80; ++i)
    {
        std::snprintf(path, sizeof(path), "/recl%03d", i);
        ASSERT_EQ(m_vol.mkdir(path), atlas::hfsplus::k_fs_ok) << path;
    }

    atlas::hfsplus::block_io& io = m_vol.get_block_io();
    atlas::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf nodes{};
    atlas::hfsplus::b_tree tree;
    tree.bind(&io, &fork, nodes.data());

    atlas::hfsplus::bt_header before{};
    ASSERT_EQ(tree.read_header(before), atlas::hfsplus::k_fs_ok);
    ASSERT_GE(before.depth, 2u);
    const std::uint32_t free_before = before.free_nodes;

    // Remove everything we created; empty leaves should return to the free map.
    for (int i = 0; i < 80; ++i)
    {
        std::snprintf(path, sizeof(path), "/recl%03d", i);
        ASSERT_EQ(m_vol.remove(path), atlas::hfsplus::k_fs_ok) << path;
    }

    atlas::hfsplus::bt_header after{};
    ASSERT_EQ(tree.read_header(after), atlas::hfsplus::k_fs_ok);
    EXPECT_GT(after.free_nodes, free_before);

    node_buf hdr{};
    read_raw_node(0, hdr);
    const std::uint8_t* map = hdr.data() + atlas::hfsplus::k_bt_map_rec_offset;
    std::uint32_t set_bits = 0;
    for (std::uint32_t n = 0; n < after.total_nodes; ++n)
    {
        if ((map[n >> 3] & static_cast<std::uint8_t>(0x80u >> (n & 7u))) != 0)
        {
            ++set_bits;
        }
    }
    EXPECT_EQ(set_bits, after.total_nodes - after.free_nodes);
}

TEST_F(b_tree_test, sustained_churn_at_deep_index_reuses_reclaimed_nodes)
{
    // P2-11: prior tests exercise split (insert-only, reaching depth>=3) and
    // full-teardown reclaim (delete everything in one pass) in isolation,
    // but never interleave partial deletes with a deep tree, then more
    // inserts, to confirm reclaimed-node reuse and search correctness
    // survive that combination -- precisely the access pattern where
    // free-node-map/bitmap drift or stale-key bugs tend to hide.
    auto path_for = [](char* buf, std::size_t buf_size, int i) {
        std::snprintf(buf, buf_size, "/L%03d_XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX",
                      i);
    };

    char path[atlas::hfsplus::k_max_path_len];
    constexpr int k_total = 350;
    for (int i = 0; i < k_total; ++i)
    {
        path_for(path, sizeof(path), i);
        ASSERT_LT(std::strlen(path), atlas::hfsplus::k_max_path_len);
        ASSERT_EQ(m_vol.mkdir(path), atlas::hfsplus::k_fs_ok) << path << " i=" << i;
    }

    atlas::hfsplus::block_io& io = m_vol.get_block_io();
    atlas::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf nodes{};
    atlas::hfsplus::b_tree tree;
    tree.bind(&io, &fork, nodes.data());

    atlas::hfsplus::bt_header after_insert{};
    ASSERT_EQ(tree.read_header(after_insert), atlas::hfsplus::k_fs_ok);
    ASSERT_GE(after_insert.depth, 3u) << "test setup expects a deep index, matching "
                                         "InsertOverHundredRecordsCausesIndexSplitAndGrowsDepth";

    // Partial teardown: remove a contiguous middle range (not a full-pass).
    // Names sort lexicographically ("L100_..." < "L101_..." < ...), so a
    // contiguous range empties whichever leaves held exactly that range --
    // forcing real partial merges/node reclaim in the middle of the tree,
    // while leaves holding the untouched ranges on either side stay standing.
    std::array<bool, k_total> still_present{};
    still_present.fill(true);
    constexpr int k_delete_begin = 100;
    constexpr int k_delete_end = 250; // exclusive
    for (int i = k_delete_begin; i < k_delete_end; ++i)
    {
        path_for(path, sizeof(path), i);
        ASSERT_EQ(m_vol.remove(path), atlas::hfsplus::k_fs_ok) << path << " i=" << i;
        still_present[static_cast<std::size_t>(i)] = false;
    }

    atlas::hfsplus::bt_header after_delete{};
    ASSERT_EQ(tree.read_header(after_delete), atlas::hfsplus::k_fs_ok);
    EXPECT_GT(after_delete.free_nodes, after_insert.free_nodes)
        << "partial teardown should reclaim at least some nodes";

    // Create more entries so previously-reclaimed nodes are handed back out.
    constexpr int k_more_start = k_total;
    constexpr int k_more_count = 150;
    for (int i = k_more_start; i < k_more_start + k_more_count; ++i)
    {
        path_for(path, sizeof(path), i);
        ASSERT_EQ(m_vol.mkdir(path), atlas::hfsplus::k_fs_ok) << path << " i=" << i;
    }

    // Every surviving original entry, and every newly-created one, must
    // still resolve correctly; every deleted one must be genuinely gone.
    for (int i = 0; i < k_total; ++i)
    {
        path_for(path, sizeof(path), i);
        atlas::hfsplus::file_stat st{};
        if (still_present[static_cast<std::size_t>(i)])
        {
            EXPECT_EQ(m_vol.stat(path, st), atlas::hfsplus::k_fs_ok) << path << " i=" << i;
            EXPECT_TRUE((st.attributes & atlas::hfsplus::k_attr_directory) != 0);
        }
        else
        {
            EXPECT_EQ(m_vol.stat(path, st), atlas::hfsplus::k_fs_err_not_found)
                << path << " i=" << i;
        }
    }
    for (int i = k_more_start; i < k_more_start + k_more_count; ++i)
    {
        path_for(path, sizeof(path), i);
        atlas::hfsplus::file_stat st{};
        EXPECT_EQ(m_vol.stat(path, st), atlas::hfsplus::k_fs_ok) << path << " i=" << i;
    }

    // Free-node bitmap must exactly match the header's own accounting
    // (same consistency check as delete_all_records_in_leaf_collapses_and_reclaims_node).
    atlas::hfsplus::bt_header final_{};
    ASSERT_EQ(tree.read_header(final_), atlas::hfsplus::k_fs_ok);
    node_buf hdr_node{};
    read_raw_node(0, hdr_node);
    const std::uint8_t* map = hdr_node.data() + atlas::hfsplus::k_bt_map_rec_offset;
    std::uint32_t set_bits = 0;
    for (std::uint32_t n = 0; n < final_.total_nodes; ++n)
    {
        if ((map[n >> 3] & static_cast<std::uint8_t>(0x80u >> (n & 7u))) != 0)
        {
            ++set_bits;
        }
    }
    EXPECT_EQ(set_bits, final_.total_nodes - final_.free_nodes);
}

namespace
{
struct extend_test_ctx
{
    atlas::hfsplus::fork_data* fork = nullptr;
    std::uint16_t node_size = 0;
    std::uint32_t calls = 0;
    std::uint32_t last_add_nodes = 0;
};

std::int32_t extend_test_handler(void* ctx, std::uint32_t add_nodes)
{
    extend_test_ctx* c = static_cast<extend_test_ctx*>(ctx);
    ++c->calls;
    c->last_add_nodes = add_nodes;
    const std::uint32_t current_nodes =
        static_cast<std::uint32_t>(c->fork->logical_size / c->node_size);
    const std::uint64_t need = static_cast<std::uint64_t>(current_nodes + add_nodes) * c->node_size;
    const std::uint64_t capacity_bytes =
        static_cast<std::uint64_t>(c->fork->total_blocks) * atlas::hfsplus::k_default_block_size;
    if (need > capacity_bytes)
    {
        return atlas::hfsplus::k_fs_err_no_space;
    }
    c->fork->logical_size = need;
    return atlas::hfsplus::k_fs_ok;
}
} // namespace

TEST(b_tree, allocate_node_extends_within_map_capacity)
{
    // Physical fork holds 16 nodes; header claims only 3 used with no free nodes.
    atlas::hfsplus::test_support::init_test_disk(256);
    atlas::hfsplus::block_io io;
    io.bind(&atlas::hfsplus::test_support::g_test_disk, atlas::hfsplus::k_default_block_size, 0,
            &atlas::hfsplus::test_support::g_test_arena);

    constexpr std::uint16_t k_node_size = atlas::hfsplus::k_catalog_node_size;
    constexpr std::uint32_t k_phys_nodes = 16;
    atlas::hfsplus::fork_data fork{};
    fork.extents[0].start_block = 8;
    fork.extents[0].block_count = k_phys_nodes;
    fork.total_blocks = k_phys_nodes;
    fork.logical_size = static_cast<std::uint64_t>(3) * k_node_size;
    fork.clump_size = k_node_size;

    node_buf nodes{};
    atlas::hfsplus::b_tree tree;
    tree.bind(&io, &fork, nodes.data());

    atlas::hfsplus::bt_header hdr{};
    hdr.depth = 1;
    hdr.root = 1;
    hdr.leaf_records = 0;
    hdr.first_leaf = 1;
    hdr.last_leaf = 1;
    hdr.node_size = k_node_size;
    hdr.max_key_length = atlas::hfsplus::k_catalog_key_max_length;
    hdr.total_nodes = 3;
    hdr.free_nodes = 0;
    hdr.clump_size = k_node_size;
    hdr.btree_type = atlas::hfsplus::k_btree_type_hfs;
    hdr.key_compare_type = 0xCF;
    hdr.attributes =
        atlas::hfsplus::k_bt_big_keys_mask | atlas::hfsplus::k_bt_variable_index_keys_mask;
    ASSERT_EQ(tree.write_header(hdr), atlas::hfsplus::k_fs_ok);

    // write_header with free_nodes=0 marks nodes 0..2 used in the map.
    ASSERT_EQ(tree.read_header(hdr), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(hdr.total_nodes, 3u);
    EXPECT_EQ(hdr.free_nodes, 0u);
    EXPECT_EQ(tree.allocate_node(), 0u) << "no extend handler yet";

    extend_test_ctx ctx{};
    ctx.fork = &fork;
    ctx.node_size = k_node_size;
    tree.set_extend_handler(extend_test_handler, &ctx);

    const std::uint32_t before_total = hdr.total_nodes;
    const std::uint32_t n = tree.allocate_node();
    ASSERT_NE(n, 0u);
    EXPECT_EQ(n, 3u) << "first newly extended free node";
    EXPECT_EQ(ctx.calls, 1u);
    EXPECT_GE(ctx.last_add_nodes, 8u);

    ASSERT_EQ(tree.read_header(hdr), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(hdr.total_nodes, before_total + ctx.last_add_nodes);
    EXPECT_EQ(hdr.free_nodes, ctx.last_add_nodes - 1);
    EXPECT_EQ(fork.logical_size, static_cast<std::uint64_t>(hdr.total_nodes) * k_node_size);

    // New map bits beyond the old total must be free (clear) except the allocated node.
    node_buf raw{};
    ASSERT_EQ(atlas::hfsplus::extent_map::read_fork(io, fork, 0, raw.data(), k_node_size),
              atlas::hfsplus::k_fs_ok);
    const std::uint8_t* map = raw.data() + atlas::hfsplus::k_bt_map_rec_offset;
    for (std::uint32_t i = 0; i < hdr.total_nodes; ++i)
    {
        const bool used = (map[i >> 3] & static_cast<std::uint8_t>(0x80u >> (i & 7u))) != 0;
        if (i < 3 || i == n)
        {
            EXPECT_TRUE(used) << "node " << i;
        }
        else
        {
            EXPECT_FALSE(used) << "node " << i;
        }
    }
}

TEST(b_tree, allocate_node_creates_map_node_past_header_capacity)
{
    // node_size=512 => header map capacity 2048; force growth into k_node_map chain.
    constexpr std::uint16_t k_node_size = 512;
    const std::uint32_t header_cap = atlas::hfsplus::b_tree::map_record_capacity(k_node_size);
    const std::uint32_t map_node_bits = atlas::hfsplus::b_tree::map_node_bit_capacity(k_node_size);
    ASSERT_EQ(header_cap, 2048u);
    ASSERT_GT(map_node_bits, 0u);

    // Allocation blocks are 4096 bytes; each holds 8 nodes of 512.
    const std::uint32_t k_phys_nodes = header_cap + 64;
    const std::uint32_t phys_blocks =
        (k_phys_nodes * k_node_size + atlas::hfsplus::k_default_block_size - 1) /
        atlas::hfsplus::k_default_block_size;
    atlas::hfsplus::test_support::init_test_disk(4096);
    atlas::hfsplus::block_io io;
    io.bind(&atlas::hfsplus::test_support::g_test_disk, atlas::hfsplus::k_default_block_size, 0,
            &atlas::hfsplus::test_support::g_test_arena);

    atlas::hfsplus::fork_data fork{};
    fork.extents[0].start_block = 8;
    fork.extents[0].block_count = phys_blocks;
    fork.total_blocks = phys_blocks;
    fork.logical_size = static_cast<std::uint64_t>(header_cap) * k_node_size;
    fork.clump_size = k_node_size;

    std::array<std::uint8_t, atlas::hfsplus::k_max_node_size> node_buf{};
    atlas::hfsplus::b_tree tree;
    tree.bind(&io, &fork, node_buf.data());

    atlas::hfsplus::bt_header hdr{};
    hdr.depth = 1;
    hdr.root = 1;
    hdr.first_leaf = 1;
    hdr.last_leaf = 1;
    hdr.node_size = k_node_size;
    hdr.max_key_length = atlas::hfsplus::k_catalog_key_max_length;
    hdr.total_nodes = header_cap;
    hdr.free_nodes = 0;
    hdr.clump_size = k_node_size;
    hdr.btree_type = atlas::hfsplus::k_btree_type_hfs;
    hdr.key_compare_type = 0xCF;
    hdr.attributes =
        atlas::hfsplus::k_bt_big_keys_mask | atlas::hfsplus::k_bt_variable_index_keys_mask;
    ASSERT_EQ(tree.write_header(hdr), atlas::hfsplus::k_fs_ok);

    // Exhausted with no extender.
    EXPECT_EQ(tree.allocate_node(), 0u);

    extend_test_ctx ctx{};
    ctx.fork = &fork;
    ctx.node_size = k_node_size;
    tree.set_extend_handler(extend_test_handler, &ctx);

    const std::uint32_t n = tree.allocate_node();
    ASSERT_NE(n, 0u);
    EXPECT_EQ(n, header_cap + 1u) << "first free data node after new map node at headerCap";
    EXPECT_EQ(ctx.calls, 1u);
    EXPECT_GE(ctx.last_add_nodes, 9u); // >= 8 data + 1 map

    ASSERT_EQ(tree.read_header(hdr), atlas::hfsplus::k_fs_ok);
    EXPECT_GT(hdr.total_nodes, header_cap);
    EXPECT_EQ(hdr.free_nodes, ctx.last_add_nodes - 2u); // map + allocated data used

    // Header f_link points at the map node.
    std::array<std::uint8_t, k_node_size> header_raw{};
    ASSERT_EQ(atlas::hfsplus::extent_map::read_fork(io, fork, 0, header_raw.data(), k_node_size),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(header_raw[8], atlas::hfsplus::k_node_header);
    const std::uint32_t map_node_num = atlas::hfsplus::load_be32(header_raw.data());
    EXPECT_EQ(map_node_num, header_cap);

    std::array<std::uint8_t, k_node_size> map_raw{};
    ASSERT_EQ(atlas::hfsplus::extent_map::read_fork(
                  io, fork, static_cast<std::uint64_t>(map_node_num) * k_node_size, map_raw.data(),
                  k_node_size),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(map_raw[8], atlas::hfsplus::k_node_map);
    EXPECT_EQ(atlas::hfsplus::load_be32(map_raw.data()), 0u) << "last map node fLink is zero";

    const std::uint32_t n2 = tree.allocate_node();
    ASSERT_NE(n2, 0u);
    EXPECT_EQ(n2, header_cap + 2u);
}

TEST_F(b_tree_test, hostile_num_records_rejected_on_read)
{
    ASSERT_EQ(m_vol.mkdir("/a"), atlas::hfsplus::k_fs_ok);

    atlas::hfsplus::block_io& io = m_vol.get_block_io();
    atlas::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf scratch{};
    atlas::hfsplus::b_tree tree;
    tree.bind(&io, &fork, scratch.data());
    atlas::hfsplus::bt_header hdr{};
    ASSERT_EQ(tree.read_header(hdr), atlas::hfsplus::k_fs_ok);

    node_buf node{};
    read_raw_node(hdr.root, node);
    ASSERT_EQ(node[8], atlas::hfsplus::k_node_leaf)
        << "test expects the catalog root to still be a leaf";

    // Corrupt num_records (big-endian u16 at descriptor offset 10) to an
    // absurd value that, pre-fix, drove record_offset()'s offset-table
    // arithmetic out of the node buffer's bounds.
    node[10] = 0xFF;
    node[11] = 0xFF;
    write_raw_node(hdr.root, node);

    atlas::hfsplus::file_stat st{};
    EXPECT_EQ(m_vol.stat("/a", st), atlas::hfsplus::k_fs_err_corrupt);
}

TEST_F(b_tree_test, hostile_key_length_rejected_on_read)
{
    ASSERT_EQ(m_vol.mkdir("/a"), atlas::hfsplus::k_fs_ok);

    atlas::hfsplus::block_io& io = m_vol.get_block_io();
    atlas::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf scratch{};
    atlas::hfsplus::b_tree tree;
    tree.bind(&io, &fork, scratch.data());
    atlas::hfsplus::bt_header hdr{};
    ASSERT_EQ(tree.read_header(hdr), atlas::hfsplus::k_fs_ok);

    node_buf node{};
    read_raw_node(hdr.root, node);
    ASSERT_EQ(node[8], atlas::hfsplus::k_node_leaf)
        << "test expects the catalog root to still be a leaf";
    const std::uint16_t rec_off = raw_record_offset(node, 0);
    ASSERT_LT(static_cast<std::uint32_t>(rec_off) + 1u, node.size());

    // Corrupt record 0's self-reported key length (big-endian u16 stored at
    // its own offset) to a value that, pre-fix, made record_key() hand callers
    // a key far longer than the space actually remaining in the node.
    node[rec_off] = 0xFF;
    node[rec_off + 1] = 0xFE;
    write_raw_node(hdr.root, node);

    atlas::hfsplus::file_stat st{};
    EXPECT_EQ(m_vol.stat("/a", st), atlas::hfsplus::k_fs_err_corrupt);
}

TEST_F(b_tree_test, hostile_zero_length_record_data_rejected_on_read)
{
    // P2-3: Catalog::lookup_utf16 read the 2-byte record type via load_be16(data)
    // before verifying the matched record's data_len was at least 2 bytes. A
    // corrupted node whose last record's data length collapses to 0 or 1 (by
    // corrupting the offset-table's free-space-boundary entry) must be
    // rejected rather than reading past the record's own declared extent.
    ASSERT_EQ(m_vol.mkdir("/a"), atlas::hfsplus::k_fs_ok);

    // "a"'s own CNID is higher than every other CNID present (root's fixed
    // reserved CNIDs), and its thread record's key (a_cnid, "") is the only
    // member of the highest-parent_id group in the leaf -- catalog keys sort
    // by parent_id first, so this is unambiguously the last record in the
    // node regardless of exactly which other entries format() created.
    atlas::hfsplus::catalog_lookup_result a_lr{};
    ASSERT_EQ(m_vol.get_catalog().lookup(atlas::hfsplus::k_cn_root_folder, "a", a_lr),
              atlas::hfsplus::k_fs_ok);
    const std::uint32_t a_cnid = a_lr.cnid;

    atlas::hfsplus::block_io& io = m_vol.get_block_io();
    atlas::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf scratch{};
    atlas::hfsplus::b_tree tree;
    tree.bind(&io, &fork, scratch.data());
    atlas::hfsplus::bt_header hdr{};
    ASSERT_EQ(tree.read_header(hdr), atlas::hfsplus::k_fs_ok);

    node_buf node{};
    read_raw_node(hdr.root, node);
    ASSERT_EQ(node[8], atlas::hfsplus::k_node_leaf)
        << "test expects the catalog root to still be a leaf";

    const std::uint16_t num_records = atlas::hfsplus::load_be16(node.data() + 10);
    ASSERT_GT(num_records, 0);
    const std::uint16_t last_idx = static_cast<std::uint16_t>(num_records - 1);
    const std::uint16_t last_rec_off = raw_record_offset(node, last_idx);
    const std::uint16_t last_key_len = atlas::hfsplus::load_be16(node.data() + last_rec_off);
    ASSERT_EQ(atlas::hfsplus::load_be32(node.data() + last_rec_off + 2), a_cnid)
        << "test expects folder \"a\"'s thread record to be the last record in the leaf";
    const std::uint16_t last_data_off =
        static_cast<std::uint16_t>((last_rec_off + 2u + last_key_len + 1u) & ~1u);

    // Shrink only the last record's data length to 1 byte by moving the
    // free-space-boundary offset-table entry (index num_records) -- this
    // touches no other record's key or data.
    atlas::hfsplus::store_be16(node.data() + atlas::hfsplus::k_catalog_node_size -
                                   2 * (static_cast<std::uint32_t>(num_records) + 1),
                               static_cast<std::uint16_t>(last_data_off + 1));
    write_raw_node(hdr.root, node);

    atlas::hfsplus::catalog_thread_record thread{};
    EXPECT_EQ(m_vol.get_catalog().lookup_thread(a_cnid, thread), atlas::hfsplus::k_fs_err_corrupt);
}

namespace
{
int compare_u32_be_keys(const std::uint8_t* a, std::uint16_t, const std::uint8_t* b, std::uint16_t,
                        void*)
{
    const std::uint32_t av = atlas::hfsplus::load_be32(a);
    const std::uint32_t bv = atlas::hfsplus::load_be32(b);
    if (av < bv)
    {
        return -1;
    }
    if (av > bv)
    {
        return 1;
    }
    return 0;
}
} // namespace

TEST(b_tree, delete_emptying_intermediate_index_node_stays_searchable)
{
    // A synthetic tree with plain 4-byte keys and a small node size, built
    // directly on BTree (bypassing Catalog) so record packing is dense and a
    // moderate insert count reliably forces a real multi-level index
    // (depth >= 3, i.e. at least one non-root index level between root and
    // leaves) without any permanent catalog bookkeeping records to interfere.
    constexpr std::uint16_t k_node_size = 512;
    constexpr std::uint32_t k_phys_nodes = 4096;
    atlas::hfsplus::test_support::init_test_disk(65536);
    atlas::hfsplus::block_io io;
    io.bind(&atlas::hfsplus::test_support::g_test_disk, atlas::hfsplus::k_default_block_size, 0,
            &atlas::hfsplus::test_support::g_test_arena);

    const std::uint32_t phys_blocks =
        (k_phys_nodes * k_node_size + atlas::hfsplus::k_default_block_size - 1) /
        atlas::hfsplus::k_default_block_size;
    atlas::hfsplus::fork_data fork{};
    fork.extents[0].start_block = 8;
    fork.extents[0].block_count = phys_blocks;
    fork.total_blocks = phys_blocks;
    fork.clump_size = 32u * k_node_size; // extend in batches, not 1 node at a time
    // Bootstrap with the header's full inline map capacity already
    // pre-provisioned as free (matching map_record_capacity(k_node_size)) so
    // ordinary inserts can split freely without ever needing node-map growth
    // -- that mechanism is orthogonal to what this test exercises.
    const std::uint32_t k_initial_nodes = atlas::hfsplus::b_tree::map_record_capacity(k_node_size);
    fork.logical_size = static_cast<std::uint64_t>(k_initial_nodes) * k_node_size;

    std::array<std::uint8_t, atlas::hfsplus::k_max_node_size> node_buf{};
    atlas::hfsplus::b_tree tree;
    tree.bind(&io, &fork, node_buf.data());

    atlas::hfsplus::bt_header hdr{};
    hdr.depth = 1;
    hdr.root = 1;
    hdr.first_leaf = 1;
    hdr.last_leaf = 1;
    hdr.node_size = k_node_size;
    hdr.max_key_length = 16;
    hdr.total_nodes = k_initial_nodes;
    hdr.free_nodes = k_initial_nodes - 2u; // node 0 = header, node 1 = first leaf
    hdr.clump_size = 32u * k_node_size;
    hdr.btree_type = atlas::hfsplus::k_btree_type_hfs;
    hdr.key_compare_type = 0xCF;
    hdr.attributes =
        atlas::hfsplus::k_bt_big_keys_mask | atlas::hfsplus::k_bt_variable_index_keys_mask;
    ASSERT_EQ(tree.write_header(hdr), atlas::hfsplus::k_fs_ok);

    // write_header only initializes node 0 (the header); seed node 1 as the
    // tree's first, empty leaf.
    std::array<std::uint8_t, k_node_size> empty_leaf{};
    atlas::hfsplus::store_be32(empty_leaf.data() + 0, 0); // f_link
    atlas::hfsplus::store_be32(empty_leaf.data() + 4, 0); // b_link
    empty_leaf[8] = atlas::hfsplus::k_node_leaf;
    empty_leaf[9] = 0;
    atlas::hfsplus::store_be16(empty_leaf.data() + 10, 0); // num_records
    atlas::hfsplus::store_be16(empty_leaf.data() + k_node_size - 2,
                               atlas::hfsplus::k_bt_node_desc_size);
    ASSERT_EQ(atlas::hfsplus::extent_map::write_fork(io, fork, k_node_size, empty_leaf.data(),
                                                     k_node_size),
              atlas::hfsplus::k_fs_ok);

    extend_test_ctx extend_ctx{};
    extend_ctx.fork = &fork;
    extend_ctx.node_size = k_node_size;
    tree.set_extend_handler(extend_test_handler, &extend_ctx);

    constexpr std::uint32_t k_total = 2000;
    for (std::uint32_t i = 0; i < k_total; ++i)
    {
        std::array<std::uint8_t, 4> key{};
        atlas::hfsplus::store_be32(key.data(), i);
        ASSERT_EQ(tree.insert(key.data(), 4, key.data(), 4, compare_u32_be_keys, nullptr),
                  atlas::hfsplus::k_fs_ok)
            << "i=" << i;
    }

    atlas::hfsplus::bt_header after_insert{};
    ASSERT_EQ(tree.read_header(after_insert), atlas::hfsplus::k_fs_ok);
    ASSERT_GE(after_insert.depth, 3u)
        << "test needs a multi-level index to exercise a non-root collapse";

    // Delete a large contiguous prefix of the keyspace -- enough to fully
    // drain whole intermediate index nodes, not just leaves -- leaving a
    // tail of surviving keys.
    constexpr std::uint32_t k_delete_up_to = 1800;
    for (std::uint32_t i = 0; i < k_delete_up_to; ++i)
    {
        std::array<std::uint8_t, 4> key{};
        atlas::hfsplus::store_be32(key.data(), i);
        ASSERT_EQ(tree.remove(key.data(), 4, compare_u32_be_keys, nullptr), atlas::hfsplus::k_fs_ok)
            << "i=" << i;
    }

    // The surviving tail must still resolve.
    for (std::uint32_t i = k_delete_up_to; i < k_total; ++i)
    {
        std::array<std::uint8_t, 4> key{};
        atlas::hfsplus::store_be32(key.data(), i);
        std::uint32_t node_num = 0;
        std::uint16_t rec_idx = 0;
        bool found = false;
        ASSERT_EQ(
            tree.search(key.data(), 4, compare_u32_be_keys, nullptr, node_num, rec_idx, found),
            atlas::hfsplus::k_fs_ok)
            << "i=" << i;
        EXPECT_TRUE(found) << "i=" << i;
    }

    // The actual regression: a lookup for a now-deleted key whose position
    // used to route through a since-emptied intermediate index node must
    // land on a clean "not found" (k_fs_ok, found=false) -- pre-fix, that
    // stale grandparent pointer routes the search straight into the
    // orphaned, empty index node, which returns k_fs_err_corrupt instead.
    for (std::uint32_t i : {0u, 50u, 100u, 150u, 200u, 250u, 300u, k_delete_up_to - 1u})
    {
        std::array<std::uint8_t, 4> key{};
        atlas::hfsplus::store_be32(key.data(), i);
        std::uint32_t node_num = 0;
        std::uint16_t rec_idx = 0;
        bool found = false;
        EXPECT_EQ(
            tree.search(key.data(), 4, compare_u32_be_keys, nullptr, node_num, rec_idx, found),
            atlas::hfsplus::k_fs_ok)
            << "i=" << i;
        EXPECT_FALSE(found) << "i=" << i;
    }

    // The tree must still accept new inserts after the collapse.
    std::array<std::uint8_t, 4> fresh_key{};
    atlas::hfsplus::store_be32(fresh_key.data(), k_total + 1u);
    ASSERT_EQ(tree.insert(fresh_key.data(), 4, fresh_key.data(), 4, compare_u32_be_keys, nullptr),
              atlas::hfsplus::k_fs_ok);
    std::uint32_t node_num = 0;
    std::uint16_t rec_idx = 0;
    bool found = false;
    ASSERT_EQ(
        tree.search(fresh_key.data(), 4, compare_u32_be_keys, nullptr, node_num, rec_idx, found),
        atlas::hfsplus::k_fs_ok);
    EXPECT_TRUE(found);
}

TEST_F(b_tree_test, eight_kib_node_splits_at_255_record_limit)
{
    constexpr std::uint16_t k_node_size = 8192;
    constexpr std::uint32_t k_initial_nodes = 8;

    atlas::hfsplus::test_support::init_test_disk(4096);
    atlas::hfsplus::block_io io{};
    io.bind(&atlas::hfsplus::test_support::g_test_disk, 4096, 0U,
            &atlas::hfsplus::test_support::g_test_arena);

    atlas::hfsplus::fork_data fork{};
    fork.extents[0].start_block = 0;
    fork.extents[0].block_count = (k_initial_nodes * k_node_size) / 4096;
    fork.total_blocks = fork.extents[0].block_count;
    fork.logical_size = static_cast<std::uint64_t>(k_initial_nodes) * k_node_size;

    std::array<std::uint8_t, atlas::hfsplus::k_max_node_size> node_buf{};
    atlas::hfsplus::b_tree tree{};
    tree.bind(&io, &fork, node_buf.data());

    atlas::hfsplus::bt_header hdr{};
    hdr.depth = 1;
    hdr.root = 1;
    hdr.leaf_records = 0;
    hdr.first_leaf = 1;
    hdr.last_leaf = 1;
    hdr.node_size = k_node_size;
    hdr.max_key_length = 4;
    hdr.total_nodes = k_initial_nodes;
    hdr.free_nodes = k_initial_nodes - 2;
    hdr.clump_size = k_node_size;
    ASSERT_EQ(tree.write_header(hdr), atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, k_node_size> empty_leaf{};
    empty_leaf[8] = atlas::hfsplus::k_node_leaf;
    empty_leaf[9] = 1;
    atlas::hfsplus::store_be16(empty_leaf.data() + k_node_size - 2,
                               atlas::hfsplus::k_bt_node_desc_size);
    ASSERT_EQ(atlas::hfsplus::extent_map::write_fork(io, fork, k_node_size, empty_leaf.data(),
                                                     k_node_size),
              atlas::hfsplus::k_fs_ok);

    // Insert 300 small (4-byte key, 4-byte data) records into an 8 KiB node.
    // Pre-fix: free_space() ignored the 255-record cap and failed at record 256 with
    // k_fs_err_no_space.
    constexpr std::uint32_t k_total = 300;
    for (std::uint32_t i = 0; i < k_total; ++i)
    {
        std::array<std::uint8_t, 4> key{};
        atlas::hfsplus::store_be32(key.data(), i);
        ASSERT_EQ(tree.insert(key.data(), 4, key.data(), 4, compare_u32_be_keys, nullptr),
                  atlas::hfsplus::k_fs_ok)
            << "i=" << i;
    }

    atlas::hfsplus::bt_header after{};
    ASSERT_EQ(tree.read_header(after), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(after.leaf_records, k_total);
    EXPECT_GE(after.depth, 2u);

    for (std::uint32_t i = 0; i < k_total; ++i)
    {
        std::array<std::uint8_t, 4> key{};
        atlas::hfsplus::store_be32(key.data(), i);
        std::uint32_t node_num = 0;
        std::uint16_t rec_idx = 0;
        bool found = false;
        ASSERT_EQ(
            tree.search(key.data(), 4, compare_u32_be_keys, nullptr, node_num, rec_idx, found),
            atlas::hfsplus::k_fs_ok);
        EXPECT_TRUE(found) << "i=" << i;
    }
}

TEST_F(b_tree_test, delete_record_zero_updates_parent_index_key)
{
    constexpr std::uint16_t k_node_size = 512;
    constexpr std::uint32_t k_initial_nodes = 32;

    atlas::hfsplus::test_support::init_test_disk(4096);
    atlas::hfsplus::block_io io{};
    io.bind(&atlas::hfsplus::test_support::g_test_disk, 4096, 0U,
            &atlas::hfsplus::test_support::g_test_arena);

    atlas::hfsplus::fork_data fork{};
    fork.extents[0].start_block = 0;
    fork.extents[0].block_count = (k_initial_nodes * k_node_size + 4095) / 4096;
    fork.total_blocks = fork.extents[0].block_count;
    fork.logical_size = static_cast<std::uint64_t>(k_initial_nodes) * k_node_size;

    std::array<std::uint8_t, atlas::hfsplus::k_max_node_size> node_buf{};
    atlas::hfsplus::b_tree tree{};
    tree.bind(&io, &fork, node_buf.data());

    atlas::hfsplus::bt_header hdr{};
    hdr.depth = 1;
    hdr.root = 1;
    hdr.leaf_records = 0;
    hdr.first_leaf = 1;
    hdr.last_leaf = 1;
    hdr.node_size = k_node_size;
    hdr.max_key_length = 4;
    hdr.total_nodes = k_initial_nodes;
    hdr.free_nodes = k_initial_nodes - 2;
    hdr.clump_size = k_node_size;
    ASSERT_EQ(tree.write_header(hdr), atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, k_node_size> empty_leaf{};
    empty_leaf[8] = atlas::hfsplus::k_node_leaf;
    empty_leaf[9] = 1;
    atlas::hfsplus::store_be16(empty_leaf.data() + k_node_size - 2,
                               atlas::hfsplus::k_bt_node_desc_size);
    ASSERT_EQ(atlas::hfsplus::extent_map::write_fork(io, fork, k_node_size, empty_leaf.data(),
                                                     k_node_size),
              atlas::hfsplus::k_fs_ok);

    // Insert even keys 2, 4, 6, ..., 160 to force multiple leaf splits.
    for (std::uint32_t i = 1; i <= 80; ++i)
    {
        std::array<std::uint8_t, 4> key{};
        atlas::hfsplus::store_be32(key.data(), i * 2u);
        ASSERT_EQ(tree.insert(key.data(), 4, key.data(), 4, compare_u32_be_keys, nullptr),
                  atlas::hfsplus::k_fs_ok);
    }

    atlas::hfsplus::bt_header split_hdr{};
    ASSERT_EQ(tree.read_header(split_hdr), atlas::hfsplus::k_fs_ok);
    ASSERT_GE(split_hdr.depth, 2u);

    // Read root index and grab record 1's key (first key of second child).
    ASSERT_EQ(tree.read_node(split_hdr.root), atlas::hfsplus::k_fs_ok);
    ASSERT_GE(tree.current_node_record_count(), 2u);
    std::uint16_t klen = 0;
    const std::uint8_t* kptr = tree.record_key(1, klen);
    ASSERT_NE(kptr, nullptr);
    ASSERT_EQ(klen, 4u);
    const std::uint32_t second_child_first_key = atlas::hfsplus::load_be32(kptr);

    // Delete that exact record 0 from the second child leaf.
    std::array<std::uint8_t, 4> del_key{};
    atlas::hfsplus::store_be32(del_key.data(), second_child_first_key);
    ASSERT_EQ(tree.remove(del_key.data(), 4, compare_u32_be_keys, nullptr),
              atlas::hfsplus::k_fs_ok);

    // Root index record 1's separator key must now be updated to second_child_first_key + 2.
    ASSERT_EQ(tree.read_node(split_hdr.root), atlas::hfsplus::k_fs_ok);
    kptr = tree.record_key(1, klen);
    ASSERT_NE(kptr, nullptr);
    EXPECT_EQ(atlas::hfsplus::load_be32(kptr), second_child_first_key + 2u);

    // Searching for the deleted key must return not found, and all other keys must remain found.
    std::uint32_t node_num = 0;
    std::uint16_t rec_idx = 0;
    bool found = false;
    ASSERT_EQ(
        tree.search(del_key.data(), 4, compare_u32_be_keys, nullptr, node_num, rec_idx, found),
        atlas::hfsplus::k_fs_ok);
    EXPECT_FALSE(found);

    for (std::uint32_t i = 1; i <= 80; ++i)
    {
        const std::uint32_t v = i * 2u;
        if (v == second_child_first_key)
        {
            continue;
        }
        std::array<std::uint8_t, 4> key{};
        atlas::hfsplus::store_be32(key.data(), v);
        ASSERT_EQ(
            tree.search(key.data(), 4, compare_u32_be_keys, nullptr, node_num, rec_idx, found),
            atlas::hfsplus::k_fs_ok);
        EXPECT_TRUE(found) << "v=" << v;
    }
}
