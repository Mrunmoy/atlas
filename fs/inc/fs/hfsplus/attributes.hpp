// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file attributes.hpp
/// @brief HFS+ attributes B-tree.

// HFS+ Attributes File B-tree (TN1150 CNID 8): extended attributes.
// Keys: file CNID + UTF-16 BE name (+ start_block). Inline (≤2 KiB),
// AttrForkData, and AttrExtents overflow (start_block > 0).
// Static scratch; no heap.

#include "fs/hfsplus/b_tree.hpp"
#include "fs/hfsplus/on_disk.hpp"
#include "fs/hfsplus/unicode.hpp"
#include "fs/types.hpp"

#include <array>
#include <cstdint>

namespace elysium
{
namespace fs
{
namespace hfsplus
{
/// @brief HFS+ extended-attribute tree.
class attributes
{
public:
    /// @brief Attach the attributes tree to its fork.
    /// @param tree B-tree.
    // ── lifetime ─────────────────────────────────────────────
    void bind(b_tree* tree);

    /// @brief Report whether bound.
    /// @return True when it is bound.
    [[nodiscard]] bool is_bound() const
    {
        return m_tree != nullptr;
    }

    /// @brief Returns the value size, or a negative k_fs_err_*.
    /// buf_size == 0, or a null buffer, asks for the size only. Inline values
    /// are copied here. Fork-data queries return the logical size. Callers
    /// read fork bytes through block_io.
    /// @param file_id Catalog node id of the file.
    /// @param utf8_name UTF-8 name.
    /// @param buf Byte buffer.
    /// @param buf_size Buffer size in bytes.
    // ── records ──────────────────────────────────────────────
    [[nodiscard]] std::int32_t get(std::uint32_t file_id, const char* utf8_name, std::uint8_t* buf,
                                   std::uint32_t buf_size);

    /// @brief Write one attribute.
    /// @param file_id Catalog node id of the file.
    /// @param utf8_name UTF-8 name.
    /// @param data Byte buffer.
    /// @param data_len Number of bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t set(std::uint32_t file_id, const char* utf8_name,
                                   const std::uint8_t* data, std::uint32_t data_len);

    /// @brief Insert/replace an AttrForkData record (caller owns ABN allocation).
    /// @param file_id Catalog node id of the file.
    /// @param utf8_name UTF-8 name.
    /// @param fork Fork data.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t set_fork_data(std::uint32_t file_id, const char* utf8_name,
                                             const fork_data& fork);

    /// @brief AttrExtents overflow record (start_block > 0).
    /// @param file_id Catalog node id of the file.
    /// @param utf8_name UTF-8 name.
    /// @param start_block First allocation block.
    /// @param extents Extent descriptors.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t set_attr_extents(std::uint32_t file_id, const char* utf8_name,
                                                std::uint32_t start_block,
                                                const std::array<extent, 8>& extents);

    /// @brief Look up attr extents.
    /// @param file_id Catalog node id of the file.
    /// @param utf8_name UTF-8 name.
    /// @param start_block First allocation block.
    /// @param extents Extent descriptors.
    /// @param found True when the record exists.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t lookup_attr_extents(std::uint32_t file_id, const char* utf8_name,
                                                   std::uint32_t start_block,
                                                   std::array<extent, 8>& extents, bool& found);

    /// @brief Remove every AttrExtents record for this attribute name.
    /// @param file_id Catalog node id of the file.
    /// @param utf8_name UTF-8 name.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t remove_attr_extents(std::uint32_t file_id, const char* utf8_name);

    /// @brief Classify an existing attribute. On success sets rec_type to k_attr_rec_inline_data /
    /// k_attr_rec_fork_data / ...; fork_out is filled for fork-data records only.
    /// @param file_id Catalog node id of the file.
    /// @param utf8_name UTF-8 name.
    /// @param rec_type Record type.
    /// @param fork_out Fork data written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t inspect(std::uint32_t file_id, const char* utf8_name,
                                       std::uint32_t& rec_type, fork_data& fork_out);

    /// @brief Remove one attribute.
    /// @param file_id Catalog node id of the file.
    /// @param utf8_name UTF-8 name.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t remove(std::uint32_t file_id, const char* utf8_name);

    /// @brief NUL-separated UTF-8 names. buf_size==0: size query. Returns bytes needed/written
    /// (including trailing NULs), or negative error.
    /// @param file_id Catalog node id of the file.
    /// @param buf Byte buffer.
    /// @param buf_size Buffer size in bytes.
    // ── list ─────────────────────────────────────────────────
    [[nodiscard]] std::int32_t list(std::uint32_t file_id, char* buf, std::uint32_t buf_size);

    /// @brief Encode attr key.
    /// @param file_id Catalog node id of the file.
    /// @param start_block First allocation block.
    /// @param name_be Big-endian UTF-16 name.
    /// @param name_len Name length in bytes.
    /// @param out Result written on success.
    /// @param out_max Capacity of the output buffer.
    /// @param out_len Number of bytes written.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t
    encode_attr_key(std::uint32_t file_id, std::uint32_t start_block, const std::uint16_t* name_be,
                    std::uint16_t name_len, std::uint8_t* out, std::uint16_t out_max,
                    std::uint16_t& out_len);

    /// @brief Encode an inline attribute record.
    /// @param data Byte buffer.
    /// @param data_len Number of bytes.
    /// @param out Result written on success.
    /// @param out_max Capacity of the output buffer.
    /// @param out_len Number of bytes written.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t encode_inline_record(const std::uint8_t* data,
                                                           std::uint32_t data_len,
                                                           std::uint8_t* out, std::uint16_t out_max,
                                                           std::uint16_t& out_len);

    /// @brief Decode an inline attribute record.
    /// @param data Byte buffer.
    /// @param data_len Number of bytes.
    /// @param out_data Inline data written on success.
    /// @param out_size Size written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t decode_inline_record(const std::uint8_t* data,
                                                           std::uint16_t data_len,
                                                           const std::uint8_t*& out_data,
                                                           std::uint32_t& out_size);

    /// @brief Encode a fork-data attribute record.
    /// @param fork Fork data.
    /// @param out Result written on success.
    /// @param out_max Capacity of the output buffer.
    /// @param out_len Number of bytes written.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t encode_fork_data_record(const fork_data& fork,
                                                              std::uint8_t* out,
                                                              std::uint16_t out_max,
                                                              std::uint16_t& out_len);

    /// @brief Decode a fork-data attribute record.
    /// @param data Byte buffer.
    /// @param data_len Number of bytes.
    /// @param out Result written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t
    decode_fork_data_record(const std::uint8_t* data, std::uint16_t data_len, fork_data& out);

    /// @brief Encode an extents attribute record.
    /// @param extents Extent descriptors.
    /// @param out Result written on success.
    /// @param out_max Capacity of the output buffer.
    /// @param out_len Number of bytes written.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t
    encode_attr_extents_record(const std::array<extent, 8>& extents, std::uint8_t* out,
                               std::uint16_t out_max, std::uint16_t& out_len);

    /// @brief Decode an extents attribute record.
    /// @param data Byte buffer.
    /// @param data_len Number of bytes.
    /// @param out Result written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t decode_attr_extents_record(const std::uint8_t* data,
                                                                 std::uint16_t data_len,
                                                                 std::array<extent, 8>& out);

    /// @brief Compare attr key.
    /// @param a Key being compared.
    /// @param a_len Length of the first value.
    /// @param b Key being compared against.
    /// @param b_len Length of the second value.
    /// @param ctx Caller context.
    /// @return Less than zero, zero, or greater than zero.
    static int attr_key_compare(const std::uint8_t* a, std::uint16_t a_len, const std::uint8_t* b,
                                std::uint16_t b_len, void* ctx);

private:
    /// @brief Convert an attribute name to HFS+ UTF-16.
    /// @param utf8_name UTF-8 name.
    /// @param out_len Number of bytes written.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t name_to_utf16(const char* utf8_name, std::uint16_t& out_len);
    /// @brief Find an attribute record.
    /// @param file_id Catalog node id of the file.
    /// @param name_be Big-endian UTF-16 name.
    /// @param name_len Name length in bytes.
    /// @param node_num B-tree node number.
    /// @param rec_index Record index.
    /// @param found True when the record exists.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t lookup(std::uint32_t file_id, const std::uint16_t* name_be,
                                      std::uint16_t name_len, std::uint32_t& node_num,
                                      std::uint16_t& rec_index, bool& found);
    /// @brief Replace the bytes of an existing record.
    /// @param file_id Catalog node id of the file.
    /// @param name_be Big-endian UTF-16 name.
    /// @param name_len Name length in bytes.
    /// @param rec On-disk record.
    /// @param rec_len Record length in bytes.
    /// @return k_ok on success, or a negative error code.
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
} // namespace elysium
