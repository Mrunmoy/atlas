// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/b_tree.hpp"
#include "fs/hfsplus/catalog.hpp"
#include "fs/hfsplus/endian.hpp"
#include "fs/hfsplus/extents.hpp"
#include "fs/hfsplus/hfs_plus_volume.hpp"
#include "fs/hfsplus/on_disk.hpp"
#include "mock_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstring>

// ── file-local ───────────────────────────────────────────────
namespace
{
using node_buf = std::array<std::uint8_t, elysium::fs::hfsplus::k_catalog_node_size>;

// ── fixture ──────────────────────────────────────────────────
class b_tree_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        elysium::test::init_mock_disk(2048);
        ASSERT_EQ(m_vol.bind(&elysium::test::g_mock_block_dev), elysium::fs::k_fs_ok);
        ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
        ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    }

    void TearDown() override
    {
        if (m_vol.is_mounted())
        {
            const std::int32_t unmounted = m_vol.unmount();
            EXPECT_TRUE(unmounted == elysium::fs::k_fs_ok ||
                        unmounted == elysium::fs::k_fs_err_not_mounted);
        }
    }

    // Reads a catalog node straight off the mock disk so assertions see the
    // real on-disk bytes rather than anything the BTree accessors derive.
    void read_raw_node(std::uint32_t node_num, node_buf& out)
    {
        const std::uint64_t offset =
            static_cast<std::uint64_t>(node_num) * elysium::fs::hfsplus::k_catalog_node_size;
        ASSERT_EQ(elysium::fs::hfsplus::extent_map::read_fork(
                      m_vol.get_block_io(), m_vol.get_volume_header().catalog_file, offset,
                      out.data(), elysium::fs::hfsplus::k_catalog_node_size),
                  elysium::fs::k_fs_ok);
    }

    static std::uint16_t raw_record_offset(const node_buf& node, std::uint16_t index)
    {
        return elysium::fs::hfsplus::load_be16(
            node.data() + elysium::fs::hfsplus::k_catalog_node_size - 2 * (index + 1));
    }

    // Writes a catalog node's raw bytes straight to the mock disk, bypassing
    // BTree entirely, so tests can inject a hostile/corrupted node exactly as
    // a bad SD card or crafted foreign volume would present one.
    void write_raw_node(std::uint32_t node_num, const node_buf& in)
    {
        const std::uint64_t offset =
            static_cast<std::uint64_t>(node_num) * elysium::fs::hfsplus::k_catalog_node_size;
        ASSERT_EQ(elysium::fs::hfsplus::extent_map::write_fork(
                      m_vol.get_block_io(), m_vol.get_volume_header().catalog_file, offset,
                      in.data(), elysium::fs::hfsplus::k_catalog_node_size),
                  elysium::fs::k_fs_ok);
    }

    elysium::fs::hfsplus::hfs_plus_volume m_vol;
};
} // namespace

// ── cases ────────────────────────────────────────────────────
TEST_F(b_tree_test, search_finds_root_folder_record)
{
    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/", st), elysium::fs::k_fs_ok);
    EXPECT_TRUE((st.attributes & elysium::fs::k_attr_directory) != 0);
}

TEST_F(b_tree_test, insert_many_keys_via_catalog_forces_search)
{
    for (std::uint32_t i = 0; i < 40; ++i)
    {
        char path[32];
        std::snprintf(path, sizeof(path), "/file%03u.txt", i);
        const std::int32_t h = m_vol.open(path, elysium::fs::k_fs_create | elysium::fs::k_fs_write);
        ASSERT_GE(h, 0) << path;
        const std::uint8_t byte = static_cast<std::uint8_t>(i);
        ASSERT_EQ(m_vol.write(h, &byte, 1), 1);
        ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
    }

    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);

    for (std::uint32_t i = 0; i < 40; ++i)
    {
        char path[32];
        std::snprintf(path, sizeof(path), "/file%03u.txt", i);
        elysium::fs::file_stat st{};
        EXPECT_EQ(m_vol.stat(path, st), elysium::fs::k_fs_ok);
        EXPECT_EQ(st.size, 1u);
    }

    char last_path[32];
    std::snprintf(last_path, sizeof(last_path), "/file039.txt");
    const std::int32_t h = m_vol.open(last_path, elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);
    std::uint8_t byte = 0;
    EXPECT_EQ(m_vol.read(h, &byte, 1), 1);
    EXPECT_EQ(byte, 39u);
    EXPECT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
}

TEST_F(b_tree_test, direct_b_tree_insert_and_search)
{
    elysium::fs::hfsplus::block_io& io = m_vol.get_block_io();
    elysium::fs::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    std::array<std::uint8_t, elysium::fs::hfsplus::k_catalog_node_size> node_buf{};

    elysium::fs::hfsplus::b_tree tree;
    tree.bind(&io, &fork, node_buf.data());

    elysium::fs::hfsplus::bt_header hdr{};
    ASSERT_EQ(tree.read_header(hdr), elysium::fs::k_fs_ok);
    EXPECT_EQ(hdr.root, 1u);
    EXPECT_GE(hdr.depth, 1u);

    std::array<std::uint16_t, 4> name_be = {0x0061, 0x0062, 0x0063, 0x0064};
    std::array<std::uint8_t, 520> key{};
    std::uint16_t key_len = 0;
    ASSERT_EQ(elysium::fs::hfsplus::catalog::encode_catalog_key(
                  elysium::fs::hfsplus::k_cn_root_folder, name_be.data(), 4, key.data(),
                  static_cast<std::uint16_t>(key.size()), key_len),
              elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::catalog_file_record rec{};
    rec.file_id = 99;
    std::array<std::uint8_t, 512> rec_buf{};
    std::uint16_t rec_len = 0;
    ASSERT_EQ(elysium::fs::hfsplus::catalog::encode_file_record(
                  rec, rec_buf.data(), static_cast<std::uint16_t>(rec_buf.size()), rec_len),
              elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::catalog_compare_ctx ctx{};
    ctx.case_sensitive = false;
    ASSERT_EQ(tree.insert(key.data(), key_len, rec_buf.data(), rec_len,
                          elysium::fs::hfsplus::catalog::catalog_key_compare, &ctx),
              elysium::fs::k_fs_ok);

    std::uint32_t node_num = 0;
    std::uint16_t rec_index = 0;
    bool found = false;
    ASSERT_EQ(tree.search(key.data(), key_len, elysium::fs::hfsplus::catalog::catalog_key_compare,
                          &ctx, node_num, rec_index, found),
              elysium::fs::k_fs_ok);
    EXPECT_TRUE(found);
}

TEST_F(b_tree_test, header_node_uses_tn1150_three_record_layout)
{
    node_buf node{};
    read_raw_node(0, node);

    // BTNodeDescriptor: no siblings, kind = header, height 0, 3 records.
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(node.data() + 0), 0u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(node.data() + 4), 0u);
    EXPECT_EQ(node[8], elysium::fs::hfsplus::k_node_header);
    EXPECT_EQ(node[9], 0);
    EXPECT_EQ(elysium::fs::hfsplus::load_be16(node.data() + 10),
              elysium::fs::hfsplus::k_bt_header_node_records);

    // Header record at 14, user data record at 120, map record at 248, and the
    // free-space offset closes the node just above the offset table.
    EXPECT_EQ(raw_record_offset(node, 0), elysium::fs::hfsplus::k_bt_node_desc_size);
    EXPECT_EQ(raw_record_offset(node, 1), elysium::fs::hfsplus::k_bt_header_data_offset);
    EXPECT_EQ(raw_record_offset(node, 2), elysium::fs::hfsplus::k_bt_map_rec_offset);
    EXPECT_EQ(raw_record_offset(node, 3), elysium::fs::hfsplus::k_catalog_node_size - 8);
}

TEST_F(b_tree_test, header_record_fields_are_at_tn1150_offsets)
{
    node_buf node{};
    read_raw_node(0, node);
    const std::uint8_t* h = node.data() + elysium::fs::hfsplus::k_bt_node_desc_size;

    EXPECT_EQ(elysium::fs::hfsplus::load_be16(h + 18), elysium::fs::hfsplus::k_catalog_node_size);
    EXPECT_EQ(elysium::fs::hfsplus::load_be16(h + 20),
              elysium::fs::hfsplus::k_catalog_key_max_length);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(h + 22),
              elysium::fs::hfsplus::k_format_catalog_nodes);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(h + 26),
              elysium::fs::hfsplus::k_format_catalog_nodes - 2);
    // btree_type at 36, key_compare_type at 37, attributes at 38 -- not 33/34.
    EXPECT_EQ(h[36], elysium::fs::hfsplus::k_btree_type_hfs);
    EXPECT_EQ(h[37], 0xCF);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(h + 38),
              elysium::fs::hfsplus::k_bt_big_keys_mask |
                  elysium::fs::hfsplus::k_bt_variable_index_keys_mask);
}

TEST_F(b_tree_test, header_node_map_record_marks_used_nodes)
{
    node_buf node{};
    read_raw_node(0, node);
    const std::uint8_t* map = node.data() + elysium::fs::hfsplus::k_bt_map_rec_offset;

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

    ASSERT_EQ(node[8], elysium::fs::hfsplus::k_node_leaf);
    ASSERT_EQ(elysium::fs::hfsplus::load_be16(node.data() + 10), 4u);

    const std::uint16_t rec0 = raw_record_offset(node, 0);
    EXPECT_EQ(rec0, elysium::fs::hfsplus::k_bt_node_desc_size);

    const std::uint16_t key_len = elysium::fs::hfsplus::load_be16(node.data() + rec0);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(node.data() + rec0 + 2),
              elysium::fs::hfsplus::k_cn_root_parent);

    const std::uint16_t data_off = static_cast<std::uint16_t>(rec0 + 2 + key_len);
    ASSERT_EQ(data_off % 2, 0);
    // Under the old framing this held the u16 data length instead.
    EXPECT_EQ(static_cast<std::int16_t>(elysium::fs::hfsplus::load_be16(node.data() + data_off)),
              elysium::fs::hfsplus::k_catalog_folder_record);

    const std::uint16_t rec1 = raw_record_offset(node, 1);
    EXPECT_EQ(rec1 - data_off, elysium::fs::hfsplus::k_catalog_folder_record_size);

    // Record 1 is the root thread: key (root folder id, empty name).
    const std::uint16_t thread_key_len = elysium::fs::hfsplus::load_be16(node.data() + rec1);
    EXPECT_EQ(thread_key_len, 6u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(node.data() + rec1 + 2),
              elysium::fs::hfsplus::k_cn_root_folder);
    const std::uint16_t thread_data_off = static_cast<std::uint16_t>(rec1 + 2 + thread_key_len);
    EXPECT_EQ(
        static_cast<std::int16_t>(elysium::fs::hfsplus::load_be16(node.data() + thread_data_off)),
        elysium::fs::hfsplus::k_catalog_folder_thread_record);
}

TEST_F(b_tree_test, index_record_data_is_four_byte_child_node)
{
    // Force at least one leaf split so the root becomes an index node, then check
    // that each index record carries exactly a 4-byte child node number.
    char path[32];
    for (int i = 0; i < 60; ++i)
    {
        std::snprintf(path, sizeof(path), "/idx%03d", i);
        ASSERT_EQ(m_vol.mkdir(path), elysium::fs::k_fs_ok) << path;
    }

    elysium::fs::hfsplus::block_io& io = m_vol.get_block_io();
    elysium::fs::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf nodes{};
    elysium::fs::hfsplus::b_tree tree;
    tree.bind(&io, &fork, nodes.data());

    elysium::fs::hfsplus::bt_header hdr{};
    ASSERT_EQ(tree.read_header(hdr), elysium::fs::k_fs_ok);
    ASSERT_GE(hdr.depth, 2u) << "expected a split to promote an index root";

    node_buf root{};
    read_raw_node(hdr.root, root);
    ASSERT_EQ(root[8], elysium::fs::hfsplus::k_node_index);

    const std::uint16_t num_records = elysium::fs::hfsplus::load_be16(root.data() + 10);
    ASSERT_GE(num_records, 2u);
    for (std::uint16_t i = 0; i < num_records; ++i)
    {
        const std::uint16_t off = raw_record_offset(root, i);
        const std::uint16_t key_len = elysium::fs::hfsplus::load_be16(root.data() + off);
        const std::uint16_t data_off = static_cast<std::uint16_t>((off + 2 + key_len + 1) & ~1);
        const std::uint16_t next = raw_record_offset(root, static_cast<std::uint16_t>(i + 1));
        EXPECT_EQ(next - data_off, 4) << "index record " << i;

        const std::uint32_t child = elysium::fs::hfsplus::load_be32(root.data() + data_off);
        EXPECT_GT(child, 0u);
        EXPECT_LT(child, hdr.total_nodes);
    }
}

TEST_F(b_tree_test, allocated_nodes_track_free_node_count)
{
    elysium::fs::hfsplus::block_io& io = m_vol.get_block_io();
    elysium::fs::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf nodes{};
    elysium::fs::hfsplus::b_tree tree;
    tree.bind(&io, &fork, nodes.data());

    elysium::fs::hfsplus::bt_header before{};
    ASSERT_EQ(tree.read_header(before), elysium::fs::k_fs_ok);
    EXPECT_EQ(before.total_nodes, elysium::fs::hfsplus::k_format_catalog_nodes);
    EXPECT_EQ(before.free_nodes, elysium::fs::hfsplus::k_format_catalog_nodes - 2);

    char path[32];
    for (int i = 0; i < 60; ++i)
    {
        std::snprintf(path, sizeof(path), "/free%03d", i);
        ASSERT_EQ(m_vol.mkdir(path), elysium::fs::k_fs_ok) << path;
    }

    elysium::fs::hfsplus::bt_header after{};
    ASSERT_EQ(tree.read_header(after), elysium::fs::k_fs_ok);
    // total_nodes is the fork size and never changes; splits consume free nodes.
    EXPECT_EQ(after.total_nodes, elysium::fs::hfsplus::k_format_catalog_nodes);
    EXPECT_LT(after.free_nodes, before.free_nodes);

    node_buf hdr{};
    read_raw_node(0, hdr);
    const std::uint8_t* map = hdr.data() + elysium::fs::hfsplus::k_bt_map_rec_offset;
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
    char path[elysium::fs::k_max_path_len];
    for (int i = 0; i < 350; ++i)
    {
        // 3 + 3 digits + 1 + 50 pad = 57 chars under the 63-usable limit.
        std::snprintf(path, sizeof(path),
                      "/L%03d_XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX", i);
        ASSERT_LT(std::strlen(path), elysium::fs::k_max_path_len);
        ASSERT_EQ(m_vol.mkdir(path), elysium::fs::k_fs_ok) << path << " i=" << i;
    }

    elysium::fs::hfsplus::block_io& io = m_vol.get_block_io();
    elysium::fs::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf nodes{};
    elysium::fs::hfsplus::b_tree tree;
    tree.bind(&io, &fork, nodes.data());

    elysium::fs::hfsplus::bt_header hdr{};
    ASSERT_EQ(tree.read_header(hdr), elysium::fs::k_fs_ok);
    EXPECT_GE(hdr.depth, 3u) << "index split should grow depth beyond 2; freeNodes="
                             << hdr.free_nodes << " leafRecords=" << hdr.leaf_records
                             << " depth=" << hdr.depth;

    for (int i : {0, 175, 349})
    {
        std::snprintf(path, sizeof(path),
                      "/L%03d_XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX", i);
        elysium::fs::file_stat st{};
        EXPECT_EQ(m_vol.stat(path, st), elysium::fs::k_fs_ok) << path;
        EXPECT_TRUE((st.attributes & elysium::fs::k_attr_directory) != 0);
    }
}

TEST_F(b_tree_test, delete_all_records_in_leaf_collapses_and_reclaims_node)
{
    char path[32];
    for (int i = 0; i < 80; ++i)
    {
        std::snprintf(path, sizeof(path), "/recl%03d", i);
        ASSERT_EQ(m_vol.mkdir(path), elysium::fs::k_fs_ok) << path;
    }

    elysium::fs::hfsplus::block_io& io = m_vol.get_block_io();
    elysium::fs::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf nodes{};
    elysium::fs::hfsplus::b_tree tree;
    tree.bind(&io, &fork, nodes.data());

    elysium::fs::hfsplus::bt_header before{};
    ASSERT_EQ(tree.read_header(before), elysium::fs::k_fs_ok);
    ASSERT_GE(before.depth, 2u);
    const std::uint32_t free_before = before.free_nodes;

    // Remove everything we created; empty leaves should return to the free map.
    for (int i = 0; i < 80; ++i)
    {
        std::snprintf(path, sizeof(path), "/recl%03d", i);
        ASSERT_EQ(m_vol.remove(path), elysium::fs::k_fs_ok) << path;
    }

    elysium::fs::hfsplus::bt_header after{};
    ASSERT_EQ(tree.read_header(after), elysium::fs::k_fs_ok);
    EXPECT_GT(after.free_nodes, free_before);

    node_buf hdr{};
    read_raw_node(0, hdr);
    const std::uint8_t* map = hdr.data() + elysium::fs::hfsplus::k_bt_map_rec_offset;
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

    char path[elysium::fs::k_max_path_len];
    constexpr int k_total = 350;
    for (int i = 0; i < k_total; ++i)
    {
        path_for(path, sizeof(path), i);
        ASSERT_LT(std::strlen(path), elysium::fs::k_max_path_len);
        ASSERT_EQ(m_vol.mkdir(path), elysium::fs::k_fs_ok) << path << " i=" << i;
    }

    elysium::fs::hfsplus::block_io& io = m_vol.get_block_io();
    elysium::fs::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf nodes{};
    elysium::fs::hfsplus::b_tree tree;
    tree.bind(&io, &fork, nodes.data());

    elysium::fs::hfsplus::bt_header after_insert{};
    ASSERT_EQ(tree.read_header(after_insert), elysium::fs::k_fs_ok);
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
        ASSERT_EQ(m_vol.remove(path), elysium::fs::k_fs_ok) << path << " i=" << i;
        still_present[static_cast<std::size_t>(i)] = false;
    }

    elysium::fs::hfsplus::bt_header after_delete{};
    ASSERT_EQ(tree.read_header(after_delete), elysium::fs::k_fs_ok);
    EXPECT_GT(after_delete.free_nodes, after_insert.free_nodes)
        << "partial teardown should reclaim at least some nodes";

    // Create more entries so previously-reclaimed nodes are handed back out.
    constexpr int k_more_start = k_total;
    constexpr int k_more_count = 150;
    for (int i = k_more_start; i < k_more_start + k_more_count; ++i)
    {
        path_for(path, sizeof(path), i);
        ASSERT_EQ(m_vol.mkdir(path), elysium::fs::k_fs_ok) << path << " i=" << i;
    }

    // Every surviving original entry, and every newly-created one, must
    // still resolve correctly; every deleted one must be genuinely gone.
    for (int i = 0; i < k_total; ++i)
    {
        path_for(path, sizeof(path), i);
        elysium::fs::file_stat st{};
        if (still_present[static_cast<std::size_t>(i)])
        {
            EXPECT_EQ(m_vol.stat(path, st), elysium::fs::k_fs_ok) << path << " i=" << i;
            EXPECT_TRUE((st.attributes & elysium::fs::k_attr_directory) != 0);
        }
        else
        {
            EXPECT_EQ(m_vol.stat(path, st), elysium::fs::k_fs_err_not_found) << path << " i=" << i;
        }
    }
    for (int i = k_more_start; i < k_more_start + k_more_count; ++i)
    {
        path_for(path, sizeof(path), i);
        elysium::fs::file_stat st{};
        EXPECT_EQ(m_vol.stat(path, st), elysium::fs::k_fs_ok) << path << " i=" << i;
    }

    // Free-node bitmap must exactly match the header's own accounting
    // (same consistency check as delete_all_records_in_leaf_collapses_and_reclaims_node).
    elysium::fs::hfsplus::bt_header final_{};
    ASSERT_EQ(tree.read_header(final_), elysium::fs::k_fs_ok);
    node_buf hdr_node{};
    read_raw_node(0, hdr_node);
    const std::uint8_t* map = hdr_node.data() + elysium::fs::hfsplus::k_bt_map_rec_offset;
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
    elysium::fs::hfsplus::fork_data* fork = nullptr;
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
    const std::uint64_t capacity_bytes = static_cast<std::uint64_t>(c->fork->total_blocks) *
                                         elysium::fs::hfsplus::k_default_block_size;
    if (need > capacity_bytes)
    {
        return elysium::fs::k_fs_err_no_space;
    }
    c->fork->logical_size = need;
    return elysium::fs::k_fs_ok;
}
} // namespace

TEST(b_tree, allocate_node_extends_within_map_capacity)
{
    // Physical fork holds 16 nodes; header claims only 3 used with no free nodes.
    elysium::test::init_mock_disk(256);
    elysium::fs::hfsplus::block_io io;
    io.bind(&elysium::test::g_mock_block_dev, elysium::fs::hfsplus::k_default_block_size);

    constexpr std::uint16_t k_node_size = elysium::fs::hfsplus::k_catalog_node_size;
    constexpr std::uint32_t k_phys_nodes = 16;
    elysium::fs::hfsplus::fork_data fork{};
    fork.extents[0].start_block = 8;
    fork.extents[0].block_count = k_phys_nodes;
    fork.total_blocks = k_phys_nodes;
    fork.logical_size = static_cast<std::uint64_t>(3) * k_node_size;
    fork.clump_size = k_node_size;

    node_buf nodes{};
    elysium::fs::hfsplus::b_tree tree;
    tree.bind(&io, &fork, nodes.data());

    elysium::fs::hfsplus::bt_header hdr{};
    hdr.depth = 1;
    hdr.root = 1;
    hdr.leaf_records = 0;
    hdr.first_leaf = 1;
    hdr.last_leaf = 1;
    hdr.node_size = k_node_size;
    hdr.max_key_length = elysium::fs::hfsplus::k_catalog_key_max_length;
    hdr.total_nodes = 3;
    hdr.free_nodes = 0;
    hdr.clump_size = k_node_size;
    hdr.btree_type = elysium::fs::hfsplus::k_btree_type_hfs;
    hdr.key_compare_type = 0xCF;
    hdr.attributes = elysium::fs::hfsplus::k_bt_big_keys_mask |
                     elysium::fs::hfsplus::k_bt_variable_index_keys_mask;
    ASSERT_EQ(tree.write_header(hdr), elysium::fs::k_fs_ok);

    // write_header with free_nodes=0 marks nodes 0..2 used in the map.
    ASSERT_EQ(tree.read_header(hdr), elysium::fs::k_fs_ok);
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

    ASSERT_EQ(tree.read_header(hdr), elysium::fs::k_fs_ok);
    EXPECT_EQ(hdr.total_nodes, before_total + ctx.last_add_nodes);
    EXPECT_EQ(hdr.free_nodes, ctx.last_add_nodes - 1);
    EXPECT_EQ(fork.logical_size, static_cast<std::uint64_t>(hdr.total_nodes) * k_node_size);

    // New map bits beyond the old total must be free (clear) except the allocated node.
    node_buf raw{};
    ASSERT_EQ(elysium::fs::hfsplus::extent_map::read_fork(io, fork, 0, raw.data(), k_node_size),
              elysium::fs::k_fs_ok);
    const std::uint8_t* map = raw.data() + elysium::fs::hfsplus::k_bt_map_rec_offset;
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
    const std::uint32_t header_cap = elysium::fs::hfsplus::b_tree::map_record_capacity(k_node_size);
    const std::uint32_t map_node_bits =
        elysium::fs::hfsplus::b_tree::map_node_bit_capacity(k_node_size);
    ASSERT_EQ(header_cap, 2048u);
    ASSERT_GT(map_node_bits, 0u);

    // Allocation blocks are 4096 bytes; each holds 8 nodes of 512.
    const std::uint32_t k_phys_nodes = header_cap + 64;
    const std::uint32_t phys_blocks =
        (k_phys_nodes * k_node_size + elysium::fs::hfsplus::k_default_block_size - 1) /
        elysium::fs::hfsplus::k_default_block_size;
    elysium::test::init_mock_disk(4096);
    elysium::fs::hfsplus::block_io io;
    io.bind(&elysium::test::g_mock_block_dev, elysium::fs::hfsplus::k_default_block_size);

    elysium::fs::hfsplus::fork_data fork{};
    fork.extents[0].start_block = 8;
    fork.extents[0].block_count = phys_blocks;
    fork.total_blocks = phys_blocks;
    fork.logical_size = static_cast<std::uint64_t>(header_cap) * k_node_size;
    fork.clump_size = k_node_size;

    std::array<std::uint8_t, elysium::fs::hfsplus::k_max_node_size> node_buf{};
    elysium::fs::hfsplus::b_tree tree;
    tree.bind(&io, &fork, node_buf.data());

    elysium::fs::hfsplus::bt_header hdr{};
    hdr.depth = 1;
    hdr.root = 1;
    hdr.first_leaf = 1;
    hdr.last_leaf = 1;
    hdr.node_size = k_node_size;
    hdr.max_key_length = elysium::fs::hfsplus::k_catalog_key_max_length;
    hdr.total_nodes = header_cap;
    hdr.free_nodes = 0;
    hdr.clump_size = k_node_size;
    hdr.btree_type = elysium::fs::hfsplus::k_btree_type_hfs;
    hdr.key_compare_type = 0xCF;
    hdr.attributes = elysium::fs::hfsplus::k_bt_big_keys_mask |
                     elysium::fs::hfsplus::k_bt_variable_index_keys_mask;
    ASSERT_EQ(tree.write_header(hdr), elysium::fs::k_fs_ok);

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

    ASSERT_EQ(tree.read_header(hdr), elysium::fs::k_fs_ok);
    EXPECT_GT(hdr.total_nodes, header_cap);
    EXPECT_EQ(hdr.free_nodes, ctx.last_add_nodes - 2u); // map + allocated data used

    // Header f_link points at the map node.
    std::array<std::uint8_t, k_node_size> header_raw{};
    ASSERT_EQ(
        elysium::fs::hfsplus::extent_map::read_fork(io, fork, 0, header_raw.data(), k_node_size),
        elysium::fs::k_fs_ok);
    EXPECT_EQ(header_raw[8], elysium::fs::hfsplus::k_node_header);
    const std::uint32_t map_node_num = elysium::fs::hfsplus::load_be32(header_raw.data());
    EXPECT_EQ(map_node_num, header_cap);

    std::array<std::uint8_t, k_node_size> map_raw{};
    ASSERT_EQ(elysium::fs::hfsplus::extent_map::read_fork(
                  io, fork, static_cast<std::uint64_t>(map_node_num) * k_node_size, map_raw.data(),
                  k_node_size),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(map_raw[8], elysium::fs::hfsplus::k_node_map);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(map_raw.data()), 0u) << "last map node fLink is zero";

    const std::uint32_t n2 = tree.allocate_node();
    ASSERT_NE(n2, 0u);
    EXPECT_EQ(n2, header_cap + 2u);
}

TEST_F(b_tree_test, hostile_num_records_rejected_on_read)
{
    ASSERT_EQ(m_vol.mkdir("/a"), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::block_io& io = m_vol.get_block_io();
    elysium::fs::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf scratch{};
    elysium::fs::hfsplus::b_tree tree;
    tree.bind(&io, &fork, scratch.data());
    elysium::fs::hfsplus::bt_header hdr{};
    ASSERT_EQ(tree.read_header(hdr), elysium::fs::k_fs_ok);

    node_buf node{};
    read_raw_node(hdr.root, node);
    ASSERT_EQ(node[8], elysium::fs::hfsplus::k_node_leaf)
        << "test expects the catalog root to still be a leaf";

    // Corrupt num_records (big-endian u16 at descriptor offset 10) to an
    // absurd value that, pre-fix, drove record_offset()'s offset-table
    // arithmetic out of the node buffer's bounds.
    node[10] = 0xFF;
    node[11] = 0xFF;
    write_raw_node(hdr.root, node);

    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/a", st), elysium::fs::k_fs_err_corrupt);
}

TEST_F(b_tree_test, hostile_key_length_rejected_on_read)
{
    ASSERT_EQ(m_vol.mkdir("/a"), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::block_io& io = m_vol.get_block_io();
    elysium::fs::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf scratch{};
    elysium::fs::hfsplus::b_tree tree;
    tree.bind(&io, &fork, scratch.data());
    elysium::fs::hfsplus::bt_header hdr{};
    ASSERT_EQ(tree.read_header(hdr), elysium::fs::k_fs_ok);

    node_buf node{};
    read_raw_node(hdr.root, node);
    ASSERT_EQ(node[8], elysium::fs::hfsplus::k_node_leaf)
        << "test expects the catalog root to still be a leaf";
    const std::uint16_t rec_off = raw_record_offset(node, 0);
    ASSERT_LT(static_cast<std::uint32_t>(rec_off) + 1u, node.size());

    // Corrupt record 0's self-reported key length (big-endian u16 stored at
    // its own offset) to a value that, pre-fix, made record_key() hand callers
    // a key far longer than the space actually remaining in the node.
    node[rec_off] = 0xFF;
    node[rec_off + 1] = 0xFE;
    write_raw_node(hdr.root, node);

    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/a", st), elysium::fs::k_fs_err_corrupt);
}

TEST_F(b_tree_test, hostile_zero_length_record_data_rejected_on_read)
{
    // P2-3: Catalog::lookup_utf16 read the 2-byte record type via load_be16(data)
    // before verifying the matched record's data_len was at least 2 bytes. A
    // corrupted node whose last record's data length collapses to 0 or 1 (by
    // corrupting the offset-table's free-space-boundary entry) must be
    // rejected rather than reading past the record's own declared extent.
    ASSERT_EQ(m_vol.mkdir("/a"), elysium::fs::k_fs_ok);

    // "a"'s own CNID is higher than every other CNID present (root's fixed
    // reserved CNIDs), and its thread record's key (a_cnid, "") is the only
    // member of the highest-parent_id group in the leaf -- catalog keys sort
    // by parent_id first, so this is unambiguously the last record in the
    // node regardless of exactly which other entries format() created.
    elysium::fs::hfsplus::catalog_lookup_result a_lr{};
    ASSERT_EQ(m_vol.get_catalog().lookup(elysium::fs::hfsplus::k_cn_root_folder, "a", a_lr),
              elysium::fs::k_fs_ok);
    const std::uint32_t a_cnid = a_lr.cnid;

    elysium::fs::hfsplus::block_io& io = m_vol.get_block_io();
    elysium::fs::hfsplus::fork_data& fork = m_vol.get_volume_header().catalog_file;
    node_buf scratch{};
    elysium::fs::hfsplus::b_tree tree;
    tree.bind(&io, &fork, scratch.data());
    elysium::fs::hfsplus::bt_header hdr{};
    ASSERT_EQ(tree.read_header(hdr), elysium::fs::k_fs_ok);

    node_buf node{};
    read_raw_node(hdr.root, node);
    ASSERT_EQ(node[8], elysium::fs::hfsplus::k_node_leaf)
        << "test expects the catalog root to still be a leaf";

    const std::uint16_t num_records = elysium::fs::hfsplus::load_be16(node.data() + 10);
    ASSERT_GT(num_records, 0);
    const std::uint16_t last_idx = static_cast<std::uint16_t>(num_records - 1);
    const std::uint16_t last_rec_off = raw_record_offset(node, last_idx);
    const std::uint16_t last_key_len = elysium::fs::hfsplus::load_be16(node.data() + last_rec_off);
    ASSERT_EQ(elysium::fs::hfsplus::load_be32(node.data() + last_rec_off + 2), a_cnid)
        << "test expects folder \"a\"'s thread record to be the last record in the leaf";
    const std::uint16_t last_data_off =
        static_cast<std::uint16_t>((last_rec_off + 2u + last_key_len + 1u) & ~1u);

    // Shrink only the last record's data length to 1 byte by moving the
    // free-space-boundary offset-table entry (index num_records) -- this
    // touches no other record's key or data.
    elysium::fs::hfsplus::store_be16(node.data() + elysium::fs::hfsplus::k_catalog_node_size -
                                         2 * (static_cast<std::uint32_t>(num_records) + 1),
                                     static_cast<std::uint16_t>(last_data_off + 1));
    write_raw_node(hdr.root, node);

    elysium::fs::hfsplus::catalog_thread_record thread{};
    EXPECT_EQ(m_vol.get_catalog().lookup_thread(a_cnid, thread), elysium::fs::k_fs_err_corrupt);
}

namespace
{
int compare_u32_be_keys(const std::uint8_t* a, std::uint16_t, const std::uint8_t* b, std::uint16_t,
                        void*)
{
    const std::uint32_t av = elysium::fs::hfsplus::load_be32(a);
    const std::uint32_t bv = elysium::fs::hfsplus::load_be32(b);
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
    elysium::test::init_mock_disk(65536);
    elysium::fs::hfsplus::block_io io;
    io.bind(&elysium::test::g_mock_block_dev, elysium::fs::hfsplus::k_default_block_size);

    const std::uint32_t phys_blocks =
        (k_phys_nodes * k_node_size + elysium::fs::hfsplus::k_default_block_size - 1) /
        elysium::fs::hfsplus::k_default_block_size;
    elysium::fs::hfsplus::fork_data fork{};
    fork.extents[0].start_block = 8;
    fork.extents[0].block_count = phys_blocks;
    fork.total_blocks = phys_blocks;
    fork.clump_size = 32u * k_node_size; // extend in batches, not 1 node at a time
    // Bootstrap with the header's full inline map capacity already
    // pre-provisioned as free (matching map_record_capacity(k_node_size)) so
    // ordinary inserts can split freely without ever needing node-map growth
    // -- that mechanism is orthogonal to what this test exercises.
    const std::uint32_t k_initial_nodes =
        elysium::fs::hfsplus::b_tree::map_record_capacity(k_node_size);
    fork.logical_size = static_cast<std::uint64_t>(k_initial_nodes) * k_node_size;

    std::array<std::uint8_t, elysium::fs::hfsplus::k_max_node_size> node_buf{};
    elysium::fs::hfsplus::b_tree tree;
    tree.bind(&io, &fork, node_buf.data());

    elysium::fs::hfsplus::bt_header hdr{};
    hdr.depth = 1;
    hdr.root = 1;
    hdr.first_leaf = 1;
    hdr.last_leaf = 1;
    hdr.node_size = k_node_size;
    hdr.max_key_length = 16;
    hdr.total_nodes = k_initial_nodes;
    hdr.free_nodes = k_initial_nodes - 2u; // node 0 = header, node 1 = first leaf
    hdr.clump_size = 32u * k_node_size;
    hdr.btree_type = elysium::fs::hfsplus::k_btree_type_hfs;
    hdr.key_compare_type = 0xCF;
    hdr.attributes = elysium::fs::hfsplus::k_bt_big_keys_mask |
                     elysium::fs::hfsplus::k_bt_variable_index_keys_mask;
    ASSERT_EQ(tree.write_header(hdr), elysium::fs::k_fs_ok);

    // write_header only initializes node 0 (the header); seed node 1 as the
    // tree's first, empty leaf.
    std::array<std::uint8_t, k_node_size> empty_leaf{};
    elysium::fs::hfsplus::store_be32(empty_leaf.data() + 0, 0); // f_link
    elysium::fs::hfsplus::store_be32(empty_leaf.data() + 4, 0); // b_link
    empty_leaf[8] = elysium::fs::hfsplus::k_node_leaf;
    empty_leaf[9] = 0;
    elysium::fs::hfsplus::store_be16(empty_leaf.data() + 10, 0); // num_records
    elysium::fs::hfsplus::store_be16(empty_leaf.data() + k_node_size - 2,
                                     elysium::fs::hfsplus::k_bt_node_desc_size);
    ASSERT_EQ(elysium::fs::hfsplus::extent_map::write_fork(io, fork, k_node_size, empty_leaf.data(),
                                                           k_node_size),
              elysium::fs::k_fs_ok);

    extend_test_ctx extend_ctx{};
    extend_ctx.fork = &fork;
    extend_ctx.node_size = k_node_size;
    tree.set_extend_handler(extend_test_handler, &extend_ctx);

    constexpr std::uint32_t k_total = 2000;
    for (std::uint32_t i = 0; i < k_total; ++i)
    {
        std::array<std::uint8_t, 4> key{};
        elysium::fs::hfsplus::store_be32(key.data(), i);
        ASSERT_EQ(tree.insert(key.data(), 4, key.data(), 4, compare_u32_be_keys, nullptr),
                  elysium::fs::k_fs_ok)
            << "i=" << i;
    }

    elysium::fs::hfsplus::bt_header after_insert{};
    ASSERT_EQ(tree.read_header(after_insert), elysium::fs::k_fs_ok);
    ASSERT_GE(after_insert.depth, 3u)
        << "test needs a multi-level index to exercise a non-root collapse";

    // Delete a large contiguous prefix of the keyspace -- enough to fully
    // drain whole intermediate index nodes, not just leaves -- leaving a
    // tail of surviving keys.
    constexpr std::uint32_t k_delete_up_to = 1800;
    for (std::uint32_t i = 0; i < k_delete_up_to; ++i)
    {
        std::array<std::uint8_t, 4> key{};
        elysium::fs::hfsplus::store_be32(key.data(), i);
        ASSERT_EQ(tree.remove(key.data(), 4, compare_u32_be_keys, nullptr), elysium::fs::k_fs_ok)
            << "i=" << i;
    }

    // The surviving tail must still resolve.
    for (std::uint32_t i = k_delete_up_to; i < k_total; ++i)
    {
        std::array<std::uint8_t, 4> key{};
        elysium::fs::hfsplus::store_be32(key.data(), i);
        std::uint32_t node_num = 0;
        std::uint16_t rec_idx = 0;
        bool found = false;
        ASSERT_EQ(
            tree.search(key.data(), 4, compare_u32_be_keys, nullptr, node_num, rec_idx, found),
            elysium::fs::k_fs_ok)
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
        elysium::fs::hfsplus::store_be32(key.data(), i);
        std::uint32_t node_num = 0;
        std::uint16_t rec_idx = 0;
        bool found = false;
        EXPECT_EQ(
            tree.search(key.data(), 4, compare_u32_be_keys, nullptr, node_num, rec_idx, found),
            elysium::fs::k_fs_ok)
            << "i=" << i;
        EXPECT_FALSE(found) << "i=" << i;
    }

    // The tree must still accept new inserts after the collapse.
    std::array<std::uint8_t, 4> fresh_key{};
    elysium::fs::hfsplus::store_be32(fresh_key.data(), k_total + 1u);
    ASSERT_EQ(tree.insert(fresh_key.data(), 4, fresh_key.data(), 4, compare_u32_be_keys, nullptr),
              elysium::fs::k_fs_ok);
    std::uint32_t node_num = 0;
    std::uint16_t rec_idx = 0;
    bool found = false;
    ASSERT_EQ(
        tree.search(fresh_key.data(), 4, compare_u32_be_keys, nullptr, node_num, rec_idx, found),
        elysium::fs::k_fs_ok);
    EXPECT_TRUE(found);
}
