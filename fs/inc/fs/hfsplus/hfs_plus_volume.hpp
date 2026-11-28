// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// HFS+ volume facade: format, mount, file CRUD via VolumeOps adapter.
// All state in static arrays; no heap.

#include "fs/hfsplus/allocation.hpp"
#include "fs/hfsplus/attributes.hpp"
#include "fs/hfsplus/b_tree.hpp"
#include "fs/hfsplus/block_io.hpp"
#include "fs/hfsplus/catalog.hpp"
#include "fs/hfsplus/decmpfs.hpp"
#include "fs/hfsplus/extents.hpp"
#include "fs/hfsplus/journal.hpp"
#include "fs/hfsplus/on_disk.hpp"
#include "fs/types.hpp"

#include <array>
#include <cstdint>

namespace fs
{
namespace hfsplus
{
static constexpr std::uint32_t k_min_volume_bytes = 768 * 1024;
static constexpr std::uint32_t k_format_catalog_nodes = 128;
static constexpr std::uint32_t k_format_extents_nodes = 16;
static constexpr std::uint32_t k_format_attributes_nodes = 16;
// Sized so kMaxJournalEntries (journal.hpp) data blocks plus the Apple
// jhdr+blhdr overhead fit inside this many reserved 4 KiB blocks. A
// transaction bootstrapping the attributes B-tree for the very first
// xattr on a volume (e.g. the first hard link ever created) can log
// up to 32 blocks; keep headroom above that.
static constexpr std::uint32_t k_format_journal_blocks = 40;
static constexpr std::uint32_t k_format_hot_files_nodes = 2;

// macOS shows this in Finder and it is the nodeName of the root catalog
// record; TN1150 requires a non-empty root name.
static constexpr const char* k_default_volume_name = "Elysium";

struct open_slot
{
    bool in_use = false;
    std::uint32_t cnid = 0;
    std::uint32_t parent_cnid = 0;
    std::array<char, k_max_path_len> name{};
    // Selected fork for read/write/seek/trunc; companion is the other.
    fork_data fork{};
    fork_data companion_fork{};
    bool resource_fork = false;
    bool hard_link = false;
    // When hardLink, forks live on the indirect node under dataParent/dataName.
    std::uint32_t data_parent_cnid = 0;
    std::array<char, k_max_path_len> data_name{};
    std::uint64_t position = 0;
    std::uint32_t flags = 0;
    bool dirty = false;
    // Set when any successful read occurs; close may refresh accessDate.
    bool accessed = false;
    // When true, data-fork reads come from m_decmpfsCache (shared volume buffer).
    bool compressed = false;
    std::uint32_t compressed_size = 0;
};

struct dir_slot
{
    bool in_use = false;
    catalog_dir_cursor cursor{};
};

class hfs_plus_volume
{
public:
    [[nodiscard]] std::int32_t bind(block_device* dev);
    // caseSensitive=true formats HFSX (HX / binary keyCompareType).
    // journaled=true (default) writes Apple JournalInfoBlock + empty JNLx.
    // embedByteOffset>0 places the HFS+ volume after a classic HFS wrapper MDB.
    [[nodiscard]] std::int32_t format(bool case_sensitive = false, bool journaled = true,
                                      std::uint64_t embed_byte_offset = 0);
    // Format with a classic HFS wrapper (MDB at byte 1024, HFS+ at 4096).
    [[nodiscard]] std::int32_t format_wrapped(bool case_sensitive = false, bool journaled = true);
    [[nodiscard]] std::int32_t mount();
    [[nodiscard]] std::int32_t unmount();

    [[nodiscard]] std::int32_t open(const char* path, std::uint32_t flags);
    [[nodiscard]] std::int32_t close(std::int32_t handle);
    [[nodiscard]] std::int32_t read(std::int32_t handle, std::uint8_t* buf, std::uint32_t count);
    [[nodiscard]] std::int32_t write(std::int32_t handle, const std::uint8_t* buf,
                                     std::uint32_t count);
    [[nodiscard]] std::int32_t seek(std::int32_t handle, std::int32_t offset, std::uint32_t whence);
    [[nodiscard]] std::int32_t stat(const char* path, file_stat& out);
    [[nodiscard]] std::int32_t mkdir(const char* path);
    [[nodiscard]] std::int32_t remove(const char* path);
    [[nodiscard]] std::int32_t rename(const char* old_path, const char* new_path);
    [[nodiscard]] std::int32_t free_space(std::uint32_t& free_bytes);

    [[nodiscard]] std::int32_t opendir(const char* path);
    [[nodiscard]] std::int32_t readdir(std::int32_t dir_handle, dir_ent& out);
    [[nodiscard]] std::int32_t closedir(std::int32_t dir_handle);

    // Extended attributes (Attributes File). Size-query: bufSize==0.
    // listxattr/getxattr return byte count (>=0) or negative error.
    [[nodiscard]] std::int32_t listxattr(const char* path, char* buf, std::uint32_t buf_size);
    [[nodiscard]] std::int32_t getxattr(const char* path, const char* name, std::uint8_t* buf,
                                        std::uint32_t buf_size);
    [[nodiscard]] std::int32_t setxattr(const char* path, const char* name, const std::uint8_t* buf,
                                        std::uint32_t buf_size);
    [[nodiscard]] std::int32_t removexattr(const char* path, const char* name);

    // ACL blob stored as com.apple.system.Security (opaque round-trip).
    [[nodiscard]] std::int32_t set_acl_blob(const char* path, const std::uint8_t* buf,
                                          std::uint32_t buf_size);
    [[nodiscard]] std::int32_t get_acl_blob(const char* path, std::uint8_t* buf,
                                          std::uint32_t buf_size);

    // Symlink: target UTF-8 in data fork; open follows one absolute same-volume hop.
    [[nodiscard]] std::int32_t symlink(const char* target, const char* link_path);
    // Returns bytes written (excl. NUL) or needed size when bufSize==0.
    [[nodiscard]] std::int32_t readlink(const char* path, char* buf, std::uint32_t buf_size);
    [[nodiscard]] std::int32_t link(const char* existing_path, const char* new_path);
    [[nodiscard]] std::int32_t chmod(const char* path, std::uint16_t mode);
    [[nodiscard]] std::int32_t chown(const char* path, std::uint32_t uid, std::uint32_t gid);

    // Mark an allocation block as bad (TN1150 bad-block file / CNID 5).
    // Sets kAttrSparedBlocks, allocates the ABN, and records an overflow extent.
    [[nodiscard]] std::int32_t spare_block(std::uint32_t abn);

    // TN1150 consistency checks (see fsck.cpp). Returns kFsOk when clean.
    [[nodiscard]] std::int32_t check(std::uint32_t& error_count);

    // Volume name as stored in the root catalog thread record.
    [[nodiscard]] std::int32_t volume_name(char* out, std::uint32_t out_max);

    [[nodiscard]] bool is_read_only() const
    {
        return m_read_only;
    }

    // First ABN past format-time metadata forks (allocation/catalog/etc.).
    std::uint32_t first_user_abn() const;

    // End of the reserved metadata zone (nextAllocation hint for user data).
    std::uint32_t metadata_zone_end() const
    {
        return m_metadata_zone_end;
    }

    journal& get_journal()
    {
        return m_journal;
    }

    catalog& get_catalog()
    {
        return m_catalog;
    }

    allocation_bitmap& allocation()
    {
        return m_alloc;
    }

    extent_map& get_extent_map()
    {
        return m_extent_map;
    }

    b_tree& extents_tree()
    {
        return m_extents_tree;
    }

    attributes& get_attributes()
    {
        return m_attributes;
    }

    // TN1150 Hot Files: record a file access (thread + temperature keys).
    [[nodiscard]] std::int32_t record_hot_file_access(std::uint32_t cnid, std::uint8_t fork_type);

    b_tree& attributes_tree()
    {
        return m_attributes_tree;
    }

    [[nodiscard]] bool is_mounted() const
    {
        return m_mounted;
    }

    block_io& get_block_io()
    {
        return m_io;
    }

    volume_header& get_volume_header()
    {
        return m_vh;
    }

private:
    [[nodiscard]] std::int32_t read_volume_header();
    [[nodiscard]] std::int32_t write_volume_header();
    [[nodiscard]] std::int32_t write_alternate_volume_header();
    [[nodiscard]] std::int32_t init_modules();
    [[nodiscard]] std::int32_t bind_journal();
    [[nodiscard]] std::int32_t set_clean_flag(bool clean);
    [[nodiscard]] std::int32_t detect_and_unwrap_hfs_wrapper();
    [[nodiscard]] std::int32_t allocate_catalog_id(std::uint32_t& out_id);
    [[nodiscard]] std::int32_t allocate_blocks(std::uint32_t count, std::uint32_t hint,
                                              std::uint32_t& start);
    void refresh_metadata_zone_end();
    [[nodiscard]] std::int32_t free_inline_fork_extents(const fork_data& fork);
    [[nodiscard]] std::int32_t free_fork_extents(std::uint32_t cnid, std::uint8_t fork_type,
                                               const fork_data& fork);
    [[nodiscard]] std::int32_t grow_fork(fork_data& fork, std::uint32_t cnid, std::uint8_t fork_type,
                                        std::uint64_t new_logical_size);
    [[nodiscard]] std::int32_t extend_b_tree_fork(fork_data& fork, std::uint32_t cnid,
                                               std::uint32_t add_nodes, std::uint16_t node_size);
    [[nodiscard]] static std::int32_t extend_catalog_handler(void* ctx, std::uint32_t add_nodes);
    [[nodiscard]] static std::int32_t extend_extents_handler(void* ctx, std::uint32_t add_nodes);
    [[nodiscard]] static std::int32_t extend_attributes_handler(void* ctx, std::uint32_t add_nodes);
    [[nodiscard]] std::int32_t persist_volume_header_at(std::uint64_t byte_offset);
    [[nodiscard]] std::int32_t resolve_xattr_cnid(const char* path, std::uint32_t& out_cnid);
    [[nodiscard]] std::int32_t allocate_attr_fork(std::uint32_t byte_size, std::uint32_t file_id,
                                                const char* utf8_name, fork_data& out_fork);
    [[nodiscard]] std::int32_t resolve_attr_abn(const fork_data& fork, std::uint32_t file_id,
                                              const char* utf8_name, std::uint32_t logical_block,
                                              std::uint32_t& out_abn);
    [[nodiscard]] std::int32_t read_attr_fork(const fork_data& fork, std::uint32_t file_id,
                                            const char* utf8_name, std::uint8_t* buf,
                                            std::uint32_t len);
    [[nodiscard]] std::int32_t write_attr_fork(fork_data& fork, std::uint32_t file_id,
                                             const char* utf8_name, const std::uint8_t* buf,
                                             std::uint32_t len);
    [[nodiscard]] std::int32_t free_attr_fork(std::uint32_t file_id, const char* utf8_name,
                                            const fork_data& fork);
    [[nodiscard]] std::int32_t load_decmpfs_into_slot(open_slot& slot);
    [[nodiscard]] std::int32_t parent_and_name(const char* path, std::uint32_t& parent,
                                             char* name_out);
    [[nodiscard]] std::int32_t find_open_slot();
    open_slot* slot_for_handle(std::int32_t handle);
    [[nodiscard]] bool is_file_open(std::uint32_t cnid, std::uint32_t parent_cnid,
                                  const char* name) const;
    [[nodiscard]] std::int32_t rename_would_cycle(std::uint32_t moving_cnid, std::uint32_t new_parent);
    [[nodiscard]] std::int32_t ensure_private_data_folder(std::uint32_t& out_cnid);
    [[nodiscard]] std::int32_t lookup_indirect_node(std::uint32_t link_ref, catalog_lookup_result& out,
                                                  std::uint32_t& private_cnid, char* inode_name_out);
    [[nodiscard]] std::int32_t make_hard_link_record(catalog_file_record& out, std::uint32_t file_id,
                                                  std::uint32_t link_ref, std::uint32_t create_date);
    [[nodiscard]] std::int32_t write_target_fork(std::uint32_t parent, const char* name,
                                               std::uint32_t cnid, const char* target,
                                               std::uint32_t target_len);
    [[nodiscard]] std::int32_t load_file_at_path(const char* path, std::uint32_t& parent,
                                              char* name_out, catalog_file_record& fr);
    [[nodiscard]] std::int32_t resolve_hard_link_target(const catalog_file_record& link_fr,
                                                     catalog_file_record& inode_fr,
                                                     std::uint32_t& inode_parent,
                                                     char* inode_name_out);
    [[nodiscard]] std::int32_t update_permissions_at_path(const char* path, bool set_mode,
                                                       std::uint16_t mode, bool set_owner,
                                                       std::uint32_t uid, std::uint32_t gid);

    block_device* m_dev = nullptr;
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

} // namespace hfsplus
} // namespace fs
