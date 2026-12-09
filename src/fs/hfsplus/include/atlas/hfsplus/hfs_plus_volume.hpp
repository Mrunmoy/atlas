// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file hfs_plus_volume.hpp
/// @brief HFS+ and HFSX volume operations.

// HFS+ volume facade: format, mount, file CRUD via volume_ops adapter.
// All state in static arrays; no heap.

#include "atlas/hfsplus/allocation.hpp"
#include "atlas/hfsplus/attributes.hpp"
#include "atlas/hfsplus/b_tree.hpp"
#include "atlas/hfsplus/block_io.hpp"
#include "atlas/hfsplus/catalog.hpp"
#include "atlas/hfsplus/compat_types.hpp"
#include "atlas/hfsplus/decmpfs.hpp"
#include "atlas/hfsplus/extents.hpp"
#include "atlas/hfsplus/fs_ccm_scratch.hpp"
#include "atlas/hfsplus/journal.hpp"
#include "atlas/hfsplus/on_disk.hpp"

#include <array>
#include <cstdint>

namespace atlas::hfsplus
{
/// @brief Min volume bytes.
static constexpr std::uint32_t k_min_volume_bytes = 768 * 1024;
/// @brief Format catalog nodes.
static constexpr std::uint32_t k_format_catalog_nodes = 128;
/// @brief Format extents nodes.
static constexpr std::uint32_t k_format_extents_nodes = 16;
/// @brief Format attributes nodes.
static constexpr std::uint32_t k_format_attributes_nodes = 16;
/// @brief Sized so k_max_journal_entries data blocks plus the Apple journal overhead
/// fit inside this many reserved 4 KiB blocks. A transaction bootstrapping the attributes B-tree
/// for the very first xattr on a volume (e.g. the first hard link ever created) can log up to 32
/// blocks; keep headroom above that.
static constexpr std::uint32_t k_format_journal_blocks = 40;
/// @brief Format hot files nodes.
static constexpr std::uint32_t k_format_hot_files_nodes = 2;

/// @brief macOS shows this in Finder and it is the node_name of the root catalog record; TN1150
/// requires a non-empty root name.
static constexpr const char* k_default_volume_name = "Atlas";

/// @brief One open HFS+ file.
struct open_slot
{
    bool in_use = false;
    std::uint32_t cnid = 0;
    std::uint32_t parent_cnid = 0;
    std::array<char, k_max_path_len> name{};
    /// @brief Selected fork for read/write/seek/trunc; companion is the other.
    fork_data fork{};
    fork_data companion_fork{};
    bool resource_fork = false;
    bool hard_link = false;
    /// @brief When hard_link, forks live on the indirect node under data_parent/data_name.
    std::uint32_t data_parent_cnid = 0;
    std::array<char, k_max_path_len> data_name{};
    std::uint64_t position = 0;
    std::uint32_t flags = 0;
    bool dirty = false;
    /// @brief Set when any successful read occurs; close may refresh access_date.
    bool accessed = false;
    /// @brief When true, data-fork reads come from m_decmpfsCache (shared volume buffer).
    bool compressed = false;
    std::uint32_t compressed_size = 0;
};

/// @brief One open HFS+ directory.
struct dir_slot
{
    bool in_use = false;
    catalog_dir_cursor cursor{};
};

/// @brief Mounted HFS+ volume.
class hfs_plus_volume
{
public:
    /// @brief Attach the volume to a block device.
    /// @param dev Block device.
    /// @return k_ok on success, or a negative error code.
    // ── lifetime ─────────────────────────────────────────────
    [[nodiscard]] std::int32_t bind(block_device* dev, hfsplus_arena* arena = nullptr);
    /// @brief case_sensitive=true formats HFSX (HX / binary key_compare_type). journaled=true
    /// (default) writes Apple journal_info_block + empty JNLx. embed_byte_offset>0 places the HFS+
    /// volume after a classic HFS wrapper MDB.
    /// @param case_sensitive True for a case-sensitive HFSX volume.
    /// @param journaled True when journaling is enabled.
    /// @param embed_byte_offset Byte offset of the embedded volume.
    /// @return k_fs_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t format(bool case_sensitive = false, bool journaled = true,
                                      std::uint64_t embed_byte_offset = 0);
    /// @brief Format with a classic HFS wrapper (MDB at byte 1024, HFS+ at 4096).
    /// @param case_sensitive True for a case-sensitive HFSX volume.
    /// @param journaled True when journaling is enabled.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t format_wrapped(bool case_sensitive = false, bool journaled = true);
    /// @brief Read the volume header and mount.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t mount();
    /// @brief Flush metadata and mark the volume unmounted.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t unmount();

    /// @brief Open a file. The path is absolute.
    /// @param path Absolute path.
    /// @param flags Open flags.
    /// @return k_ok on success, or a negative error code.
    // ── files ────────────────────────────────────────────────
    [[nodiscard]] std::int32_t open(const char* path, std::uint32_t flags);
    /// @brief Close a file handle.
    /// @param handle Open handle.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t close(std::int32_t handle);
    /// @brief Return persistent HFS+ Catalog Node ID (CNID) for an open handle, or 0 if invalid.
    [[nodiscard]] std::uint32_t handle_cnid(std::int32_t handle) const noexcept
    {
        if (handle < 0 || static_cast<std::size_t>(handle) >= m_open_files.size() ||
            !m_open_files[static_cast<std::size_t>(handle)].in_use)
        {
            return 0U;
        }
        return m_open_files[static_cast<std::size_t>(handle)].cnid;
    }
    /// @brief Read bytes from an open file.
    /// @param handle Open handle.
    /// @param buf Byte buffer.
    /// @param count Number of items.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t read(std::int32_t handle, std::uint8_t* buf, std::uint32_t count);
    /// @brief Write bytes to an open file.
    /// @param handle Open handle.
    /// @param buf Byte buffer.
    /// @param count Number of items.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write(std::int32_t handle, const std::uint8_t* buf,
                                     std::uint32_t count);
    /// @brief Move the file position.
    /// @param handle Open handle.
    /// @param offset Byte offset.
    /// @param whence Seek origin.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t seek(std::int32_t handle, std::int32_t offset, std::uint32_t whence);
    /// @brief Resize an open writable file to new_size bytes (shrinking frees tail extents;
    /// extending zero-fills).
    /// @param handle Open handle.
    /// @param new_size Target logical size in bytes.
    /// @return k_fs_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t truncate(std::int32_t handle, std::uint64_t new_size);
    /// @brief Read file status. The path is absolute.
    /// @param path Absolute path.
    /// @param out Result written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t stat(const char* path, file_stat& out);
    /// @brief Create a directory. The path is absolute.
    /// @param path Absolute path.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t mkdir(const char* path);
    /// @brief Remove a file or an empty directory.
    /// @param path Absolute path.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t remove(const char* path);
    /// @brief Rename a file or directory.
    /// @param old_path Existing path.
    /// @param new_path Path of the new name.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t rename(const char* old_path, const char* new_path);
    /// @brief Report free space in bytes.
    /// @param free_bytes Free space in bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t free_space(std::uint32_t& free_bytes);

    /// @brief Open a directory for iteration.
    /// @param path Absolute path.
    /// @return k_ok on success, or a negative error code.
    // ── directories ──────────────────────────────────────────
    [[nodiscard]] std::int32_t opendir(const char* path);
    /// @brief Read the next directory entry.
    /// @param dir_handle Directory handle.
    /// @param out Result written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t readdir(std::int32_t dir_handle, dir_ent& out);
    /// @brief Close a directory iteration.
    /// @param dir_handle Directory handle.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t closedir(std::int32_t dir_handle);

    /// @brief Extended attributes (Attributes File). Size-query: buf_size==0. listxattr/getxattr
    /// return byte count (>=0) or negative error.
    /// @param path Absolute path.
    /// @param buf Byte buffer.
    /// @param buf_size Buffer size in bytes.
    // ── attributes ───────────────────────────────────────────
    [[nodiscard]] std::int32_t listxattr(const char* path, char* buf, std::uint32_t buf_size);
    /// @brief Read one extended attribute.
    /// @param path Absolute path.
    /// @param name File or attribute name.
    /// @param buf Byte buffer.
    /// @param buf_size Buffer size in bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t getxattr(const char* path, const char* name, std::uint8_t* buf,
                                        std::uint32_t buf_size);
    /// @brief Write one extended attribute.
    /// @param path Absolute path.
    /// @param name File or attribute name.
    /// @param buf Byte buffer.
    /// @param buf_size Buffer size in bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t setxattr(const char* path, const char* name, const std::uint8_t* buf,
                                        std::uint32_t buf_size);
    /// @brief Remove one extended attribute.
    /// @param path Absolute path.
    /// @param name File or attribute name.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t removexattr(const char* path, const char* name);

    /// @brief ACL blob stored as com.apple.system.Security (opaque round-trip).
    /// @param path Absolute path.
    /// @param buf Byte buffer.
    /// @param buf_size Buffer size in bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t set_acl_blob(const char* path, const std::uint8_t* buf,
                                            std::uint32_t buf_size);
    /// @brief Return acl blob.
    /// @param path Absolute path.
    /// @param buf Byte buffer.
    /// @param buf_size Buffer size in bytes.
    /// @return k_fs_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t get_acl_blob(const char* path, std::uint8_t* buf,
                                            std::uint32_t buf_size);

    /// @brief Symlink: target UTF-8 in data fork; open follows one absolute same-volume hop.
    /// @param target Symbolic link target.
    /// @param link_path Path of the new link.
    /// @return k_ok on success, or a negative error code.
    // ── links ────────────────────────────────────────────────
    [[nodiscard]] std::int32_t symlink(const char* target, const char* link_path);
    /// @brief Returns bytes written (excl. NUL) or needed size when buf_size==0.
    /// @param path Absolute path.
    /// @param buf Byte buffer.
    /// @param buf_size Buffer size in bytes.
    /// @return k_fs_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t readlink(const char* path, char* buf, std::uint32_t buf_size);
    /// @brief Create a hard link.
    /// @param existing_path Path of the existing file.
    /// @param new_path Path of the new name.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t link(const char* existing_path, const char* new_path);
    /// @brief Set the file mode.
    /// @param path Absolute path.
    /// @param mode Permission bits.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t chmod(const char* path, std::uint16_t mode);
    /// @brief Set the file owner and group.
    /// @param path Absolute path.
    /// @param uid User id.
    /// @param gid Group id.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t chown(const char* path, std::uint32_t uid, std::uint32_t gid);

    /// @brief Mark an allocation block as bad (TN1150 bad-block file / CNID 5). Sets
    /// k_attr_spared_blocks, allocates the ABN, and records an overflow extent.
    /// @param abn Allocation block number.
    /// @return k_ok on success, or a negative error code.
    // ── queries ──────────────────────────────────────────────
    [[nodiscard]] std::int32_t spare_block(std::uint32_t abn);

    /// @brief TN1150 consistency checks (see fsck.cpp). Returns k_fs_ok when clean.
    /// @param error_count Number of errors.
    /// @return k_fs_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t check(std::uint32_t& error_count);

    /// @brief Volume name as stored in the root catalog thread record.
    /// @param out Result written on success.
    /// @param out_max Capacity of the output buffer.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t volume_name(char* out, std::uint32_t out_max);

    /// @brief Report whether read only.
    /// @return True when it is read only.
    [[nodiscard]] bool is_read_only() const
    {
        return m_read_only;
    }

    /// @brief First ABN past format-time metadata forks (allocation/catalog/etc.).
    /// @return The first allocation block available to files.
    [[nodiscard]] std::uint32_t first_user_abn() const;

    /// @brief End of the reserved metadata zone (next_allocation hint for user data).
    /// @return The first block after the metadata zone.
    std::uint32_t metadata_zone_end() const
    {
        return m_metadata_zone_end;
    }

    /// @brief Return journal.
    /// @return The volume journal.
    journal& get_journal()
    {
        return m_journal;
    }

    /// @brief Return catalog.
    /// @return The catalog.
    catalog& get_catalog()
    {
        return m_catalog;
    }

    /// @brief Return the allocation bitmap.
    /// @return A reference to the object.
    allocation_bitmap& allocation()
    {
        return m_alloc;
    }

    /// @brief Return extent map.
    /// @return The extent map.
    extent_map& get_extent_map()
    {
        return m_extent_map;
    }

    /// @brief Return the extents overflow tree.
    /// @return A reference to the object.
    b_tree& extents_tree()
    {
        return m_extents_tree;
    }

    /// @brief Return attributes.
    /// @return The attributes tree.
    attributes& get_attributes()
    {
        return m_attributes;
    }

    /// @brief TN1150 Hot Files: record a file access (thread + temperature keys).
    /// @param cnid Catalog node id.
    /// @param fork_type Data or resource fork.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t record_hot_file_access(std::uint32_t cnid, std::uint8_t fork_type);

    /// @brief Return the attributes tree.
    /// @return A reference to the object.
    b_tree& attributes_tree()
    {
        return m_attributes_tree;
    }

    /// @brief Report whether mounted.
    /// @return True when it is mounted.
    [[nodiscard]] bool is_mounted() const
    {
        return m_mounted;
    }

    /// @brief Return block io.
    /// @return The volume block I/O.
    block_io& get_block_io()
    {
        return m_io;
    }

    /// @brief Return volume header.
    /// @return The in-memory volume header.
    volume_header& get_volume_header()
    {
        return m_vh;
    }

private:
    /// @brief Read the volume header.
    /// @return k_ok on success, or a negative error code.
    // ── helpers ──────────────────────────────────────────────
    [[nodiscard]] std::int32_t read_volume_header();
    /// @brief Write the volume header.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write_volume_header();
    /// @brief Write the alternate volume header.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write_alternate_volume_header();
    /// @brief Initialize modules.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t init_modules();
    /// @brief Attach the journal for this volume.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t bind_journal();
    /// @brief Mark the volume clean or dirty.
    /// @param clean True when the volume is clean.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t set_clean_flag(bool clean);
    /// @brief Find an HFS+ volume inside an HFS wrapper.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t detect_and_unwrap_hfs_wrapper();
    /// @brief Allocate the next catalog node id.
    /// @param out_id Id written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t allocate_catalog_id(std::uint32_t& out_id);
    /// @brief Allocate a run of blocks for a fork.
    /// @param count Number of items.
    /// @param hint Search hint.
    /// @param start First allocation block.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t allocate_blocks(std::uint32_t count, std::uint32_t hint,
                                               std::uint32_t& start);
    /// @brief Recompute the end of the metadata zone.
    void refresh_metadata_zone_end();
    /// @brief Free the extents stored in the file record.
    /// @param fork Fork data.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t free_inline_fork_extents(const fork_data& fork);
    /// @brief Free every extent of a fork.
    /// @param cnid Catalog node id.
    /// @param fork_type Data or resource fork.
    /// @param fork Fork data.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t free_fork_extents(std::uint32_t cnid, std::uint8_t fork_type,
                                                 const fork_data& fork);
    /// @brief Extend a fork to a new logical size.
    /// @param fork Fork data.
    /// @param cnid Catalog node id.
    /// @param fork_type Data or resource fork.
    /// @param new_logical_size New logical size in bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t grow_fork(fork_data& fork, std::uint32_t cnid,
                                         std::uint8_t fork_type, std::uint64_t new_logical_size);
    /// @brief Grow a B-tree's backing fork.
    /// @param fork Fork data.
    /// @param cnid Catalog node id.
    /// @param add_nodes Number of nodes to add.
    /// @param node_size Node size in bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t extend_b_tree_fork(fork_data& fork, std::uint32_t cnid,
                                                  std::uint32_t add_nodes, std::uint16_t node_size);
    /// @brief Grow the catalog file when the tree asks.
    /// @param ctx Caller context.
    /// @param add_nodes Number of nodes to add.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t extend_catalog_handler(void* ctx, std::uint32_t add_nodes);
    /// @brief Grow the extents file when the tree asks.
    /// @param ctx Caller context.
    /// @param add_nodes Number of nodes to add.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t extend_extents_handler(void* ctx, std::uint32_t add_nodes);
    /// @brief Grow the attributes file when the tree asks.
    /// @param ctx Caller context.
    /// @param add_nodes Number of nodes to add.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t extend_attributes_handler(void* ctx, std::uint32_t add_nodes);
    /// @brief Write the volume header at a byte offset.
    /// @param byte_offset Offset from the start of the object, in bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t persist_volume_header_at(std::uint64_t byte_offset);
    /// @brief Find the catalog node id for an extended attribute.
    /// @param path Absolute path.
    /// @param out_cnid Catalog node id written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t resolve_xattr_cnid(const char* path, std::uint32_t& out_cnid);
    /// @brief Allocate blocks for an attribute fork.
    /// @param byte_size Size in bytes.
    /// @param file_id Catalog node id of the file.
    /// @param utf8_name UTF-8 name.
    /// @param out_fork Fork data written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t allocate_attr_fork(std::uint32_t byte_size, std::uint32_t file_id,
                                                  const char* utf8_name, fork_data& out_fork);
    /// @brief Map an attribute-fork offset to an allocation block.
    /// @param fork Fork data.
    /// @param file_id Catalog node id of the file.
    /// @param utf8_name UTF-8 name.
    /// @param logical_block Logical block number.
    /// @param out_abn Allocation block written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t resolve_attr_abn(const fork_data& fork, std::uint32_t file_id,
                                                const char* utf8_name, std::uint32_t logical_block,
                                                std::uint32_t& out_abn);
    /// @brief Read bytes from an attribute fork.
    /// @param fork Fork data.
    /// @param file_id Catalog node id of the file.
    /// @param utf8_name UTF-8 name.
    /// @param buf Byte buffer.
    /// @param len Number of bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t read_attr_fork(const fork_data& fork, std::uint32_t file_id,
                                              const char* utf8_name, std::uint8_t* buf,
                                              std::uint32_t len);
    /// @brief Write bytes into an attribute fork.
    /// @param fork Fork data.
    /// @param file_id Catalog node id of the file.
    /// @param utf8_name UTF-8 name.
    /// @param buf Byte buffer.
    /// @param len Number of bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write_attr_fork(fork_data& fork, std::uint32_t file_id,
                                               const char* utf8_name, const std::uint8_t* buf,
                                               std::uint32_t len);
    /// @brief Free the blocks of an attribute fork.
    /// @param file_id Catalog node id of the file.
    /// @param utf8_name UTF-8 name.
    /// @param fork Fork data.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t free_attr_fork(std::uint32_t file_id, const char* utf8_name,
                                              const fork_data& fork);
    /// @brief Load the decmpfs attribute for an open file.
    /// @param slot Record slot.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t load_decmpfs_into_slot(open_slot& slot);
    /// @brief Split a path into its parent and final component.
    /// @param path Absolute path.
    /// @param parent Parent path written on success.
    /// @param name_out Name written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t parent_and_name(const char* path, std::uint32_t& parent,
                                               char* name_out);
    /// @brief Find the open-file slot for a handle.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t find_open_slot();
    /// @brief Handle slot for.
    /// @param handle Open handle.
    /// @return The open slot, or nullptr when the handle is not open.
    open_slot* slot_for_handle(std::int32_t handle);
    /// @brief Report whether file open.
    /// @param cnid Catalog node id.
    /// @param parent_cnid Parent directory catalog node id.
    /// @param name File or attribute name.
    /// @return True when it is file open.
    [[nodiscard]] bool is_file_open(std::uint32_t cnid, std::uint32_t parent_cnid,
                                    const char* name) const;
    /// @brief Report whether a rename would make a directory its own descendant.
    /// @param moving_cnid Catalog node id being moved.
    /// @param new_parent New parent directory.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t rename_would_cycle(std::uint32_t moving_cnid,
                                                  std::uint32_t new_parent);
    /// @brief Create the private directory used by hard links.
    /// @param out_cnid Catalog node id written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t ensure_private_data_folder(std::uint32_t& out_cnid);
    /// @brief Look up indirect node.
    /// @param link_ref Hard link reference.
    /// @param out Result written on success.
    /// @param private_cnid Private directory catalog node id.
    /// @param inode_name_out Indirect node name written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t lookup_indirect_node(std::uint32_t link_ref,
                                                    catalog_lookup_result& out,
                                                    std::uint32_t& private_cnid,
                                                    char* inode_name_out);
    /// @brief Create the catalog records for a hard link.
    /// @param out Result written on success.
    /// @param file_id Catalog node id of the file.
    /// @param link_ref Hard link reference.
    /// @param create_date Creation date.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t make_hard_link_record(catalog_file_record& out,
                                                     std::uint32_t file_id, std::uint32_t link_ref,
                                                     std::uint32_t create_date);
    /// @brief Write bytes into the target of a hard link.
    /// @param parent Parent directory.
    /// @param name File or attribute name.
    /// @param cnid Catalog node id.
    /// @param target Symbolic link target.
    /// @param target_len Target length in bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write_target_fork(std::uint32_t parent, const char* name,
                                                 std::uint32_t cnid, const char* target,
                                                 std::uint32_t target_len);
    /// @brief Load the file record at a path.
    /// @param path Absolute path.
    /// @param parent Parent directory.
    /// @param name_out Name written on success.
    /// @param fr File record.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t load_file_at_path(const char* path, std::uint32_t& parent,
                                                 char* name_out, catalog_file_record& fr);
    /// @brief Follow a hard link to its target file.
    /// @param link_fr Link file record.
    /// @param inode_fr Indirect node file record.
    /// @param inode_parent Parent of the indirect node.
    /// @param inode_name_out Indirect node name written on success.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t resolve_hard_link_target(const catalog_file_record& link_fr,
                                                        catalog_file_record& inode_fr,
                                                        std::uint32_t& inode_parent,
                                                        char* inode_name_out);
    /// @brief Update mode or owner at a path.
    /// @param path Absolute path.
    /// @param set_mode True to update the mode.
    /// @param mode Permission bits.
    /// @param set_owner True to update the owner.
    /// @param uid User id.
    /// @param gid Group id.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t update_permissions_at_path(const char* path, bool set_mode,
                                                          std::uint16_t mode, bool set_owner,
                                                          std::uint32_t uid, std::uint32_t gid);

    block_device* m_dev = nullptr;
    hfsplus_arena* m_arena = nullptr;
    block_io m_io{};
    volume_header m_vh{};
    bool m_mounted = false;
    bool m_read_only = false;
    std::uint32_t m_metadata_zone_end = 0;

    allocation_bitmap m_alloc{};
    b_tree m_catalog_tree{};
    b_tree m_extents_tree{};
    b_tree m_attributes_tree{};
    catalog m_catalog{};
    attributes m_attributes{};
    journal m_journal{};
    extent_map m_extent_map{};

    std::array<std::uint8_t, k_max_node_size> m_catalog_node_buf{};
    std::array<std::uint8_t, k_max_node_size> m_extents_node_buf{};
    std::array<std::uint8_t, k_max_node_size> m_attributes_node_buf{};
    std::array<std::uint8_t, k_journal_staging_size> m_journal_staging{};
    std::array<open_slot, k_max_open_files> m_open_files{};
    std::array<dir_slot, k_max_open_dirs> m_open_dirs{};
    std::array<std::uint8_t, k_max_allocation_block_size> m_block_scratch{};
    std::int32_t m_decmpfs_owner = -1;
    fork_data m_hot_files_fork{};
    std::uint32_t m_hot_files_cnid = 0;
    bool m_hot_files_bound = false;
};

} // namespace atlas::hfsplus
