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
/// Callers may instantiate smaller (e.g. <8U, 64U> for MCU) or larger (e.g. <64U, 512U>)
/// bounded JBD2 staging and revoke capacities.
template <std::size_t MaxTxBlocks = 24U, std::size_t MaxRevokes = 256U>
struct ext_arena_storage
{
    static constexpr std::size_t k_max_block_size = 4096U;
    static constexpr std::size_t k_max_open_files = 8U;
    static constexpr std::size_t k_max_open_dirs = 4U;
    static constexpr std::size_t k_min_jbd2_tx_blocks = 8U;
    static constexpr std::size_t k_max_jbd2_revokes = MaxRevokes;
    static constexpr std::size_t k_max_jbd2_tx_blocks = MaxTxBlocks;

    static_assert(MaxTxBlocks >= k_min_jbd2_tx_blocks,
                  "ext_arena_storage requires at least 8 JBD2 transaction staging blocks");
    static_assert(MaxRevokes >= 1U, "ext_arena_storage requires at least 1 JBD2 revoke entry");

    alignas(8) std::array<uint8_t, k_max_block_size> data_block{};
    alignas(8) std::array<uint8_t, k_max_block_size> meta_block{};
    alignas(8) std::array<uint8_t, k_max_block_size> bitmap_block{};
    alignas(8) std::array<uint8_t, k_max_block_size> indirect_1{};
    alignas(8) std::array<uint8_t, k_max_block_size> indirect_2{};
    alignas(8) std::array<uint8_t, k_max_block_size> indirect_3{};
    alignas(8) std::array<uint8_t, k_max_block_size> dir_block{};
    alignas(8) std::array<uint8_t, k_max_block_size> htree_block{};
    alignas(8) std::array<uint8_t, k_superblock_size> superblock_buf{};
    std::array<jbd2_revoke_entry, MaxRevokes> jbd2_revokes{};

    // Bounded JBD2 write-transaction staging workspace (zero heap allocation)
    alignas(8) std::array<uint8_t, k_max_block_size> jbd2_scratch{};
    std::array<uint64_t, MaxTxBlocks> jbd2_tx_fs_blocks{};
    alignas(8) std::array<std::array<uint8_t, k_max_block_size>, MaxTxBlocks> jbd2_tx_data{};
};

/// Default caller-owned scratch workspace (24-block JBD2 tx staging, 256 revoke entries).
using ext_arena = ext_arena_storage<>;

/// Non-owning view over any caller-owned ext_arena_storage<MaxTxBlocks, MaxRevokes>.
struct ext_arena_view
{
    static constexpr std::size_t k_max_block_size = ext_arena::k_max_block_size;
    static constexpr std::size_t k_min_jbd2_tx_blocks = ext_arena::k_min_jbd2_tx_blocks;
    using block_buffer = std::array<uint8_t, k_max_block_size>;

    std::span<uint8_t, k_max_block_size> data_block;
    std::span<uint8_t, k_max_block_size> meta_block;
    std::span<uint8_t, k_max_block_size> bitmap_block;
    std::span<uint8_t, k_max_block_size> indirect_1;
    std::span<uint8_t, k_max_block_size> indirect_2;
    std::span<uint8_t, k_max_block_size> indirect_3;
    std::span<uint8_t, k_max_block_size> dir_block;
    std::span<uint8_t, k_max_block_size> htree_block;
    std::span<uint8_t, k_superblock_size> superblock_buf;
    std::span<uint8_t, k_max_block_size> jbd2_scratch;
    std::span<jbd2_revoke_entry> jbd2_revokes;
    std::span<uint64_t> jbd2_tx_fs_blocks;
    std::span<block_buffer> jbd2_tx_data;

    template <std::size_t MaxTxBlocks, std::size_t MaxRevokes>
    // NOLINTNEXTLINE(google-explicit-constructor)
    constexpr ext_arena_view(ext_arena_storage<MaxTxBlocks, MaxRevokes>& storage) noexcept
        : data_block(storage.data_block)
        , meta_block(storage.meta_block)
        , bitmap_block(storage.bitmap_block)
        , indirect_1(storage.indirect_1)
        , indirect_2(storage.indirect_2)
        , indirect_3(storage.indirect_3)
        , dir_block(storage.dir_block)
        , htree_block(storage.htree_block)
        , superblock_buf(storage.superblock_buf)
        , jbd2_scratch(storage.jbd2_scratch)
        , jbd2_revokes(storage.jbd2_revokes)
        , jbd2_tx_fs_blocks(storage.jbd2_tx_fs_blocks)
        , jbd2_tx_data(storage.jbd2_tx_data)
    {
    }
};

/// Native ext2/ext4 (RW extents, 64-bit BGD, CRC32c, HTree, JBD2 journaled writes & replay)
/// backend.
class ext_volume final : public fs::filesystem_backend
{
public:
    ext_volume(block::block_device& dev, ext_arena_view arena) noexcept;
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
    [[nodiscard]] core::result<uint64_t> seek(fs::backend_handle h, int64_t offset,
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

    // ── JBD2 compound transaction batching ──────────────────────────────────

    [[nodiscard]] core::error set_compound_batching(bool enabled) noexcept;
    [[nodiscard]] core::error begin_compound_tx() noexcept;
    [[nodiscard]] core::error commit_compound_tx() noexcept;
    [[nodiscard]] bool is_compound_batching() const noexcept
    {
        return m_compound_batching;
    }

    // ── Diagnostic / inspection accessors ────────────────────────────────────

    [[nodiscard]] const superblock& get_superblock() const noexcept
    {
        return m_sb;
    }
    [[nodiscard]] const jbd2_superblock& journal_status() const noexcept
    {
        return m_journal;
    }
    [[nodiscard]] uint32_t block_group_count() const noexcept
    {
        return m_group_count;
    }
    [[nodiscard]] bool is_read_only() const noexcept
    {
        return m_read_only;
    }
    [[nodiscard]] uint32_t journal_head() const noexcept
    {
        return m_j_head;
    }
    [[nodiscard]] uint32_t journal_tail() const noexcept
    {
        return m_j_tail;
    }
    [[nodiscard]] std::size_t tx_capacity() const noexcept;
    [[nodiscard]] std::size_t tx_flush_threshold() const noexcept;
    [[nodiscard]] std::size_t tx_staged_count() const noexcept
    {
        return m_tx_count;
    }
    [[nodiscard]] std::size_t revoke_capacity() const noexcept
    {
        return m_arena.jbd2_revokes.size();
    }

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

    [[nodiscard]] core::error format_impl(partition::destructive_authorization auth, bool ext4_mode,
                                          bool enable_journal = false) noexcept;
    [[nodiscard]] core::error read_bytes_raw(uint64_t byte_offset, std::span<uint8_t> out) noexcept;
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
    [[nodiscard]] uint32_t jbd2_wrap_next(uint32_t blk) const noexcept;
    [[nodiscard]] bool jbd2_needs_flush() const noexcept;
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
            if (vol.m_tx_active)
            {
                if (!vol.m_compound_batching)
                {
                    return core::error::busy;
                }
                if (vol.jbd2_needs_flush())
                {
                    const core::error ferr = vol.jbd2_commit_and_checkpoint();
                    if (ferr != core::error::ok)
                    {
                        return ferr;
                    }
                    const core::error berr = vol.jbd2_begin_tx();
                    if (berr != core::error::ok)
                    {
                        return berr;
                    }
                }
                active = true;
                return core::error::ok;
            }
            const core::error err = vol.jbd2_begin_tx();
            if (err == core::error::ok)
            {
                active = true;
            }
            return err;
        }

        [[nodiscard]] core::error commit(bool force_commit = false) noexcept
        {
            if (!active)
            {
                return core::error::ok;
            }
            active = false;
            if (!force_commit && vol.m_compound_batching && !vol.jbd2_needs_flush())
            {
                return core::error::ok;
            }
            return vol.jbd2_commit_and_checkpoint();
        }
    };

    // ── Block group descriptors & bitmaps ────────────────────────────────────

    [[nodiscard]] core::error read_bgd(uint32_t group, block_group_desc& out) noexcept;
    [[nodiscard]] core::error write_bgd(uint32_t group, const block_group_desc& bgd) noexcept;

    [[nodiscard]] core::error alloc_block(uint32_t preferred_group, uint32_t& out_block) noexcept;
    [[nodiscard]] core::error free_block(uint32_t block_num) noexcept;
    [[nodiscard]] core::error alloc_inode(uint32_t preferred_group, bool is_dir,
                                          uint32_t& out_ino) noexcept;
    [[nodiscard]] core::error free_inode(uint32_t ino, bool is_dir) noexcept;

    // ── Inode I/O & block mapping ────────────────────────────────────────────

    void init_new_inode(inode& ino, uint16_t mode, bool use_extents) const noexcept;
    [[nodiscard]] uint16_t extent_leaf_max_entries() const noexcept;

    [[nodiscard]] core::error read_inode(uint32_t ino, inode& out) noexcept;
    [[nodiscard]] core::error write_inode(uint32_t ino, const inode& ino_data,
                                          bool clear_extra = false) noexcept;

    [[nodiscard]] core::error map_extent_block(const inode& ino, uint32_t lblock,
                                               uint64_t& out_phys) noexcept;
    [[nodiscard]] core::error map_indirect_block(const inode& ino, uint32_t lblock,
                                                 uint64_t& out_phys) noexcept;
    [[nodiscard]] core::error map_block(const inode& ino, uint32_t lblock,
                                        uint64_t& out_phys) noexcept;
    [[nodiscard]] core::error extent_get_or_alloc_block(uint32_t ino_num, inode& ino,
                                                        uint32_t lblock,
                                                        uint32_t& out_phys) noexcept;
    [[nodiscard]] core::error get_or_alloc_block(uint32_t ino_num, inode& ino, uint32_t lblock,
                                                 uint32_t& out_phys) noexcept;
    [[nodiscard]] core::error free_extent_node(uint32_t ino_num, const inode& ino,
                                               uint64_t node_blk, uint16_t expected_depth,
                                               uint32_t first_lblock, uint32_t& freed_512_sectors,
                                               bool& node_emptied) noexcept;
    [[nodiscard]] core::error free_extent_blocks_from(uint32_t ino_num, inode& ino,
                                                      uint32_t first_lblock) noexcept;
    [[nodiscard]] core::error free_inode_blocks_from(uint32_t ino_num, inode& ino,
                                                     uint32_t first_lblock) noexcept;
    [[nodiscard]] core::error free_indirect_tree(uint32_t block_num, uint32_t level,
                                                 uint32_t first_idx_to_free,
                                                 uint32_t& freed_512_sectors,
                                                 bool& tree_emptied) noexcept;

    // ── Directory & path operations ──────────────────────────────────────────

    [[nodiscard]] bool dx_compute_hash(uint8_t hash_version, std::string_view name,
                                       uint32_t& out_hash) const noexcept;
    [[nodiscard]] core::error dir_lookup_linear(const inode& dir_ino, std::string_view name,
                                                uint32_t& out_ino,
                                                uint8_t* out_ft = nullptr) noexcept;
    [[nodiscard]] core::error dir_lookup_htree(const inode& dir_ino, std::string_view name,
                                               uint32_t& out_ino, uint8_t* out_ft = nullptr,
                                               bool* out_fallback = nullptr) noexcept;
    [[nodiscard]] core::error dx_promote_dir(uint32_t dir_ino_num, inode& dir_ino) noexcept;
    [[nodiscard]] core::error dx_split_leaf(uint32_t dir_ino_num, inode& dir_ino,
                                            uint64_t blk0_phys, uint64_t leaf_phys, uint16_t slot,
                                            uint16_t count, uint16_t limit, std::size_t entries_off,
                                            uint8_t hash_version, std::string_view name,
                                            uint32_t target_ino, uint8_t stored_ft,
                                            uint32_t new_hash) noexcept;
    [[nodiscard]] core::error dir_lookup(const inode& dir_ino, std::string_view name,
                                         uint32_t& out_ino, uint8_t* out_ft = nullptr) noexcept;
    [[nodiscard]] core::error dir_add_entry(uint32_t dir_ino_num, inode& dir_ino,
                                            std::string_view name, uint32_t target_ino,
                                            uint8_t file_type) noexcept;
    [[nodiscard]] core::error dir_remove_entry(uint32_t dir_ino_num, inode& dir_ino,
                                               std::string_view name,
                                               uint32_t* out_removed_ino = nullptr) noexcept;
    [[nodiscard]] core::error dir_update_entry_inode(uint32_t dir_ino_num, const inode& dir_ino,
                                                     std::string_view name, uint32_t new_ino,
                                                     uint8_t new_ft) noexcept;
    [[nodiscard]] core::error is_dir_empty(const inode& dir_ino, bool& empty) noexcept;

    [[nodiscard]] core::error resolve_path(std::string_view path, uint32_t& out_ino,
                                           bool follow_final_symlink,
                                           uint32_t symlink_depth = 0U) noexcept;
    [[nodiscard]] core::error resolve_parent(std::string_view path, uint32_t& out_parent_ino,
                                             std::string_view& out_leaf) noexcept;
    [[nodiscard]] core::error read_symlink_target(const inode& ino, std::span<char> out,
                                                  std::size_t& out_len) noexcept;
    [[nodiscard]] bool is_inode_open(uint32_t ino_num) const noexcept;
    [[nodiscard]] core::error destroy_inode_if_unlinked(uint32_t ino_num, inode& ino) noexcept;
    [[nodiscard]] core::error truncate_inode(uint32_t ino_num, inode& ino,
                                             uint64_t new_size) noexcept;

    // ── Member state ─────────────────────────────────────────────────────────

    block::block_device& m_dev;
    ext_arena_view m_arena;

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
    bool m_compound_batching{false};
    std::size_t m_tx_count{0U};
    uint32_t m_j_head{0U};
    uint32_t m_j_tail{0U};
    superblock m_tx_saved_sb{};

    std::array<file_handle, ext_arena::k_max_open_files> m_files{};
    std::array<dir_handle, ext_arena::k_max_open_dirs> m_dirs{};
};

} // namespace atlas::ext
