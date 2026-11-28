// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// HFS+ B-tree over a ForkData (TN1150 layout, 4096-byte nodes).
// Static node buffer supplied by caller; no heap.

#include "fs/hfsplus/block_io.hpp"
#include "fs/hfsplus/journal.hpp"
#include "fs/hfsplus/on_disk.hpp"
#include "fs/types.hpp"

#include <cstdint>

namespace fs
{
namespace hfsplus
{
static constexpr std::uint32_t k_bt_node_desc_size = 14;
static constexpr std::uint32_t k_bt_header_rec_size = 106;
static constexpr std::uint32_t k_bt_user_data_rec_size = 128;
static constexpr std::uint32_t k_bt_header_data_offset = k_bt_node_desc_size + k_bt_header_rec_size;
static constexpr std::uint32_t k_bt_map_rec_offset = k_bt_header_data_offset + k_bt_user_data_rec_size;
// TN1150 header node always holds header record, user data record, map record.
static constexpr std::uint16_t k_bt_header_node_records = 3;

struct bt_header
{
    std::uint16_t depth = 0;
    std::uint32_t root = 0;
    std::uint32_t leaf_records = 0;
    std::uint32_t first_leaf = 0;
    std::uint32_t last_leaf = 0;
    std::uint16_t node_size = k_catalog_node_size;
    std::uint16_t max_key_length = k_catalog_key_max_length;
    std::uint32_t total_nodes = 0;
    std::uint32_t free_nodes = 0;
    std::uint32_t clump_size = k_catalog_node_size;
    std::uint8_t btree_type = k_btree_type_hfs;
    std::uint8_t key_compare_type = 0xCF;
    std::uint32_t attributes = k_bt_big_keys_mask | k_bt_variable_index_keys_mask;
};

class b_tree
{
public:
    using key_compare = int (*)(const std::uint8_t* a, std::uint16_t a_len, const std::uint8_t* b,
                               std::uint16_t b_len, void* ctx);
    // Grow the backing fork by addNodes when the free map is exhausted.
    // Returns kFsOk on success; allocateNode then updates header counts.
    using extend_fn = std::int32_t (*)(void* ctx, std::uint32_t add_nodes);

    void bind(block_io* io, fork_data* fork, std::uint8_t* node_buf);

    void set_journal(journal* journal)
    {
        m_journal = journal;
    }

    void set_extend_handler(extend_fn fn, void* ctx)
    {
        m_extend_fn = fn;
        m_extend_ctx = ctx;
    }

    [[nodiscard]] std::int32_t read_header(bt_header& out);
    [[nodiscard]] std::int32_t write_header(const bt_header& hdr);

    [[nodiscard]] std::int32_t search(const std::uint8_t* key, std::uint16_t key_len, key_compare cmp,
                                      void* ctx, std::uint32_t& node_num, std::uint16_t& record_index,
                                      bool& found);

    [[nodiscard]] std::int32_t read_node(std::uint32_t node_num);
    [[nodiscard]] std::int32_t write_node(std::uint32_t node_num);

    const std::uint8_t* record_key(std::uint16_t index, std::uint16_t& key_len) const;
    const std::uint8_t* record_data(std::uint16_t index, std::uint16_t& data_len) const;

    // numRecords of the node currently in the bind buffer (after readNode).
    std::uint16_t current_node_record_count() const;

    // bLink of the node currently in the bind buffer (after readNode); 0 if none.
    std::uint32_t current_node_b_link() const;

    [[nodiscard]] std::int32_t insert(const std::uint8_t* key, std::uint16_t key_len,
                                      const std::uint8_t* data, std::uint16_t data_len,
                                      key_compare cmp, void* ctx);

    [[nodiscard]] std::int32_t remove(const std::uint8_t* key, std::uint16_t key_len, key_compare cmp,
                                      void* ctx);

    [[nodiscard]] std::int32_t replace_record_data(const std::uint8_t* key, std::uint16_t key_len,
                                                 const std::uint8_t* data, std::uint16_t data_len,
                                                 key_compare cmp, void* ctx);

    // Advance (nodeNum, recordIndex) to the next record in the leaf chain.
    // Returns kFsErrNotFound past the last leaf record.
    [[nodiscard]] std::int32_t next_record(std::uint32_t& node_num, std::uint16_t& record_index);

    std::uint32_t allocate_node();

    // Bytes a record occupies on disk: [keyLen u16][key][pad to even][data][pad].
    // TN1150 stores no data length; the data length is derived from the offset
    // of the following record.
    static std::uint16_t record_bytes(std::uint16_t key_len, std::uint16_t data_len);

    // Number of nodes the header node's map record can describe.
    static std::uint32_t map_record_capacity(std::uint16_t node_size);

    // Bits in one TN1150 map node (nodeSize - 20 bytes).
    static std::uint32_t map_node_bit_capacity(std::uint16_t node_size);

private:
    struct node_desc
    {
        std::uint32_t f_link = 0;
        std::uint32_t b_link = 0;
        std::uint8_t kind = 0;
        std::uint8_t height = 0;
        std::uint16_t num_records = 0;
    };

    std::uint32_t allocate_node_from_map();

    // Grows the fork (via the extend handler) until at least `need`
    // nodes are free, or returns kFsErrDiskFull if that isn't
    // possible. Split paths must call this BEFORE committing to a
    // split they cannot safely unwind partway through -- checking
    // freeNodes and failing immediately, without ever attempting to
    // grow first, silently caps the tree at whatever node budget it
    // happened to start with.
    [[nodiscard]] std::int32_t ensure_free_nodes(std::uint32_t need);

    [[nodiscard]] std::int32_t read_node_internal(std::uint32_t node_num, std::uint8_t* buf);
    [[nodiscard]] std::int32_t write_node_internal(std::uint32_t node_num, const std::uint8_t* buf);

    // Header map + fLink overflow map chain (TN1150). Clobbers m_nodeBuf.
    std::uint32_t map_coverage();
    [[nodiscard]] std::int32_t init_map_node(std::uint32_t node_num, std::uint32_t f_link);
    [[nodiscard]] std::int32_t set_node_map_bit(std::uint32_t node_num, bool used);
    [[nodiscard]] bool get_node_map_bit(std::uint32_t node_num, bool& used_out);

    void parse_desc(const std::uint8_t* buf, node_desc& d) const;
    void write_desc(std::uint8_t* buf, const node_desc& d) const;

    // Validates a leaf/index node's record-offset table (and each record's
    // self-reported key length) against the node buffer before any other
    // code indexes into it. On-disk nodes are untrusted: SD card corruption
    // or a crafted/foreign volume can set numRecords, an offset-table entry,
    // or a key length to anything.
    [[nodiscard]] bool validate_node_records(const std::uint8_t* buf, const node_desc& d) const;

    std::uint16_t record_offset(const std::uint8_t* buf, std::uint16_t index) const;
    void set_record_offset(std::uint8_t* buf, std::uint16_t index, std::uint16_t off) const;
    std::uint16_t record_data_offset(const std::uint8_t* buf, std::uint16_t index) const;

    [[nodiscard]] std::int32_t search_node(const std::uint8_t* key, std::uint16_t key_len,
                                          key_compare cmp, void* ctx, std::uint16_t& record_index,
                                          bool& found) const;

    [[nodiscard]] std::int32_t insert_into_leaf(std::uint32_t node_num, const std::uint8_t* key,
                                              std::uint16_t key_len, const std::uint8_t* data,
                                              std::uint16_t data_len, key_compare cmp, void* ctx);

    [[nodiscard]] std::int32_t split_leaf(std::uint32_t leaf_num, const std::uint8_t* key,
                                         std::uint16_t key_len, const std::uint8_t* data,
                                         std::uint16_t data_len, key_compare cmp, void* ctx,
                                         std::uint8_t* promote_key, std::uint16_t& promote_key_len,
                                         std::uint32_t& new_right_node);

    [[nodiscard]] std::int32_t insert_into_index(std::uint32_t node_num, const std::uint8_t* key,
                                               std::uint16_t key_len, std::uint32_t child_node,
                                               key_compare cmp, void* ctx);

    [[nodiscard]] std::int32_t split_index(std::uint32_t index_num, const std::uint8_t* key,
                                          std::uint16_t key_len, std::uint32_t child_node,
                                          key_compare cmp, void* ctx, std::uint8_t* promote_key,
                                          std::uint16_t& promote_key_len,
                                          std::uint32_t& new_right_node);

    [[nodiscard]] std::int32_t find_parent(std::uint32_t child, std::uint32_t& parent_out,
                                          std::uint16_t& child_rec_index);

    [[nodiscard]] std::int32_t free_node(std::uint32_t node_num);
    [[nodiscard]] std::int32_t unlink_and_free_leaf(std::uint32_t leaf_num);
    [[nodiscard]] std::int32_t remove_child_from_index(std::uint32_t parent,
                                                    std::uint16_t child_rec_index);

    [[nodiscard]] std::int32_t insert_record(std::uint8_t* buf, std::uint16_t index,
                                            const std::uint8_t* key, std::uint16_t key_len,
                                            const std::uint8_t* data, std::uint16_t data_len);

    [[nodiscard]] std::int32_t delete_record(std::uint8_t* buf, std::uint16_t index);

    std::uint16_t free_space(const std::uint8_t* buf) const;

    block_io* m_io = nullptr;
    fork_data* m_fork = nullptr;
    std::uint8_t* m_node_buf = nullptr;
    journal* m_journal = nullptr;
    extend_fn m_extend_fn = nullptr;
    void* m_extend_ctx = nullptr;
    bt_header m_header{};

    // Filled by search(): path from root to the landed leaf (inclusive).
    static constexpr std::uint8_t k_max_search_depth = 16;
    std::uint32_t m_path_node[k_max_search_depth]{};
    std::uint16_t m_path_child_idx[k_max_search_depth]{};
    std::uint8_t m_path_len = 0;
};

} // namespace hfsplus
} // namespace fs
