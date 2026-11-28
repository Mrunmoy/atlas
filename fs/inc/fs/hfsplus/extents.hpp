// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// Fork extent resolution and byte-range I/O via BlockIo.
// Inline 8 extents first; when those fill, records go in the extents overflow
// B-tree (TN1150). Catalog/allocation forks stay inline-only via the static APIs.

#include "fs/hfsplus/block_io.hpp"
#include "fs/hfsplus/on_disk.hpp"
#include "fs/types.hpp"

#include <cstdint>

namespace fs
{
namespace hfsplus
{
class b_tree;

static constexpr std::uint8_t k_fork_type_data = 0x00;
static constexpr std::uint8_t k_fork_type_resource = 0xFF;
static constexpr std::uint16_t k_extent_overflow_record_size = 64; // 8 extents

class extent_map
{
public:
    void bind_overflow_tree(b_tree* tree)
    {
        m_overflow_tree = tree;
    }

    // Inline-only resolve (catalog / extents / allocation forks).
    [[nodiscard]] static std::int32_t resolve(const fork_data& fork, std::uint32_t logical_block,
                                              std::uint32_t& physical_abn);

    // Inline first, then overflow B-tree for (fileId, forkType).
    [[nodiscard]] std::int32_t resolve_fork(const fork_data& fork, std::uint32_t file_id,
                                           std::uint8_t fork_type, std::uint32_t logical_block,
                                           std::uint32_t& physical_abn);

    [[nodiscard]] static std::int32_t read_fork(block_io& io, const fork_data& fork,
                                               std::uint64_t byte_offset, std::uint8_t* buf,
                                               std::uint32_t len);

    [[nodiscard]] static std::int32_t write_fork(block_io& io, fork_data& fork,
                                                std::uint64_t byte_offset, const std::uint8_t* buf,
                                                std::uint32_t len);

    [[nodiscard]] std::int32_t read_fork_data(block_io& io, const fork_data& fork, std::uint32_t file_id,
                                            std::uint8_t fork_type, std::uint64_t byte_offset,
                                            std::uint8_t* buf, std::uint32_t len);

    [[nodiscard]] std::int32_t write_fork_data(block_io& io, fork_data& fork, std::uint32_t file_id,
                                             std::uint8_t fork_type, std::uint64_t byte_offset,
                                             const std::uint8_t* buf, std::uint32_t len);

    // Inline-only append (no overflow). Returns kFsErrNoSpace when full.
    [[nodiscard]] static std::int32_t append_extent(fork_data& fork, std::uint32_t start_abn,
                                                   std::uint32_t block_count);

    // Inline first; on full slots, insert/update overflow for fileId.
    [[nodiscard]] std::int32_t append_extent_for_file(fork_data& fork, std::uint32_t file_id,
                                                   std::uint8_t fork_type, std::uint32_t start_abn,
                                                   std::uint32_t block_count);

    // Free every overflow extent record for this file fork (bitmap clear is
    // caller's job via returned ranges — this clears tree records and returns
    // blocks through the provided callback path in the volume).
    [[nodiscard]] std::int32_t for_each_overflow_extent(
        std::uint32_t file_id, std::uint8_t fork_type,
        bool (*visit)(std::uint32_t start_abn, std::uint32_t block_count, void* ctx), void* ctx);

    [[nodiscard]] std::int32_t remove_overflow_for_file(std::uint32_t file_id, std::uint8_t fork_type);

    // TN1150 bad-block file: overflow extents keyed by kCnBadBlockFile (no catalog).
    // key.startBlock == physical ABN (sparse identity).
    [[nodiscard]] std::int32_t add_bad_block_extent(std::uint32_t start_abn, std::uint32_t block_count);

    static std::uint16_t encode_extent_key(std::uint8_t fork_type, std::uint32_t file_id,
                                         std::uint32_t start_block, std::uint8_t* out,
                                         std::uint16_t out_max);

    static int extent_key_compare(const std::uint8_t* a, std::uint16_t a_len, const std::uint8_t* b,
                                std::uint16_t b_len, void* ctx);

private:
    [[nodiscard]] std::int32_t lookup_overflow_record(std::uint32_t file_id, std::uint8_t fork_type,
                                                    std::uint32_t logical_block,
                                                    std::uint32_t& node_num, std::uint16_t& rec_index,
                                                    bool& found, std::uint32_t& rec_start_block);

    [[nodiscard]] std::int32_t append_overflow(fork_data& fork, std::uint32_t file_id,
                                              std::uint8_t fork_type, std::uint32_t start_abn,
                                              std::uint32_t block_count);

    b_tree* m_overflow_tree = nullptr;
};

} // namespace hfsplus
} // namespace fs
