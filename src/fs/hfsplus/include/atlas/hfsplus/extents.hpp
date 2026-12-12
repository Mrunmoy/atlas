// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file extents.hpp
/// @brief HFS+ extent overflow B-tree.

// Fork extent resolution and byte-range I/O via block_io.
// Inline 8 extents first; when those fill, records go in the extents overflow
// B-tree (TN1150). Catalog/allocation forks stay inline-only via the static APIs.

#include "atlas/hfsplus/block_io.hpp"
#include "atlas/hfsplus/compat_types.hpp"
#include "atlas/hfsplus/on_disk.hpp"

#include <cstdint>

namespace atlas::hfsplus
{
/// @brief HFS+ B-tree of keyed records.
class b_tree;

/// @brief Fork type data.
static constexpr std::uint8_t k_fork_type_data = 0x00;
/// @brief Fork type resource.
static constexpr std::uint8_t k_fork_type_resource = 0xFF;
/// @brief 8 extents.
static constexpr std::uint16_t k_extent_overflow_record_size = 64;

/// @brief Maps a file fork onto allocation blocks.
class extent_map
{
public:
    /// @brief Attach the extents overflow B-tree.
    /// @param tree B-tree.
    // ── lifetime ─────────────────────────────────────────────
    void bind_overflow_tree(b_tree* tree)
    {
        m_overflow_tree = tree;
    }

    /// @brief Inline-only resolve (catalog / extents / allocation forks).
    /// @param fork Fork data.
    /// @param logical_block Logical block number.
    /// @param physical_abn Physical allocation block.
    /// @return k_ok on success, or a negative error code.
    // ── resolve ──────────────────────────────────────────────
    [[nodiscard]] static std::int32_t resolve(const fork_data& fork, std::uint32_t logical_block,
                                              std::uint32_t& physical_abn);

    /// @brief Inline first, then overflow B-tree for (file_id, fork_type).
    /// @param fork Fork data.
    /// @param file_id Catalog node id of the file.
    /// @param fork_type Data or resource fork.
    /// @param logical_block Logical block number.
    /// @param physical_abn Physical allocation block.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t resolve_fork(const fork_data& fork, std::uint32_t file_id,
                                            std::uint8_t fork_type, std::uint32_t logical_block,
                                            std::uint32_t& physical_abn);

    /// @brief Read bytes from a fork.
    /// @param io Block device.
    /// @param fork Fork data.
    /// @param byte_offset Offset from the start of the object, in bytes.
    /// @param buf Byte buffer.
    /// @param len Number of bytes.
    /// @return k_ok on success, or a negative error code.
    // ── transfer ─────────────────────────────────────────────
    [[nodiscard]] static std::int32_t read_fork(block_io& io, const fork_data& fork,
                                                std::uint64_t byte_offset, std::uint8_t* buf,
                                                std::uint32_t len);

    /// @brief Write bytes into a fork.
    /// @param io Block device.
    /// @param fork Fork data.
    /// @param byte_offset Offset from the start of the object, in bytes.
    /// @param buf Byte buffer.
    /// @param len Number of bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t write_fork(block_io& io, fork_data& fork,
                                                 std::uint64_t byte_offset, const std::uint8_t* buf,
                                                 std::uint32_t len);

    /// @brief Read file bytes through the extent map.
    /// @param io Block device.
    /// @param fork Fork data.
    /// @param file_id Catalog node id of the file.
    /// @param fork_type Data or resource fork.
    /// @param byte_offset Offset from the start of the object, in bytes.
    /// @param buf Byte buffer.
    /// @param len Number of bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t read_fork_data(block_io& io, const fork_data& fork,
                                              std::uint32_t file_id, std::uint8_t fork_type,
                                              std::uint64_t byte_offset, std::uint8_t* buf,
                                              std::uint32_t len);

    /// @brief Write file bytes through the extent map.
    /// @param io Block device.
    /// @param fork Fork data.
    /// @param file_id Catalog node id of the file.
    /// @param fork_type Data or resource fork.
    /// @param byte_offset Offset from the start of the object, in bytes.
    /// @param buf Byte buffer.
    /// @param len Number of bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write_fork_data(block_io& io, fork_data& fork, std::uint32_t file_id,
                                               std::uint8_t fork_type, std::uint64_t byte_offset,
                                               const std::uint8_t* buf, std::uint32_t len);

    /// @brief Inline-only append (no overflow). Returns k_fs_err_no_space when full.
    /// @param fork Fork data.
    /// @param start_abn First allocation block.
    /// @param block_count Number of blocks.
    // ── overflow ─────────────────────────────────────────────
    [[nodiscard]] static std::int32_t append_extent(fork_data& fork, std::uint32_t start_abn,
                                                    std::uint32_t block_count);

    /// @brief Inline first; on full slots, insert/update overflow for file_id.
    /// @param fork Fork data.
    /// @param file_id Catalog node id of the file.
    /// @param fork_type Data or resource fork.
    /// @param start_abn First allocation block.
    /// @param block_count Number of blocks.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t append_extent_for_file(fork_data& fork, std::uint32_t file_id,
                                                      std::uint8_t fork_type,
                                                      std::uint32_t start_abn,
                                                      std::uint32_t block_count);

    /// @brief Free every overflow extent record for this file fork (bitmap clear is caller's job
    /// via returned ranges — this clears tree records and returns blocks through the provided
    /// callback path in the volume).
    /// @param file_id Catalog node id of the file.
    /// @param fork_type Data or resource fork.
    /// @param ctx Caller context.
    /// @param ctx Caller context.
    /// @return k_fs_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t for_each_overflow_extent(
        std::uint32_t file_id, std::uint8_t fork_type,
        bool (*visit)(std::uint32_t start_abn, std::uint32_t block_count, void* ctx), void* ctx);

    /// @brief Delete the overflow extents for one file.
    /// @param file_id Catalog node id of the file.
    /// @param fork_type Data or resource fork.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t remove_overflow_for_file(std::uint32_t file_id,
                                                        std::uint8_t fork_type);

    /// @brief Truncate overflow extents for (file_id, fork_type) to keep_blocks logical blocks.
    /// Reclaims tail blocks via on_free(start_abn, block_count, ctx), updates any partially
    /// trimmed overflow record, and removes tail overflow records starting at or past keep_blocks.
    [[nodiscard]] std::int32_t truncate_overflow(
        std::uint32_t file_id, std::uint8_t fork_type, std::uint32_t keep_blocks,
        bool (*on_free)(std::uint32_t start_abn, std::uint32_t block_count, void* ctx), void* ctx);

    /// @brief TN1150 bad-block file: overflow extents keyed by k_cn_bad_block_file (no catalog).
    /// key.start_block == physical ABN (sparse identity).
    /// @param start_abn First allocation block.
    /// @param block_count Number of blocks.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t add_bad_block_extent(std::uint32_t start_abn,
                                                    std::uint32_t block_count);

    /// @brief Encode an extent-overflow key.
    /// @param fork_type Data or resource fork.
    /// @param file_id Catalog node id of the file.
    /// @param start_block First allocation block.
    /// @param out Result written on success.
    /// @param out_max Capacity of the output buffer.
    /// @return The encoded key length.
    static std::uint16_t encode_extent_key(std::uint8_t fork_type, std::uint32_t file_id,
                                           std::uint32_t start_block, std::uint8_t* out,
                                           std::uint16_t out_max);

    /// @brief Compare extent key.
    /// @param a Key being compared.
    /// @param a_len Length of the first value.
    /// @param b Key being compared against.
    /// @param b_len Length of the second value.
    /// @param ctx Caller context.
    /// @return Less than zero, zero, or greater than zero.
    static int extent_key_compare(const std::uint8_t* a, std::uint16_t a_len, const std::uint8_t* b,
                                  std::uint16_t b_len, void* ctx);

private:
    /// @brief Look up overflow record.
    /// @param file_id Catalog node id of the file.
    /// @param fork_type Data or resource fork.
    /// @param logical_block Logical block number.
    /// @param node_num B-tree node number.
    /// @param rec_index Record index.
    /// @param found True when the record exists.
    /// @param rec_start_block First block of the record.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t lookup_overflow_record(std::uint32_t file_id, std::uint8_t fork_type,
                                                      std::uint32_t logical_block,
                                                      std::uint32_t& node_num,
                                                      std::uint16_t& rec_index, bool& found,
                                                      std::uint32_t& rec_start_block);

    /// @brief Add an overflow extent for a file.
    /// @param fork Fork data.
    /// @param file_id Catalog node id of the file.
    /// @param fork_type Data or resource fork.
    /// @param start_abn First allocation block.
    /// @param block_count Number of blocks.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t append_overflow(fork_data& fork, std::uint32_t file_id,
                                               std::uint8_t fork_type, std::uint32_t start_abn,
                                               std::uint32_t block_count);

    b_tree* m_overflow_tree = nullptr;
};

} // namespace atlas::hfsplus
