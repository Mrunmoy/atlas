// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file b_tree.hpp
/// @brief HFS+ B-tree nodes, search, and insert.

// HFS+ B-tree over a fork_data (TN1150 layout, 4096-byte nodes).
// Static node buffer supplied by caller; no heap.

#include "atlas/hfsplus/block_io.hpp"
#include "atlas/hfsplus/compat_types.hpp"
#include "atlas/hfsplus/journal.hpp"
#include "atlas/hfsplus/on_disk.hpp"

#include <cstdint>

namespace atlas::hfsplus
{
/// @brief Bt node desc size.
static constexpr std::uint32_t k_bt_node_desc_size = 14;
/// @brief Bt header rec size.
static constexpr std::uint32_t k_bt_header_rec_size = 106;
/// @brief Bt user data rec size.
static constexpr std::uint32_t k_bt_user_data_rec_size = 128;
/// @brief Bt header data offset.
static constexpr std::uint32_t k_bt_header_data_offset = k_bt_node_desc_size + k_bt_header_rec_size;
/// @brief Bt map rec offset.
static constexpr std::uint32_t k_bt_map_rec_offset =
    k_bt_header_data_offset + k_bt_user_data_rec_size;
/// @brief TN1150 header node always holds header record, user data record, map record.
static constexpr std::uint16_t k_bt_header_node_records = 3;

/// @brief HFS+ B-tree header record.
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

/// @brief B-tree of keyed records over a fork.
class b_tree
{
public:
    /// @brief Compares two B-tree keys.
    /// @return Negative when the first key is less, zero when equal.
    using key_compare = int (*)(const std::uint8_t* a, std::uint16_t a_len, const std::uint8_t* b,
                                std::uint16_t b_len, void* ctx);
    /// @brief Grow the backing fork by add_nodes when the free map is exhausted. Returns k_fs_ok on
    /// success; allocate_node then updates header counts.
    using extend_fn = std::int32_t (*)(void* ctx, std::uint32_t add_nodes);

    /// @brief Attach the B-tree to a fork.
    /// @param io Block device.
    /// @param fork Fork data.
    /// @param node_buf Node buffer.
    // ── lifetime ─────────────────────────────────────────────
    void bind(block_io* io, fork_data* fork, std::uint8_t* node_buf);

    /// @brief Use this journal to log metadata changes.
    /// @param journal Journal to log the change in.
    void set_journal(journal* journal)
    {
        m_journal = journal;
    }

    /// @brief Install the function that grows the B-tree fork.
    /// @param fn Callback.
    /// @param ctx Caller context.
    void set_extend_handler(extend_fn fn, void* ctx)
    {
        m_extend_fn = fn;
        m_extend_ctx = ctx;
    }

    /// @brief Read the B-tree header node.
    /// @param out Result written on success.
    /// @return k_ok on success, or a negative error code.
    // ── header ───────────────────────────────────────────────
    [[nodiscard]] std::int32_t read_header(bt_header& out);
    /// @brief Write the B-tree header node.
    /// @param hdr B-tree header.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write_header(const bt_header& hdr);

    /// @brief Search.
    /// @param key B-tree key.
    /// @param key_len Key length in bytes.
    /// @param cmp Key comparison function.
    /// @param ctx Caller context.
    /// @param node_num B-tree node number.
    /// @param record_index Index of the record in the node.
    /// @param found True when the record exists.
    /// @return k_ok on success, or a negative error code.
    // ── search ───────────────────────────────────────────────
    [[nodiscard]] std::int32_t search(const std::uint8_t* key, std::uint16_t key_len,
                                      key_compare cmp, void* ctx, std::uint32_t& node_num,
                                      std::uint16_t& record_index, bool& found);

    /// @brief Read one B-tree node.
    /// @param node_num B-tree node number.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t read_node(std::uint32_t node_num);
    /// @brief Write one B-tree node.
    /// @param node_num B-tree node number.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write_node(std::uint32_t node_num);

    /// @brief Return the key of one record.
    /// @param index Record index.
    /// @param key_len Key length in bytes.
    /// @return The key bytes, or nullptr when the index is out of range.
    const std::uint8_t* record_key(std::uint16_t index, std::uint16_t& key_len) const;
    /// @brief Return the data of one record.
    /// @param index Record index.
    /// @param data_len Number of bytes.
    /// @return The record bytes, or nullptr when the index is out of range.
    const std::uint8_t* record_data(std::uint16_t index, std::uint16_t& data_len) const;

    /// @brief num_records of the node currently in the bind buffer (after read_node).
    /// @return How many records are in the current node.
    [[nodiscard]] std::uint16_t current_node_record_count() const;

    /// @brief b_link of the node currently in the bind buffer (after read_node); 0 if none.
    /// @return The node number of the right sibling.
    [[nodiscard]] std::uint32_t current_node_b_link() const;

    /// @brief Insert a key and its record.
    /// @param key B-tree key.
    /// @param key_len Key length in bytes.
    /// @param data Byte buffer.
    /// @param data_len Number of bytes.
    /// @param cmp Key comparison function.
    /// @param ctx Caller context.
    /// @return k_ok on success, or a negative error code.
    // ── records ──────────────────────────────────────────────
    [[nodiscard]] std::int32_t insert(const std::uint8_t* key, std::uint16_t key_len,
                                      const std::uint8_t* data, std::uint16_t data_len,
                                      key_compare cmp, void* ctx);

    /// @brief Remove the record for this key.
    /// @param key B-tree key.
    /// @param key_len Key length in bytes.
    /// @param cmp Key comparison function.
    /// @param ctx Caller context.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t remove(const std::uint8_t* key, std::uint16_t key_len,
                                      key_compare cmp, void* ctx);

    /// @brief Replace the data of the record for this key.
    /// @param key B-tree key.
    /// @param key_len Key length in bytes.
    /// @param data Byte buffer.
    /// @param data_len Number of bytes.
    /// @param cmp Key comparison function.
    /// @param ctx Caller context.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t replace_record_data(const std::uint8_t* key, std::uint16_t key_len,
                                                   const std::uint8_t* data, std::uint16_t data_len,
                                                   key_compare cmp, void* ctx);

    /// @brief Advance (node_num, record_index) to the next record in the leaf chain. Returns
    /// k_fs_err_not_found past the last leaf record.
    /// @param node_num B-tree node number.
    /// @param record_index Index of the record in the node.
    /// @return k_fs_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t next_record(std::uint32_t& node_num, std::uint16_t& record_index);

    /// @brief Allocate a free B-tree node.
    /// @return The allocated node number.
    // ── nodes ────────────────────────────────────────────────
    [[nodiscard]] std::uint32_t allocate_node();

    /// @brief Bytes a record occupies on disk: [key_len u16][key][pad to even][data][pad]. TN1150
    /// stores no data length; the data length is derived from the offset of the following record.
    /// @param key_len Key length in bytes.
    /// @param data_len Number of bytes.
    /// @return The size of the record in bytes.
    [[nodiscard]] static std::uint16_t record_bytes(std::uint16_t key_len, std::uint16_t data_len);

    /// @brief Number of nodes the header node's map record can describe.
    /// @param node_size Node size in bytes.
    /// @return How many map records fit in a node.
    [[nodiscard]] static std::uint32_t map_record_capacity(std::uint16_t node_size);

    /// @brief Bits in one TN1150 map node (node_size - 20 bytes).
    /// @param node_size Node size in bytes.
    /// @return How many node bits one map record covers.
    [[nodiscard]] static std::uint32_t map_node_bit_capacity(std::uint16_t node_size);

private:
    /// @brief HFS+ B-tree node descriptor.
    struct node_desc
    {
        std::uint32_t f_link = 0;
        std::uint32_t b_link = 0;
        std::uint8_t kind = 0;
        std::uint8_t height = 0;
        std::uint16_t num_records = 0;
    };

    /// @brief Map allocate node from.
    /// @return The node number taken from the free map.
    [[nodiscard]] std::uint32_t allocate_node_from_map();

    /// @brief Grows the fork (via the extend handler) until at least `need` nodes are free, or
    /// returns k_fs_err_disk_full if that is not possible. Split paths must
    /// call this before committing to a split they cannot unwind. Checking
    /// free_nodes and failing immediately, without growing first, caps the tree at whatever node
    /// budget it happened to start with.
    /// @param need Number of free nodes required.
    /// @return k_fs_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t ensure_free_nodes(std::uint32_t need);

    /// @brief Read a node without taking the journal path.
    /// @param node_num B-tree node number.
    /// @param buf Byte buffer.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t read_node_internal(std::uint32_t node_num, std::uint8_t* buf);
    /// @brief Write a node without taking the journal path.
    /// @param node_num B-tree node number.
    /// @param buf Byte buffer.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write_node_internal(std::uint32_t node_num, const std::uint8_t* buf);

    /// @brief Header map + f_link overflow map chain (TN1150). Clobbers m_nodeBuf.
    /// @return How many nodes the map records cover.
    [[nodiscard]] std::uint32_t map_coverage();
    /// @brief Initialize map node.
    /// @param node_num B-tree node number.
    /// @param f_link Forward link node number.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t init_map_node(std::uint32_t node_num, std::uint32_t f_link);
    /// @brief Mark a node free or allocated in the map.
    /// @param node_num B-tree node number.
    /// @param used True when the block or node is allocated.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t set_node_map_bit(std::uint32_t node_num, bool used);
    /// @brief Return node map bit.
    /// @param node_num B-tree node number.
    /// @param used_out Allocation state written on success.
    /// @return True when the node is allocated.
    [[nodiscard]] bool get_node_map_bit(std::uint32_t node_num, bool& used_out);

    /// @brief Decode a node descriptor.
    /// @param buf Byte buffer.
    /// @param d Node descriptor.
    void parse_desc(const std::uint8_t* buf, node_desc& d) const;
    /// @brief Encode a node descriptor.
    /// @param buf Byte buffer.
    /// @param d Node descriptor.
    void write_desc(std::uint8_t* buf, const node_desc& d) const;

    /// @brief Validates a leaf/index node's record-offset table (and each record's self-reported
    /// key length) against the node buffer before any other code indexes into it. On-disk nodes are
    /// untrusted: SD card corruption or a crafted/foreign volume can set num_records, an
    /// offset-table entry, or a key length to anything.
    /// @param buf Byte buffer.
    /// @param d Node descriptor.
    /// @return True when the value is valid.
    [[nodiscard]] bool validate_node_records(const std::uint8_t* buf, const node_desc& d) const;

    /// @brief Return the offset of one record in the node.
    /// @param buf Byte buffer.
    /// @param index Record index.
    /// @return The byte offset of the record in the node.
    [[nodiscard]] std::uint16_t record_offset(const std::uint8_t* buf, std::uint16_t index) const;
    /// @brief Store the offset of one record.
    /// @param buf Byte buffer.
    /// @param index Record index.
    /// @param off Offset in bytes.
    void set_record_offset(std::uint8_t* buf, std::uint16_t index, std::uint16_t off) const;
    /// @brief Return the offset of a record's data.
    /// @param buf Byte buffer.
    /// @param index Record index.
    /// @return The byte offset of the record data.
    [[nodiscard]] std::uint16_t record_data_offset(const std::uint8_t* buf,
                                                   std::uint16_t index) const;

    /// @brief Find the record slot for a key in one node.
    /// @param key B-tree key.
    /// @param key_len Key length in bytes.
    /// @param cmp Key comparison function.
    /// @param ctx Caller context.
    /// @param record_index Index of the record in the node.
    /// @param found True when the record exists.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t search_node(const std::uint8_t* key, std::uint16_t key_len,
                                           key_compare cmp, void* ctx, std::uint16_t& record_index,
                                           bool& found) const;

    /// @brief Insert a record into a leaf, splitting if needed.
    /// @param node_num B-tree node number.
    /// @param key B-tree key.
    /// @param key_len Key length in bytes.
    /// @param data Byte buffer.
    /// @param data_len Number of bytes.
    /// @param cmp Key comparison function.
    /// @param ctx Caller context.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t insert_into_leaf(std::uint32_t node_num, const std::uint8_t* key,
                                                std::uint16_t key_len, const std::uint8_t* data,
                                                std::uint16_t data_len, key_compare cmp, void* ctx);

    /// @brief Split leaf.
    /// @param leaf_num Leaf node number.
    /// @param key B-tree key.
    /// @param key_len Key length in bytes.
    /// @param data Byte buffer.
    /// @param data_len Number of bytes.
    /// @param cmp Key comparison function.
    /// @param ctx Caller context.
    /// @param promote_key Key promoted to the parent.
    /// @param promote_key_len Promoted key length.
    /// @param new_right_node New right sibling node.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t split_leaf(std::uint32_t leaf_num, const std::uint8_t* key,
                                          std::uint16_t key_len, const std::uint8_t* data,
                                          std::uint16_t data_len, key_compare cmp, void* ctx,
                                          std::uint8_t* promote_key, std::uint16_t& promote_key_len,
                                          std::uint32_t& new_right_node);

    /// @brief Insert a child pointer into an index node.
    /// @param node_num B-tree node number.
    /// @param key B-tree key.
    /// @param key_len Key length in bytes.
    /// @param child_node Child node number.
    /// @param cmp Key comparison function.
    /// @param ctx Caller context.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t insert_into_index(std::uint32_t node_num, const std::uint8_t* key,
                                                 std::uint16_t key_len, std::uint32_t child_node,
                                                 key_compare cmp, void* ctx);

    /// @brief Split index.
    /// @param index_num Index node number.
    /// @param key B-tree key.
    /// @param key_len Key length in bytes.
    /// @param child_node Child node number.
    /// @param cmp Key comparison function.
    /// @param ctx Caller context.
    /// @param promote_key Key promoted to the parent.
    /// @param promote_key_len Promoted key length.
    /// @param new_right_node New right sibling node.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t split_index(std::uint32_t index_num, const std::uint8_t* key,
                                           std::uint16_t key_len, std::uint32_t child_node,
                                           key_compare cmp, void* ctx, std::uint8_t* promote_key,
                                           std::uint16_t& promote_key_len,
                                           std::uint32_t& new_right_node);

    /// @brief Find the index node that points at this child.
    /// @param child Child node number.
    /// @param parent_out Parent node written on success.
    /// @param child_rec_index Index of the child record.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t find_parent(std::uint32_t child, std::uint32_t& parent_out,
                                           std::uint16_t& child_rec_index);

    /// @brief Return a node to the free map.
    /// @param node_num B-tree node number.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t free_node(std::uint32_t node_num);
    /// @brief Unlink an empty leaf and free it.
    /// @param leaf_num Leaf node number.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t unlink_and_free_leaf(std::uint32_t leaf_num);
    /// @brief Remove one child pointer from an index node.
    /// @param parent Parent directory.
    /// @param child_rec_index Index of the child record.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t remove_child_from_index(std::uint32_t parent,
                                                       std::uint16_t child_rec_index);

    /// @brief Update the parent index key for a child whose first key changed (e.g., record 0
    /// deleted).
    [[nodiscard]] std::int32_t update_parent_key(std::uint32_t child, const std::uint8_t* new_key,
                                                 std::uint16_t new_key_len, key_compare cmp,
                                                 void* ctx);

    static constexpr std::uint16_t k_max_records_per_node = 255;

    /// @brief Insert a record at an index in the node.
    /// @param buf Byte buffer.
    /// @param index Record index.
    /// @param key B-tree key.
    /// @param key_len Key length in bytes.
    /// @param data Byte buffer.
    /// @param data_len Number of bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t insert_record(std::uint8_t* buf, std::uint16_t index,
                                             const std::uint8_t* key, std::uint16_t key_len,
                                             const std::uint8_t* data, std::uint16_t data_len);

    /// @brief Delete the record at an index in the node.
    /// @param buf Byte buffer.
    /// @param index Record index.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t delete_record(std::uint8_t* buf, std::uint16_t index);

    /// @brief Return the free bytes in the node.
    /// @param buf Byte buffer.
    /// @return The free bytes in the node.
    [[nodiscard]] std::uint16_t free_space(const std::uint8_t* buf) const;

    block_io* m_io = nullptr;
    fork_data* m_fork = nullptr;
    std::uint8_t* m_node_buf = nullptr;
    journal* m_journal = nullptr;
    extend_fn m_extend_fn = nullptr;
    void* m_extend_ctx = nullptr;
    bt_header m_header{};

    /// @brief Filled by search(): path from root to the landed leaf (inclusive).
    static constexpr std::uint8_t k_max_search_depth = 16;
    std::uint32_t m_path_node[k_max_search_depth]{};
    std::uint16_t m_path_child_idx[k_max_search_depth]{};
    std::uint8_t m_path_len = 0;
};

} // namespace atlas::hfsplus
