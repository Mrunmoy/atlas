// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file catalog.hpp
/// @brief HFS+ catalog B-tree.

// HFS+ catalog B-tree: lookup, path resolution, CRUD.
// Static scratch buffers; no heap.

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
/// @brief Case sensitivity for a catalog comparison.
// ── types ────────────────────────────────────────────────────
struct catalog_compare_ctx
{
    bool case_sensitive = false;
};

/// @brief HFSPlusCatalogFolder, 88 bytes on disk (TN1150).
struct catalog_folder_record
{
    std::int16_t record_type = k_catalog_folder_record;
    std::uint16_t flags = k_catalog_thread_exists_mask;
    std::uint32_t valence = 0;
    std::uint32_t folder_id = 0;
    std::uint32_t create_date = 0;
    std::uint32_t content_mod_date = 0;
    std::uint32_t attribute_mod_date = 0;
    std::uint32_t access_date = 0;
    std::uint32_t backup_date = 0;
    bsd_info permissions{};
    finder_info user_info{};
    finder_info ext_finder_info{};
    std::uint32_t text_encoding = 0;
    std::uint32_t reserved = 0;
};

/// @brief HFSPlusCatalogFile, 248 bytes on disk (TN1150).
struct catalog_file_record
{
    std::int16_t record_type = k_catalog_file_record;
    std::uint16_t flags = k_catalog_thread_exists_mask;
    std::uint32_t reserved1 = 0;
    std::uint32_t file_id = 0;
    std::uint32_t create_date = 0;
    std::uint32_t content_mod_date = 0;
    std::uint32_t attribute_mod_date = 0;
    std::uint32_t access_date = 0;
    std::uint32_t backup_date = 0;
    bsd_info permissions{};
    finder_info user_info{};
    finder_info ext_finder_info{};
    std::uint32_t text_encoding = 0;
    std::uint32_t reserved2 = 0;
    fork_data data_fork{};
    fork_data resource_fork{};
};

/// @brief HFSPlusCatalogThread: record_type, reserved u16, parent_id, node_name.
struct catalog_thread_record
{
    std::int16_t record_type = k_catalog_folder_thread_record;
    std::uint16_t reserved = 0;
    std::uint32_t parent_id = k_cn_root_folder;
    std::uint16_t name_len = 0;
    std::array<std::uint16_t, k_max_utf16_name> name_be{};
};

/// @brief Catalog record found by a lookup.
struct catalog_lookup_result
{
    std::uint32_t cnid = 0;
    std::int16_t record_type = 0;
    std::uint8_t record_buf[k_catalog_record_max]{};
    std::uint16_t record_len = 0;
};

/// @brief Cursor for listing children of one parent CNID (thread skipped).
struct catalog_dir_cursor
{
    std::uint32_t parent_cnid = 0;
    std::uint32_t node_num = 0;
    std::uint16_t record_index = 0;
    bool active = false;
    bool eof = false;
};

/// @brief HFS+ catalog of files and folders.
class catalog
{
public:
    /// @brief Attach the catalog to its B-tree.
    /// @param tree B-tree.
    /// @param case_sensitive True for a case-sensitive HFSX volume.
    // ── lifetime ─────────────────────────────────────────────
    void bind(b_tree* tree, bool case_sensitive);

    /// @brief Find a catalog record by parent and name.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param utf8_name UTF-8 name.
    /// @param out Result written on success.
    /// @return k_ok on success, or a negative error code.
    // ── lookup ───────────────────────────────────────────────
    [[nodiscard]] std::int32_t lookup(std::uint32_t parent_cnid, const char* utf8_name,
                                      catalog_lookup_result& out);

    /// @brief Look up utf16.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param name_be Big-endian UTF-16 name.
    /// @param name_len Name length in bytes.
    /// @param out Result written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t lookup_utf16(std::uint32_t parent_cnid, const std::uint16_t* name_be,
                                            std::uint16_t name_len, catalog_lookup_result& out);

    /// @brief Looks up the (cnid, empty name) thread record that names a CNID.
    /// @param cnid Catalog node id.
    /// @param out Result written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t lookup_thread(std::uint32_t cnid, catalog_thread_record& out);

    /// @brief Read file status for a catalog path.
    /// @param utf8_path UTF-8 path.
    /// @param out Result written on success.
    /// @param out_cnid Catalog node id written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t stat_path(const char* utf8_path, file_stat& out,
                                         std::uint32_t& out_cnid);

    /// @brief Walk a path to its catalog node id.
    /// @param utf8_path UTF-8 path.
    /// @param out_cnid Catalog node id written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t resolve_path(const char* utf8_path, std::uint32_t& out_cnid);

    /// @brief Like resolve_path, but the final component must be a folder.
    /// @param utf8_path UTF-8 path.
    /// @param out_cnid Catalog node id written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t resolve_dir_path(const char* utf8_path, std::uint32_t& out_cnid);

    /// @brief Position cursor on the parent thread (or first child). readdir advances.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param cur Current value.
    /// @return k_ok on success, or a negative error code.
    // ── directories ──────────────────────────────────────────
    [[nodiscard]] std::int32_t open_dir(std::uint32_t parent_cnid, catalog_dir_cursor& cur);
    /// @brief Fills out with the next non-thread child. Returns k_fs_err_not_found at end.
    /// @param cur Current value.
    /// @param out Result written on success.
    /// @return k_fs_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t read_dir(catalog_dir_cursor& cur, dir_ent& out);
    /// @brief Finish a directory iteration.
    /// @param cur Current value.
    void close_dir(catalog_dir_cursor& cur);

    /// @brief Count non-thread children (includes Private Data / null-prefixed names).
    /// @param parent_cnid Parent directory catalog node id.
    /// @param out_count Count written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t count_children(std::uint32_t parent_cnid, std::uint32_t& out_count);

    /// @brief Create a file record under a parent.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param utf8_name UTF-8 name.
    /// @param file_id Catalog node id of the file.
    /// @param data_fork Data fork record.
    /// @return k_ok on success, or a negative error code.
    // ── records ──────────────────────────────────────────────
    [[nodiscard]] std::int32_t create_file(std::uint32_t parent_cnid, const char* utf8_name,
                                           std::uint32_t file_id, const fork_data& data_fork);

    /// @brief Insert a fully-populated file/folder record (permissions, Finder info, forks).
    /// @param parent_cnid Parent directory catalog node id.
    /// @param utf8_name UTF-8 name.
    /// @param rec On-disk record.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t create_file_record(std::uint32_t parent_cnid, const char* utf8_name,
                                                  const catalog_file_record& rec);
    /// @brief Create a file record from a UTF-16 name.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param name_be Big-endian UTF-16 name.
    /// @param name_len Name length in bytes.
    /// @param rec On-disk record.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t create_file_record_utf16(std::uint32_t parent_cnid,
                                                        const std::uint16_t* name_be,
                                                        std::uint16_t name_len,
                                                        const catalog_file_record& rec);
    /// @brief Create a folder record from a UTF-16 name.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param name_be Big-endian UTF-16 name.
    /// @param name_len Name length in bytes.
    /// @param rec On-disk record.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t create_folder_record_utf16(std::uint32_t parent_cnid,
                                                          const std::uint16_t* name_be,
                                                          std::uint16_t name_len,
                                                          const catalog_folder_record& rec);

    /// @brief Update an existing file record.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param utf8_name UTF-8 name.
    /// @param rec On-disk record.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t update_file_record(std::uint32_t parent_cnid, const char* utf8_name,
                                                  const catalog_file_record& rec);
    /// @brief Update a file record identified by a UTF-16 name.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param name_be Big-endian UTF-16 name.
    /// @param name_len Name length in bytes.
    /// @param rec On-disk record.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t update_file_record_utf16(std::uint32_t parent_cnid,
                                                        const std::uint16_t* name_be,
                                                        std::uint16_t name_len,
                                                        const catalog_file_record& rec);
    /// @brief Update an existing folder record.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param utf8_name UTF-8 name.
    /// @param rec On-disk record.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t update_folder_record(std::uint32_t parent_cnid,
                                                    const char* utf8_name,
                                                    const catalog_folder_record& rec);

    /// @brief True when the record type is a folder or file thread record.
    /// @param record_type Catalog record type.
    /// @return True when the record is a thread record.
    [[nodiscard]] static bool is_thread_record(std::int16_t record_type)
    {
        return record_type == k_catalog_folder_thread_record ||
               record_type == k_catalog_file_thread_record;
    }

    /// @brief Write a new fork into a file record.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param utf8_name UTF-8 name.
    /// @param data_fork Data fork record.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t update_file_fork(std::uint32_t parent_cnid, const char* utf8_name,
                                                const fork_data& data_fork);

    /// @brief Updates data fork and optionally resource fork (nullptr = leave rsrc unchanged).
    /// @param parent_cnid Parent directory catalog node id.
    /// @param utf8_name UTF-8 name.
    /// @param data_fork Data fork record.
    /// @param resource_fork Resource fork bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t update_file_forks(std::uint32_t parent_cnid, const char* utf8_name,
                                                 const fork_data& data_fork,
                                                 const fork_data* resource_fork);

    /// @brief Create a directory under a parent catalog node.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param utf8_name UTF-8 name.
    /// @param folder_id Folder catalog node id.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t mkdir(std::uint32_t parent_cnid, const char* utf8_name,
                                     std::uint32_t folder_id);

    /// @brief Looks up and returns the record before deleting. out may be nullptr.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param utf8_name UTF-8 name.
    /// @param out Result written on success.
    /// @return k_fs_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t remove(std::uint32_t parent_cnid, const char* utf8_name,
                                      catalog_lookup_result* out = nullptr);

    /// @brief Rename a catalog record.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param utf8_name UTF-8 name.
    /// @param new_parent_cnid New parent catalog node id.
    /// @param new_utf8_name New UTF-8 name.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t rename(std::uint32_t parent_cnid, const char* utf8_name,
                                      std::uint32_t new_parent_cnid, const char* new_utf8_name);

    /// @brief Encode a catalog key.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param name_be Big-endian UTF-16 name.
    /// @param name_len Name length in bytes.
    /// @param out Result written on success.
    /// @param out_max Capacity of the output buffer.
    /// @param out_len Number of bytes written.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t encode_catalog_key(std::uint32_t parent_cnid,
                                                         const std::uint16_t* name_be,
                                                         std::uint16_t name_len, std::uint8_t* out,
                                                         std::uint16_t out_max,
                                                         std::uint16_t& out_len);

    /// @brief Decode a folder record.
    /// @param data Byte buffer.
    /// @param data_len Number of bytes.
    /// @param out Result written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t decode_folder_record(const std::uint8_t* data,
                                                           std::uint16_t data_len,
                                                           catalog_folder_record& out);

    /// @brief Encode a folder record.
    /// @param rec On-disk record.
    /// @param out Result written on success.
    /// @param out_max Capacity of the output buffer.
    /// @param out_len Number of bytes written.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t encode_folder_record(const catalog_folder_record& rec,
                                                           std::uint8_t* out, std::uint16_t out_max,
                                                           std::uint16_t& out_len);

    /// @brief Decode a file record.
    /// @param data Byte buffer.
    /// @param data_len Number of bytes.
    /// @param out Result written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t
    decode_file_record(const std::uint8_t* data, std::uint16_t data_len, catalog_file_record& out);

    /// @brief Encode a file record.
    /// @param rec On-disk record.
    /// @param out Result written on success.
    /// @param out_max Capacity of the output buffer.
    /// @param out_len Number of bytes written.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t encode_file_record(const catalog_file_record& rec,
                                                         std::uint8_t* out, std::uint16_t out_max,
                                                         std::uint16_t& out_len);

    /// @brief Decode a thread record.
    /// @param data Byte buffer.
    /// @param data_len Number of bytes.
    /// @param out Result written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t decode_thread_record(const std::uint8_t* data,
                                                           std::uint16_t data_len,
                                                           catalog_thread_record& out);

    /// @brief Encode a thread record.
    /// @param rec On-disk record.
    /// @param out Result written on success.
    /// @param out_max Capacity of the output buffer.
    /// @param out_len Number of bytes written.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t encode_thread_record(const catalog_thread_record& rec,
                                                           std::uint8_t* out, std::uint16_t out_max,
                                                           std::uint16_t& out_len);

    /// @brief Compare catalog key.
    /// @param a Key being compared.
    /// @param a_len Length of the first value.
    /// @param b Key being compared against.
    /// @param b_len Length of the second value.
    /// @param ctx Caller context.
    /// @return Less than zero, zero, or greater than zero.
    static int catalog_key_compare(const std::uint8_t* a, std::uint16_t a_len,
                                   const std::uint8_t* b, std::uint16_t b_len, void* ctx);

private:
    /// @brief Inserts a folder/file record under (parent_cnid, name) plus its (cnid, empty name)
    /// thread record. Both go in or neither does.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param name_be Big-endian UTF-16 name.
    /// @param name_len Name length in bytes.
    /// @param rec On-disk record.
    /// @param rec_len Record length in bytes.
    /// @param cnid Catalog node id.
    /// @param thread_type Thread record type.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t insert_entry(std::uint32_t parent_cnid, const std::uint16_t* name_be,
                                            std::uint16_t name_len, const std::uint8_t* rec,
                                            std::uint16_t rec_len, std::uint32_t cnid,
                                            std::int16_t thread_type);

    /// @brief Adds delta to a folder's valence (its immediate child count), which fsck_hfs and
    /// Finder both validate.
    /// @param folder_cnid Folder catalog node id.
    /// @param delta Change in the child count.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t adjust_valence(std::uint32_t folder_cnid, std::int32_t delta);

    /// @brief Walk path components from a starting node.
    /// @param utf8_path UTF-8 path.
    /// @param out_cnid Catalog node id written on success.
    /// @param want_dir True when a directory is required.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t walk_path(const char* utf8_path, std::uint32_t& out_cnid,
                                         bool want_dir);

    b_tree* m_tree = nullptr;
    bool m_case_sensitive = false;
    std::array<std::uint16_t, k_max_utf16_name> m_name_scratch{};
    std::array<std::uint8_t, k_catalog_key_max_length> m_key_scratch{};
    std::array<std::uint8_t, k_catalog_record_max> m_rec_scratch{};
};

} // namespace hfsplus
} // namespace fs
} // namespace elysium
