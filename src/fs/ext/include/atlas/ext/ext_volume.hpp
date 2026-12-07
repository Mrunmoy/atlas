// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file ext_volume.hpp
/// @brief Caller-owned, zero-allocation native ext2/ext4 filesystem backend.

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/error.hpp"
#include "atlas/core/result.hpp"
#include "atlas/ext/ext_types.hpp"
#include "atlas/fs/backend.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace atlas::ext
{

/// Caller-owned scratch workspace for ext_volume (zero heap allocation).
struct ext_arena
{
    static constexpr std::size_t k_max_block_size = 4096U;
    static constexpr std::size_t k_max_open_files = 8U;
    static constexpr std::size_t k_max_open_dirs = 4U;
    static constexpr std::size_t k_max_jbd2_revokes = 256U;
    static constexpr std::size_t k_max_jbd2_tx_blocks = 24U;

    alignas(8) std::array<uint8_t, k_max_block_size> data_block{};
    alignas(8) std::array<uint8_t, k_max_block_size> meta_block{};
    alignas(8) std::array<uint8_t, k_max_block_size> bitmap_block{};
    alignas(8) std::array<uint8_t, k_max_block_size> indirect_1{};
    alignas(8) std::array<uint8_t, k_max_block_size> indirect_2{};
    alignas(8) std::array<uint8_t, k_max_block_size> indirect_3{};
    alignas(8) std::array<uint8_t, k_max_block_size> dir_block{};
    alignas(8) std::array<uint8_t, k_superblock_size> superblock_buf{};
    std::array<jbd2_revoke_entry, k_max_jbd2_revokes> jbd2_revokes{};

    // Bounded JBD2 write-transaction staging workspace (zero heap allocation)
    alignas(8) std::array<uint8_t, k_max_block_size> jbd2_scratch{};
    std::array<uint64_t, k_max_jbd2_tx_blocks> jbd2_tx_fs_blocks{};
    alignas(8) std::array<std::array<uint8_t, k_max_block_size>, k_max_jbd2_tx_blocks> jbd2_tx_data{};
};

/// Native ext2/ext4 (RW extents, 64-bit BGD, CRC32c, JBD2 journaled writes & replay) backend.
class ext_volume final : public fs::filesystem_backend
{
public:
    ext_volume(block::block_device& dev, ext_arena& arena) noexcept;
    ext_volume(const ext_volume&) = delete;
    ext_volume& operator=(const ext_volume&) = delete;

    ~ext_volume() noexcept;

    [[nodiscard]] fs::backend_capabilities capabilities() const noexcept override;

    [[nodiscard]] core::error mount(bool read_only = false) noexcept override;
    [[nodiscard]] core::error unmount() noexcept override;
    [[nodiscard]] bool is_mounted() const noexcept override;

    [[nodiscard]] core::error format(partition::destructive_authorization auth) noexcept override;
    [[nodiscard]] core::error format_ext4(partition::destructive_authorization auth,
                                          bool enable_journal = false) noexcept;

    [[nodiscard]] core::result<fs::space_info> statvfs() noexcept override;
    [[nodiscard]] core::result<fs::file_status> stat(std::string_view path) noexcept override;

    [[nodiscard]] core::result<fs::backend_handle> open(std::string_view path,
                                                        fs::open_flags flags) noexcept override;
    [[nodiscard]] core::error close(fs::backend_handle h) noexcept override;
    [[nodiscard]] core::result<std::size_t> read(fs::backend_handle h,
                                                 std::span<uint8_t> out) noexcept override;
    [[nodiscard]] core::result<std::size_t> write(fs::backend_handle h,
                                                  std::span<const uint8_t> data) noexcept override;
    [[nodiscard]] core::result<uint64_t> seek(fs::backend_handle h,
                                              int64_t offset,
                                              fs::seek_origin origin) noexcept override;
    [[nodiscard]] core::result<uint64_t> tell(fs::backend_handle h) noexcept override;
    [[nodiscard]] core::error truncate(fs::backend_handle h, uint64_t new_size) noexcept override;
    [[nodiscard]] core::error sync_file(fs::backend_handle h) noexcept override;
    [[nodiscard]] core::error sync_volume() noexcept override;

    [[nodiscard]] core::error mkdir(std::string_view path) noexcept override;
    [[nodiscard]] core::error rmdir(std::string_view path) noexcept override;
    [[nodiscard]] core::error unlink(std::string_view path) noexcept override;
    [[nodiscard]] core::error rename(std::string_view old_path,
                                     std::string_view new_path) noexcept override;

    [[nodiscard]] core::result<fs::backend_handle> opendir(std::string_view path) noexcept override;
    [[nodiscard]] core::result<bool> readdir(fs::backend_handle dir_h,
                                             fs::dir_entry& out) noexcept override;
    [[nodiscard]] core::error closedir(fs::backend_handle dir_h) noexcept override;

    [[nodiscard]] core::result<uint64_t> file_id(fs::backend_handle h) noexcept override;

    [[nodiscard]] core::error symlink(std::string_view target,
                                      std::string_view link_path) noexcept override;
    [[nodiscard]] core::result<std::size_t> readlink(std::string_view path,
                                                     std::span<char> out) noexcept override;
    [[nodiscard]] core::error link(std::string_view existing_path,
                                   std::string_view new_path) noexcept override;

    // ── Diagnostic / inspection accessors ────────────────────────────────────

    [[nodiscard]] const superblock& get_superblock() const noexcept { return m_sb; }
    [[nodiscard]] const jbd2_superblock& journal_status() const noexcept { return m_journal; }
    [[nodiscard]] uint32_t block_group_count() const noexcept { return m_group_count; }
    [[nodiscard]] bool is_read_only() const noexcept { return m_read_only; }

private:
    struct file_handle
    {
        bool in_use{false};
        uint32_t inode_num{0U};
        fs::open_flags flags{fs::open_flags::none};
        uint64_t position{0U};
    };

    struct dir_handle
    {
        bool in_use{false};
        uint32_t inode_num{0U};
        uint64_t byte_offset{0U};
    };

    // ── Low-level block & superblock I/O ─────────────────────────────────────

    [[nodiscard]] core::error format_impl(partition::destructive_authorization auth,
                                          bool ext4_mode,
                                          bool enable_journal = false) noexcept;
    [[nodiscard]] core::error read_bytes_raw(uint64_t byte_offset,
                                             std::span<uint8_t> out) noexcept;
    [[nodiscard]] core::error write_bytes_raw(uint64_t byte_offset,
                                              std::span<const uint8_t> data) noexcept;
    [[nodiscard]] core::error read_block_raw(uint64_t block_num, std::span<uint8_t> out) noexcept;
    [[nodiscard]] core::error write_block_raw(uint64_t block_num,
                                              std::span<const uint8_t> data) noexcept;
    [[nodiscard]] core::error zero_block_raw(uint64_t block_num) noexcept;
    [[nodiscard]] core::error read_block(uint64_t block_num, std::span<uint8_t> out) noexcept;
    [[nodiscard]] core::error write_block(uint64_t block_num,
                                          std::span<const uint8_t> data) noexcept;
    [[nodiscard]] core::error zero_block(uint64_t block_num) noexcept;
    [[nodiscard]] core::error flush_superblock() noexcept;
    [[nodiscard]] core::error validate_backup_superblock() noexcept;
    [[nodiscard]] core::error inspect_journal() noexcept;
    [[nodiscard]] core::error replay_journal() noexcept;

    // ── JBD2 write transactions ──────────────────────────────────────────────

    [[nodiscard]] bool jbd2_journaling_active() const noexcept;
    [[nodiscard]] core::error jbd2_begin_tx() noexcept;
    [[nodiscard]] core::error jbd2_journal_block(uint64_t fs_block, const uint8_t* data) noexcept;
    [[nodiscard]] core::error jbd2_commit_tx() noexcept;
    [[nodiscard]] core::error jbd2_checkpoint_and_reset() noexcept;
    void jbd2_abort_tx() noexcept;
    [[nodiscard]] core::error jbd2_commit_and_checkpoint() noexcept;

    struct jbd2_tx_guard
    {
        ext_volume& vol;
        bool active{false};

        explicit jbd2_tx_guard(ext_volume& v) noexcept
            : vol(v)
        {
        }
        jbd2_tx_guard(const jbd2_tx_guard&) = delete;
        jbd2_tx_guard& operator=(const jbd2_tx_guard&) = delete;

        ~jbd2_tx_guard() noexcept
        {
            if (active)
            {
                vol.jbd2_abort_tx();
            }
        }

        [[nodiscard]] core::error begin() noexcept
        {
            if (!vol.jbd2_journaling_active())
            {
                return core::error::ok;
            }
            const core::error err = vol.jbd2_begin_tx();
            if (err == core::error::ok)
            {
                active = true;
            }
            return err;
        }

        [[nodiscard]] core::error commit() noexcept
        {
            if (!active)
            {
                return core::error::ok;
            }
            active = false;
            return vol.jbd2_commit_and_checkpoint();
        }
    };

    // ── Block group descriptors & bitmaps ────────────────────────────────────

    [[nodiscard]] core::error read_bgd(uint32_t group, block_group_desc& out) noexcept;
    [[nodiscard]] core::error write_bgd(uint32_t group, const block_group_desc& bgd) noexcept;

    [[nodiscard]] core::error alloc_block(uint32_t preferred_group, uint32_t& out_block) noexcept;
    [[nodiscard]] core::error free_block(uint32_t block_num) noexcept;
    [[nodiscard]] core::error alloc_inode(uint32_t preferred_group,
                                          bool is_dir,
                                          uint32_t& out_ino) noexcept;
    [[nodiscard]] core::error free_inode(uint32_t ino, bool is_dir) noexcept;

    // ── Inode I/O & block mapping ────────────────────────────────────────────

    void init_new_inode(inode& ino, uint16_t mode, bool use_extents) const noexcept;
    [[nodiscard]] uint16_t extent_leaf_max_entries() const noexcept;

    [[nodiscard]] core::error read_inode(uint32_t ino, inode& out) noexcept;
    [[nodiscard]] core::error write_inode(uint32_t ino,
                                          const inode& ino_data,
                                          bool clear_extra = false) noexcept;

    [[nodiscard]] core::error map_extent_block(const inode& ino,
                                               uint32_t lblock,
                                               uint64_t& out_phys) noexcept;
    [[nodiscard]] core::error map_indirect_block(const inode& ino,
                                                 uint32_t lblock,
                                                 uint64_t& out_phys) noexcept;
    [[nodiscard]] core::error map_block(const inode& ino,
                                        uint32_t lblock,
                                        uint64_t& out_phys) noexcept;
    [[nodiscard]] core::error extent_get_or_alloc_block(uint32_t ino_num,
                                                        inode& ino,
                                                        uint32_t lblock,
                                                        uint32_t& out_phys) noexcept;
    [[nodiscard]] core::error get_or_alloc_block(uint32_t ino_num,
                                                 inode& ino,
                                                 uint32_t lblock,
                                                 uint32_t& out_phys) noexcept;
    [[nodiscard]] core::error free_extent_node(uint32_t ino_num,
                                               const inode& ino,
                                               uint64_t node_blk,
                                               uint16_t expected_depth,
                                               uint32_t first_lblock,
                                               uint32_t& freed_512_sectors,
                                               bool& node_emptied) noexcept;
    [[nodiscard]] core::error free_extent_blocks_from(uint32_t ino_num,
                                                      inode& ino,
                                                      uint32_t first_lblock) noexcept;
    [[nodiscard]] core::error free_inode_blocks_from(uint32_t ino_num,
                                                     inode& ino,
                                                     uint32_t first_lblock) noexcept;
    [[nodiscard]] core::error free_indirect_tree(uint32_t block_num,
                                                 uint32_t level,
                                                 uint32_t first_idx_to_free,
                                                 uint32_t& freed_512_sectors,
                                                 bool& tree_emptied) noexcept;

    // ── Directory & path operations ──────────────────────────────────────────

    [[nodiscard]] core::error dir_lookup(const inode& dir_ino,
                                         std::string_view name,
                                         uint32_t& out_ino,
                                         uint8_t* out_ft = nullptr) noexcept;
    [[nodiscard]] core::error dir_add_entry(uint32_t dir_ino_num,
                                            inode& dir_ino,
                                            std::string_view name,
                                            uint32_t target_ino,
                                            uint8_t file_type) noexcept;
    [[nodiscard]] core::error dir_remove_entry(uint32_t dir_ino_num,
                                               inode& dir_ino,
                                               std::string_view name,
                                               uint32_t* out_removed_ino = nullptr) noexcept;
    [[nodiscard]] core::error dir_update_entry_inode(uint32_t dir_ino_num,
                                                     const inode& dir_ino,
                                                     std::string_view name,
                                                     uint32_t new_ino,
                                                     uint8_t new_ft) noexcept;
    [[nodiscard]] core::error is_dir_empty(const inode& dir_ino, bool& empty) noexcept;

    [[nodiscard]] core::error resolve_path(std::string_view path,
                                           uint32_t& out_ino,
                                           bool follow_final_symlink,
                                           uint32_t symlink_depth = 0U) noexcept;
    [[nodiscard]] core::error resolve_parent(std::string_view path,
                                             uint32_t& out_parent_ino,
                                             std::string_view& out_leaf) noexcept;
    [[nodiscard]] core::error read_symlink_target(const inode& ino,
                                                  std::span<char> out,
                                                  std::size_t& out_len) noexcept;
    [[nodiscard]] bool is_inode_open(uint32_t ino_num) const noexcept;
    [[nodiscard]] core::error destroy_inode_if_unlinked(uint32_t ino_num, inode& ino) noexcept;
    [[nodiscard]] core::error truncate_inode(uint32_t ino_num,
                                             inode& ino,
                                             uint64_t new_size) noexcept;

    // ── Member state ─────────────────────────────────────────────────────────

    block::block_device& m_dev;
    ext_arena& m_arena;

    bool m_mounted{false};
    bool m_read_only{false};
    uint32_t m_sector_size{512U};
    uint32_t m_block_size{1024U};
    uint32_t m_sectors_per_block{2U};
    uint32_t m_group_count{0U};
    uint32_t m_gdt_start_block{0U};
    uint32_t m_csum_seed{0U};
    uint32_t m_ptrs_per_block{256U};

    superblock m_sb{};
    jbd2_superblock m_journal{};
    inode m_journal_ino{};

    bool m_tx_active{false};
    bool m_tx_committed{false};
    std::size_t m_tx_count{0U};
    superblock m_tx_saved_sb{};

    std::array<file_handle, ext_arena::k_max_open_files> m_files{};
    std::array<dir_handle, ext_arena::k_max_open_dirs> m_dirs{};
};

} // namespace atlas::ext
