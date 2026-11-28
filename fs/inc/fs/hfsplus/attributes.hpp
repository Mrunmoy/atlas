// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// HFS+ Attributes File B-tree (TN1150 CNID 8): extended attributes.
// Keys: file CNID + UTF-16 BE name (+ startBlock). Inline (≤2 KiB),
// AttrForkData, and AttrExtents overflow (startBlock > 0).
// Static scratch; no heap.

#include "fs/hfsplus/b_tree.hpp"
#include "fs/hfsplus/on_disk.hpp"
#include "fs/hfsplus/unicode.hpp"
#include "fs/types.hpp"

#include <array>
#include <cstdint>

namespace fs
{
namespace hfsplus
{
class attributes
{
public:
    void bind(b_tree* tree);

    [[nodiscard]] bool is_bound() const
    {
        return m_tree != nullptr;
    }

    // Returns value size (>=0), or a negative kFsErr*.
    // bufSize==0 (or buf==nullptr): size query only.
    // Inline values are copied here; fork-data size queries return
    // logicalSize — callers must read fork bytes via BlockIo.
    [[nodiscard]] std::int32_t get(std::uint32_t file_id, const char* utf8_name, std::uint8_t* buf,
                                   std::uint32_t buf_size);

    [[nodiscard]] std::int32_t set(std::uint32_t file_id, const char* utf8_name,
                                   const std::uint8_t* data, std::uint32_t data_len);

    // Insert/replace an AttrForkData record (caller owns ABN allocation).
    [[nodiscard]] std::int32_t set_fork_data(std::uint32_t file_id, const char* utf8_name,
                                           const fork_data& fork);

    // AttrExtents overflow record (startBlock > 0).
    [[nodiscard]] std::int32_t set_attr_extents(std::uint32_t file_id, const char* utf8_name,
                                              std::uint32_t start_block,
                                              const std::array<extent, 8>& extents);

    [[nodiscard]] std::int32_t lookup_attr_extents(std::uint32_t file_id, const char* utf8_name,
                                                 std::uint32_t start_block,
                                                 std::array<extent, 8>& extents, bool& found);

    // Remove every AttrExtents record for this attribute name.
    [[nodiscard]] std::int32_t remove_attr_extents(std::uint32_t file_id, const char* utf8_name);

    // Classify an existing attribute. On success sets recType to
    // kAttrRecInlineData / kAttrRecForkData / ...; forkOut is filled for
    // fork-data records only.
    [[nodiscard]] std::int32_t inspect(std::uint32_t file_id, const char* utf8_name,
                                       std::uint32_t& rec_type, fork_data& fork_out);

    [[nodiscard]] std::int32_t remove(std::uint32_t file_id, const char* utf8_name);

    // NUL-separated UTF-8 names. bufSize==0: size query. Returns bytes
    // needed/written (including trailing NULs), or negative error.
    [[nodiscard]] std::int32_t list(std::uint32_t file_id, char* buf, std::uint32_t buf_size);

    [[nodiscard]] static std::int32_t encode_attr_key(std::uint32_t file_id, std::uint32_t start_block,
                                                    const std::uint16_t* name_be,
                                                    std::uint16_t name_len, std::uint8_t* out,
                                                    std::uint16_t out_max, std::uint16_t& out_len);

    [[nodiscard]] static std::int32_t encode_inline_record(const std::uint8_t* data,
                                                         std::uint32_t data_len, std::uint8_t* out,
                                                         std::uint16_t out_max,
                                                         std::uint16_t& out_len);

    [[nodiscard]] static std::int32_t decode_inline_record(const std::uint8_t* data,
                                                         std::uint16_t data_len,
                                                         const std::uint8_t*& out_data,
                                                         std::uint32_t& out_size);

    [[nodiscard]] static std::int32_t encode_fork_data_record(const fork_data& fork, std::uint8_t* out,
                                                           std::uint16_t out_max,
                                                           std::uint16_t& out_len);

    [[nodiscard]] static std::int32_t decode_fork_data_record(const std::uint8_t* data,
                                                           std::uint16_t data_len, fork_data& out);

    [[nodiscard]] static std::int32_t encode_attr_extents_record(const std::array<extent, 8>& extents,
                                                              std::uint8_t* out,
                                                              std::uint16_t out_max,
                                                              std::uint16_t& out_len);

    [[nodiscard]] static std::int32_t decode_attr_extents_record(const std::uint8_t* data,
                                                              std::uint16_t data_len,
                                                              std::array<extent, 8>& out);

    static int attr_key_compare(const std::uint8_t* a, std::uint16_t a_len, const std::uint8_t* b,
                              std::uint16_t b_len, void* ctx);

private:
    [[nodiscard]] std::int32_t name_to_utf16(const char* utf8_name, std::uint16_t& out_len);
    [[nodiscard]] std::int32_t lookup(std::uint32_t file_id, const std::uint16_t* name_be,
                                      std::uint16_t name_len, std::uint32_t& node_num,
                                      std::uint16_t& rec_index, bool& found);
    [[nodiscard]] std::int32_t replace_record(std::uint32_t file_id, const std::uint16_t* name_be,
                                             std::uint16_t name_len, const std::uint8_t* rec,
                                             std::uint16_t rec_len);

    b_tree* m_tree = nullptr;
    std::array<std::uint16_t, k_max_attr_name_len> m_name_scratch{};
    std::array<std::uint8_t, k_attr_key_max_length> m_key_scratch{};
    std::array<std::uint8_t, k_attr_inline_record_max> m_rec_scratch{};
};

} // namespace hfsplus
} // namespace fs
