// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file ext_types.hpp
/// @brief On-disk ext2/ext3/ext4 and JBD2 structures, feature flags, and CRC32c helpers.

#pragma once

#include "atlas/core/byte_order.hpp"
#include "atlas/core/crc.hpp"
#include "atlas/core/error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace atlas::ext
{

// ── Core on-disk constants ───────────────────────────────────────────────────

inline constexpr uint64_t k_superblock_offset = 1024U;
inline constexpr std::size_t k_superblock_size = 1024U;
inline constexpr uint16_t k_ext_magic = 0xEF53U;
inline constexpr uint16_t k_extent_magic = 0xF30AU;
inline constexpr uint32_t k_jbd2_magic = 0xC03B3998U;

inline constexpr uint32_t k_root_inode = 2U;
inline constexpr uint32_t k_journal_inode = 8U;
inline constexpr uint32_t k_first_non_reserved_inode = 11U;

inline constexpr uint32_t k_min_block_size = 1024U;
inline constexpr uint32_t k_max_block_size = 4096U;
inline constexpr uint32_t k_max_log_block_size = 2U;

inline constexpr uint16_t k_inode_size_rev0 = 128U;
inline constexpr uint16_t k_inode_size_ext4 = 256U;
inline constexpr uint16_t k_bgd_size_32 = 32U;
inline constexpr uint16_t k_bgd_size_64 = 64U;

inline constexpr std::size_t k_direct_blocks = 12U;
inline constexpr std::size_t k_ind_block = 12U;
inline constexpr std::size_t k_dind_block = 13U;
inline constexpr std::size_t k_tind_block = 14U;
inline constexpr std::size_t k_n_blocks = 15U;
inline constexpr std::size_t k_fast_symlink_max = 60U;

inline constexpr uint16_t k_state_valid_fs = 1U;
inline constexpr uint16_t k_state_error_fs = 2U;
inline constexpr uint16_t k_errors_continue = 1U;
inline constexpr uint32_t k_os_linux = 0U;
inline constexpr uint32_t k_rev_good_old = 0U;
inline constexpr uint32_t k_rev_dynamic = 1U;
inline constexpr uint8_t k_checksum_crc32c = 1U;

// ── Feature flags ────────────────────────────────────────────────────────────

namespace compat_flags
{
inline constexpr uint32_t dir_prealloc = 0x0001U;
inline constexpr uint32_t imagic_inodes = 0x0002U;
inline constexpr uint32_t has_journal = 0x0004U;
inline constexpr uint32_t ext_attr = 0x0008U;
inline constexpr uint32_t resize_inode = 0x0010U;
inline constexpr uint32_t dir_index = 0x0020U;
inline constexpr uint32_t sparse_super2 = 0x0200U;
inline constexpr uint32_t fast_commit = 0x0400U;
inline constexpr uint32_t orphan_file = 0x1000U;
} // namespace compat_flags

namespace incompat_flags
{
inline constexpr uint32_t compression = 0x0001U;
inline constexpr uint32_t filetype = 0x0002U;
inline constexpr uint32_t recover = 0x0004U;
inline constexpr uint32_t journal_dev = 0x0008U;
inline constexpr uint32_t meta_bg = 0x0010U;
inline constexpr uint32_t extents = 0x0040U;
inline constexpr uint32_t bit64 = 0x0080U;
inline constexpr uint32_t mmp = 0x0100U;
inline constexpr uint32_t flex_bg = 0x0200U;
inline constexpr uint32_t ea_inode = 0x0400U;
inline constexpr uint32_t dirdata = 0x1000U;
inline constexpr uint32_t csum_seed = 0x2000U;
inline constexpr uint32_t largedir = 0x4000U;
inline constexpr uint32_t inline_data = 0x8000U;
inline constexpr uint32_t encrypt = 0x10000U;
inline constexpr uint32_t casefold = 0x20000U;

/// INCOMPAT features supported for read-only mount.
inline constexpr uint32_t k_supported_ro_mask =
    filetype | recover | extents | bit64 | flex_bg | csum_seed;

/// INCOMPAT features supported for read-write ext2 mount.
inline constexpr uint32_t k_supported_rw_mask = filetype;
} // namespace incompat_flags

namespace ro_compat_flags
{
inline constexpr uint32_t sparse_super = 0x0001U;
inline constexpr uint32_t large_file = 0x0002U;
inline constexpr uint32_t btree_dir = 0x0004U;
inline constexpr uint32_t huge_file = 0x0008U;
inline constexpr uint32_t gdt_csum = 0x0010U;
inline constexpr uint32_t dir_nlink = 0x0020U;
inline constexpr uint32_t extra_isize = 0x0040U;
inline constexpr uint32_t quota = 0x0100U;
inline constexpr uint32_t bigalloc = 0x0200U;
inline constexpr uint32_t metadata_csum = 0x0400U;
inline constexpr uint32_t readonly = 0x1000U;
inline constexpr uint32_t project = 0x2000U;
inline constexpr uint32_t verity = 0x8000U;
inline constexpr uint32_t orphan_present = 0x10000U;

/// RO_COMPAT features safe for read-write ext2 mount.
inline constexpr uint32_t k_supported_rw_mask = sparse_super | large_file;
} // namespace ro_compat_flags

// ── Inode mode & flags ───────────────────────────────────────────────────────

namespace inode_mode
{
inline constexpr uint16_t type_mask = 0xF000U;
inline constexpr uint16_t perm_mask = 0x0FFFU;
inline constexpr uint16_t ififo = 0x1000U;
inline constexpr uint16_t ifchr = 0x2000U;
inline constexpr uint16_t ifdir = 0x4000U;
inline constexpr uint16_t ifblk = 0x6000U;
inline constexpr uint16_t ifreg = 0x8000U;
inline constexpr uint16_t iflnk = 0xA000U;
inline constexpr uint16_t ifsock = 0xC000U;
} // namespace inode_mode

namespace inode_flags
{
inline constexpr uint32_t dir_index = 0x00001000U;
inline constexpr uint32_t huge_file = 0x00040000U;
inline constexpr uint32_t extents = 0x00080000U;
inline constexpr uint32_t inline_data = 0x10000000U;
} // namespace inode_flags

// ── Directory entry file types ───────────────────────────────────────────────

namespace dir_ft
{
inline constexpr uint8_t unknown = 0U;
inline constexpr uint8_t reg_file = 1U;
inline constexpr uint8_t dir = 2U;
inline constexpr uint8_t chrdev = 3U;
inline constexpr uint8_t blkdev = 4U;
inline constexpr uint8_t fifo = 5U;
inline constexpr uint8_t sock = 6U;
inline constexpr uint8_t symlink = 7U;
} // namespace dir_ft

// ── Parsed structures ────────────────────────────────────────────────────────

struct superblock
{
    uint32_t inodes_count{0U};
    uint64_t blocks_count{0U};
    uint64_t r_blocks_count{0U};
    uint64_t free_blocks_count{0U};
    uint32_t free_inodes_count{0U};
    uint32_t first_data_block{0U};
    uint32_t log_block_size{0U};
    uint32_t log_cluster_size{0U};
    uint32_t blocks_per_group{0U};
    uint32_t clusters_per_group{0U};
    uint32_t inodes_per_group{0U};
    uint32_t mtime{0U};
    uint32_t wtime{0U};
    uint16_t mnt_count{0U};
    uint16_t max_mnt_count{0U};
    uint16_t magic{0U};
    uint16_t state{0U};
    uint16_t errors{0U};
    uint16_t minor_rev_level{0U};
    uint32_t lastcheck{0U};
    uint32_t checkinterval{0U};
    uint32_t creator_os{0U};
    uint32_t rev_level{0U};
    uint16_t def_resuid{0U};
    uint16_t def_resgid{0U};
    uint32_t first_ino{k_first_non_reserved_inode};
    uint16_t inode_size{k_inode_size_rev0};
    uint16_t block_group_nr{0U};
    uint32_t feature_compat{0U};
    uint32_t feature_incompat{0U};
    uint32_t feature_ro_compat{0U};
    std::array<uint8_t, 16U> uuid{};
    std::array<char, 16U> volume_name{};
    uint32_t journal_inum{0U};
    uint16_t desc_size{k_bgd_size_32};
    uint8_t checksum_type{0U};
    uint32_t checksum_seed{0U};
    uint32_t checksum{0U};

    [[nodiscard]] constexpr uint32_t block_size() const noexcept
    {
        return k_min_block_size << log_block_size;
    }

    [[nodiscard]] constexpr bool is_64bit() const noexcept
    {
        return (feature_incompat & incompat_flags::bit64) != 0U && desc_size >= k_bgd_size_64;
    }

    [[nodiscard]] constexpr uint16_t effective_desc_size() const noexcept
    {
        return is_64bit() ? desc_size : k_bgd_size_32;
    }

    [[nodiscard]] constexpr bool has_metadata_csum() const noexcept
    {
        return (feature_ro_compat & ro_compat_flags::metadata_csum) != 0U;
    }

    [[nodiscard]] constexpr bool has_extents() const noexcept
    {
        return (feature_incompat & incompat_flags::extents) != 0U;
    }

    [[nodiscard]] constexpr bool has_filetype() const noexcept
    {
        return (feature_incompat & incompat_flags::filetype) != 0U;
    }

    [[nodiscard]] constexpr bool has_journal() const noexcept
    {
        return (feature_compat & compat_flags::has_journal) != 0U;
    }
};

struct block_group_desc
{
    uint64_t block_bitmap{0U};
    uint64_t inode_bitmap{0U};
    uint64_t inode_table{0U};
    uint32_t free_blocks_count{0U};
    uint32_t free_inodes_count{0U};
    uint32_t used_dirs_count{0U};
    uint16_t flags{0U};
    uint32_t itable_unused{0U};
    uint16_t checksum{0U};
};

struct inode
{
    uint16_t mode{0U};
    uint16_t uid{0U};
    uint64_t size{0U};
    uint32_t atime{0U};
    uint32_t ctime{0U};
    uint32_t mtime{0U};
    uint32_t dtime{0U};
    uint16_t gid{0U};
    uint16_t links_count{0U};
    uint32_t blocks_lo{0U};
    uint32_t flags{0U};
    std::array<uint32_t, k_n_blocks> block{};
    uint32_t generation{0U};
    uint32_t file_acl_lo{0U};
    uint16_t checksum_lo{0U};
    uint16_t extra_isize{0U};
    uint16_t checksum_hi{0U};

    [[nodiscard]] constexpr bool is_dir() const noexcept
    {
        return (mode & inode_mode::type_mask) == inode_mode::ifdir;
    }

    [[nodiscard]] constexpr bool is_reg() const noexcept
    {
        return (mode & inode_mode::type_mask) == inode_mode::ifreg;
    }

    [[nodiscard]] constexpr bool is_symlink() const noexcept
    {
        return (mode & inode_mode::type_mask) == inode_mode::iflnk;
    }

    [[nodiscard]] constexpr bool uses_extents() const noexcept
    {
        return (flags & inode_flags::extents) != 0U;
    }
};

struct dir_entry_header
{
    uint32_t inode_num{0U};
    uint16_t rec_len{0U};
    uint8_t name_len{0U};
    uint8_t file_type{0U};
};

struct extent_header
{
    uint16_t magic{0U};
    uint16_t entries{0U};
    uint16_t max_entries{0U};
    uint16_t depth{0U};
    uint32_t generation{0U};
};

struct extent_idx
{
    uint32_t block{0U};
    uint64_t leaf{0U};
};

struct extent_leaf
{
    uint32_t block{0U};
    uint16_t len{0U};
    uint64_t start{0U};

    [[nodiscard]] constexpr bool is_unwritten() const noexcept
    {
        return len > 32768U;
    }

    [[nodiscard]] constexpr uint16_t actual_len() const noexcept
    {
        return is_unwritten() ? static_cast<uint16_t>(len - 32768U) : len;
    }
};

struct jbd2_superblock
{
    bool present{false};
    bool valid{false};
    bool dirty{false};
    uint32_t blocktype{0U};
    uint32_t blocksize{0U};
    uint32_t maxlen{0U};
    uint32_t first{0U};
    uint32_t sequence{0U};
    uint32_t start{0U};
    uint32_t err_num{0U};
};

// ── CRC32c helpers (ext4 raw uninverted Castagnoli CRC32c) ───────────────────

/// Compute ext4 raw CRC32c (no final bitwise inversion, matching Linux ext4_chksum).
[[nodiscard]] inline uint32_t crc32c_raw(uint32_t crc, std::span<const uint8_t> data) noexcept
{
    return ~core::crc32c_update(~crc, data);
}

/// Compute ext4 metadata checksum seed from superblock.
[[nodiscard]] inline uint32_t compute_csum_seed(const superblock& sb) noexcept
{
    if ((sb.feature_incompat & incompat_flags::csum_seed) != 0U)
    {
        return sb.checksum_seed;
    }
    return crc32c_raw(~uint32_t{0U}, std::span<const uint8_t>(sb.uuid.data(), sb.uuid.size()));
}

/// Verify ext4 superblock CRC32c checksum (offset 0x3FC covers bytes [0..0x3FC)).
[[nodiscard]] inline bool verify_superblock_checksum(std::span<const uint8_t> sb_raw) noexcept
{
    if (sb_raw.size() < k_superblock_size)
    {
        return false;
    }
    const uint32_t stored = core::read_le32_unchecked(sb_raw.data() + 0x3FCU);
    const uint32_t computed = crc32c_raw(~uint32_t{0U}, sb_raw.subspan(0U, 0x3FCU));
    return stored == computed;
}

/// Verify ext4 block group descriptor CRC32c checksum (stored in 16-bit bg_checksum at 0x1E).
[[nodiscard]] inline bool verify_bgd_checksum(uint32_t csum_seed,
                                              uint32_t group_idx,
                                              std::span<const uint8_t> desc_raw) noexcept
{
    if (desc_raw.size() < k_bgd_size_32)
    {
        return false;
    }
    uint8_t le_group[4]{};
    (void)core::store_le32(le_group, 0U, group_idx);
    uint32_t crc = crc32c_raw(csum_seed, le_group);
    crc = crc32c_raw(crc, desc_raw.subspan(0U, 0x1EU));
    const uint8_t zero2[2]{0U, 0U};
    crc = crc32c_raw(crc, zero2);
    if (desc_raw.size() > 0x20U)
    {
        crc = crc32c_raw(crc, desc_raw.subspan(0x20U));
    }
    const uint16_t stored = core::read_le16_unchecked(desc_raw.data() + 0x1EU);
    return stored == static_cast<uint16_t>(crc & 0xFFFFU);
}

/// Verify ext4 inode CRC32c checksum.
[[nodiscard]] inline bool verify_inode_checksum(uint32_t csum_seed,
                                                uint32_t ino,
                                                std::span<const uint8_t> inode_raw) noexcept
{
    if (inode_raw.size() < k_inode_size_rev0)
    {
        return false;
    }
    uint8_t le_ino[4]{};
    (void)core::store_le32(le_ino, 0U, ino);
    const uint8_t* gen_ptr = inode_raw.data() + 0x64U;

    uint32_t crc = crc32c_raw(csum_seed, le_ino);
    crc = crc32c_raw(crc, std::span<const uint8_t>(gen_ptr, 4U));
    crc = crc32c_raw(crc, inode_raw.subspan(0U, 0x7CU));
    const uint8_t zero2[2]{0U, 0U};
    crc = crc32c_raw(crc, zero2);
    crc = crc32c_raw(crc, inode_raw.subspan(0x7EU, 2U));

    const uint16_t stored_lo = core::read_le16_unchecked(inode_raw.data() + 0x7CU);
    bool check_hi = false;
    uint16_t stored_hi = 0U;

    if (inode_raw.size() > k_inode_size_rev0)
    {
        const uint16_t extra_isize = core::read_le16_unchecked(inode_raw.data() + 0x80U);
        crc = crc32c_raw(crc, inode_raw.subspan(0x80U, 2U));
        if (extra_isize >= 4U && inode_raw.size() >= 0x84U)
        {
            check_hi = true;
            stored_hi = core::read_le16_unchecked(inode_raw.data() + 0x82U);
            crc = crc32c_raw(crc, zero2);
            if (inode_raw.size() > 0x84U)
            {
                crc = crc32c_raw(crc, inode_raw.subspan(0x84U));
            }
        }
        else if (inode_raw.size() > 0x82U)
        {
            crc = crc32c_raw(crc, inode_raw.subspan(0x82U));
        }
    }

    if (stored_lo != static_cast<uint16_t>(crc & 0xFFFFU))
    {
        return false;
    }
    if (check_hi && stored_hi != static_cast<uint16_t>((crc >> 16U) & 0xFFFFU))
    {
        return false;
    }
    return true;
}

// ── Sparse superblock helper ─────────────────────────────────────────────────

/// Returns true if block group `group` holds a superblock copy under SPARSE_SUPER.
/// Matches Linux ext2/ext4 rule: group 0, group 1, or powers of 3, 5, or 7.
[[nodiscard]] constexpr bool is_sparse_super_group(uint32_t group) noexcept
{
    if (group <= 1U)
    {
        return true;
    }
    auto is_power_of = [](uint32_t val, uint32_t base) constexpr noexcept -> bool {
        uint32_t cur = base;
        while (cur < val)
        {
            if (cur > UINT32_MAX / base)
            {
                return false;
            }
            cur *= base;
        }
        return cur == val;
    };
    return is_power_of(group, 3U) || is_power_of(group, 5U) || is_power_of(group, 7U);
}

// ── On-disk parse / serialize helpers ────────────────────────────────────────

[[nodiscard]] inline bool parse_superblock(std::span<const uint8_t> raw, superblock& out) noexcept
{
    if (raw.size() < k_superblock_size)
    {
        return false;
    }
    const uint8_t* p = raw.data();
    out = superblock{};
    out.inodes_count = core::read_le32_unchecked(p + 0x00U);
    const uint32_t blocks_lo = core::read_le32_unchecked(p + 0x04U);
    const uint32_t r_blocks_lo = core::read_le32_unchecked(p + 0x08U);
    const uint32_t free_blocks_lo = core::read_le32_unchecked(p + 0x0CU);
    out.free_inodes_count = core::read_le32_unchecked(p + 0x10U);
    out.first_data_block = core::read_le32_unchecked(p + 0x14U);
    out.log_block_size = core::read_le32_unchecked(p + 0x18U);
    out.log_cluster_size = core::read_le32_unchecked(p + 0x1CU);
    out.blocks_per_group = core::read_le32_unchecked(p + 0x20U);
    out.clusters_per_group = core::read_le32_unchecked(p + 0x24U);
    out.inodes_per_group = core::read_le32_unchecked(p + 0x28U);
    out.mtime = core::read_le32_unchecked(p + 0x2CU);
    out.wtime = core::read_le32_unchecked(p + 0x30U);
    out.mnt_count = core::read_le16_unchecked(p + 0x34U);
    out.max_mnt_count = core::read_le16_unchecked(p + 0x36U);
    out.magic = core::read_le16_unchecked(p + 0x38U);
    out.state = core::read_le16_unchecked(p + 0x3AU);
    out.errors = core::read_le16_unchecked(p + 0x3CU);
    out.minor_rev_level = core::read_le16_unchecked(p + 0x3EU);
    out.lastcheck = core::read_le32_unchecked(p + 0x40U);
    out.checkinterval = core::read_le32_unchecked(p + 0x44U);
    out.creator_os = core::read_le32_unchecked(p + 0x48U);
    out.rev_level = core::read_le32_unchecked(p + 0x4CU);
    out.def_resuid = core::read_le16_unchecked(p + 0x50U);
    out.def_resgid = core::read_le16_unchecked(p + 0x52U);

    if (out.rev_level >= k_rev_dynamic)
    {
        out.first_ino = core::read_le32_unchecked(p + 0x54U);
        out.inode_size = core::read_le16_unchecked(p + 0x58U);
        out.block_group_nr = core::read_le16_unchecked(p + 0x5AU);
        out.feature_compat = core::read_le32_unchecked(p + 0x5CU);
        out.feature_incompat = core::read_le32_unchecked(p + 0x60U);
        out.feature_ro_compat = core::read_le32_unchecked(p + 0x64U);
        std::memcpy(out.uuid.data(), p + 0x68U, out.uuid.size());
        std::memcpy(out.volume_name.data(), p + 0x78U, out.volume_name.size());
        out.journal_inum = core::read_le32_unchecked(p + 0xE0U);
        out.desc_size = core::read_le16_unchecked(p + 0xFEU);
        if (out.desc_size < k_bgd_size_32)
        {
            out.desc_size = k_bgd_size_32;
        }
        out.checksum_type = p[0x175U];
        out.checksum_seed = core::read_le32_unchecked(p + 0x270U);
        out.checksum = core::read_le32_unchecked(p + 0x3FCU);
    }
    else
    {
        out.first_ino = k_first_non_reserved_inode;
        out.inode_size = k_inode_size_rev0;
        out.desc_size = k_bgd_size_32;
    }

    if ((out.feature_incompat & incompat_flags::bit64) != 0U)
    {
        const uint32_t blocks_hi = core::read_le32_unchecked(p + 0x150U);
        const uint32_t r_blocks_hi = core::read_le32_unchecked(p + 0x154U);
        const uint32_t free_blocks_hi = core::read_le32_unchecked(p + 0x158U);
        out.blocks_count = (static_cast<uint64_t>(blocks_hi) << 32U) | blocks_lo;
        out.r_blocks_count = (static_cast<uint64_t>(r_blocks_hi) << 32U) | r_blocks_lo;
        out.free_blocks_count = (static_cast<uint64_t>(free_blocks_hi) << 32U) | free_blocks_lo;
    }
    else
    {
        out.blocks_count = blocks_lo;
        out.r_blocks_count = r_blocks_lo;
        out.free_blocks_count = free_blocks_lo;
    }
    return true;
}

inline void serialize_superblock(const superblock& sb, std::span<uint8_t> raw) noexcept
{
    if (raw.size() < k_superblock_size)
    {
        return;
    }
    (void)core::store_le32(raw, 0x00U, sb.inodes_count);
    (void)core::store_le32(raw, 0x04U, static_cast<uint32_t>(sb.blocks_count & 0xFFFFFFFFU));
    (void)core::store_le32(raw, 0x08U, static_cast<uint32_t>(sb.r_blocks_count & 0xFFFFFFFFU));
    (void)core::store_le32(raw, 0x0CU, static_cast<uint32_t>(sb.free_blocks_count & 0xFFFFFFFFU));
    (void)core::store_le32(raw, 0x10U, sb.free_inodes_count);
    (void)core::store_le32(raw, 0x14U, sb.first_data_block);
    (void)core::store_le32(raw, 0x18U, sb.log_block_size);
    (void)core::store_le32(raw, 0x1CU, sb.log_cluster_size);
    (void)core::store_le32(raw, 0x20U, sb.blocks_per_group);
    (void)core::store_le32(raw, 0x24U, sb.clusters_per_group);
    (void)core::store_le32(raw, 0x28U, sb.inodes_per_group);
    (void)core::store_le32(raw, 0x2CU, sb.mtime);
    (void)core::store_le32(raw, 0x30U, sb.wtime);
    (void)core::store_le16(raw, 0x34U, sb.mnt_count);
    (void)core::store_le16(raw, 0x36U, sb.max_mnt_count);
    (void)core::store_le16(raw, 0x38U, sb.magic);
    (void)core::store_le16(raw, 0x3AU, sb.state);
    (void)core::store_le16(raw, 0x3CU, sb.errors);
    (void)core::store_le16(raw, 0x3EU, sb.minor_rev_level);
    (void)core::store_le32(raw, 0x40U, sb.lastcheck);
    (void)core::store_le32(raw, 0x44U, sb.checkinterval);
    (void)core::store_le32(raw, 0x48U, sb.creator_os);
    (void)core::store_le32(raw, 0x4CU, sb.rev_level);
    (void)core::store_le16(raw, 0x50U, sb.def_resuid);
    (void)core::store_le16(raw, 0x52U, sb.def_resgid);
    if (sb.rev_level >= k_rev_dynamic)
    {
        (void)core::store_le32(raw, 0x54U, sb.first_ino);
        (void)core::store_le16(raw, 0x58U, sb.inode_size);
        (void)core::store_le16(raw, 0x5AU, sb.block_group_nr);
        (void)core::store_le32(raw, 0x5CU, sb.feature_compat);
        (void)core::store_le32(raw, 0x60U, sb.feature_incompat);
        (void)core::store_le32(raw, 0x64U, sb.feature_ro_compat);
        std::memcpy(raw.data() + 0x68U, sb.uuid.data(), sb.uuid.size());
        std::memcpy(raw.data() + 0x78U, sb.volume_name.data(), sb.volume_name.size());
    }
}

[[nodiscard]] inline bool parse_bgd(std::span<const uint8_t> raw,
                                    bool is_64bit,
                                    block_group_desc& out) noexcept
{
    if (raw.size() < (is_64bit ? k_bgd_size_64 : k_bgd_size_32))
    {
        return false;
    }
    const uint8_t* p = raw.data();
    out = block_group_desc{};
    out.block_bitmap = core::read_le32_unchecked(p + 0x00U);
    out.inode_bitmap = core::read_le32_unchecked(p + 0x04U);
    out.inode_table = core::read_le32_unchecked(p + 0x08U);
    out.free_blocks_count = core::read_le16_unchecked(p + 0x0CU);
    out.free_inodes_count = core::read_le16_unchecked(p + 0x0EU);
    out.used_dirs_count = core::read_le16_unchecked(p + 0x10U);
    out.flags = core::read_le16_unchecked(p + 0x12U);
    out.itable_unused = core::read_le16_unchecked(p + 0x1CU);
    out.checksum = core::read_le16_unchecked(p + 0x1EU);

    if (is_64bit)
    {
        out.block_bitmap |= static_cast<uint64_t>(core::read_le32_unchecked(p + 0x20U)) << 32U;
        out.inode_bitmap |= static_cast<uint64_t>(core::read_le32_unchecked(p + 0x24U)) << 32U;
        out.inode_table |= static_cast<uint64_t>(core::read_le32_unchecked(p + 0x28U)) << 32U;
        out.free_blocks_count |=
            static_cast<uint32_t>(core::read_le16_unchecked(p + 0x2CU)) << 16U;
        out.free_inodes_count |=
            static_cast<uint32_t>(core::read_le16_unchecked(p + 0x2EU)) << 16U;
        out.used_dirs_count |=
            static_cast<uint32_t>(core::read_le16_unchecked(p + 0x30U)) << 16U;
        out.itable_unused |=
            static_cast<uint32_t>(core::read_le16_unchecked(p + 0x32U)) << 16U;
    }
    return true;
}

inline void serialize_bgd32(const block_group_desc& bgd, std::span<uint8_t> raw) noexcept
{
    if (raw.size() < k_bgd_size_32)
    {
        return;
    }
    std::memset(raw.data(), 0, k_bgd_size_32);
    (void)core::store_le32(raw, 0x00U, static_cast<uint32_t>(bgd.block_bitmap & 0xFFFFFFFFU));
    (void)core::store_le32(raw, 0x04U, static_cast<uint32_t>(bgd.inode_bitmap & 0xFFFFFFFFU));
    (void)core::store_le32(raw, 0x08U, static_cast<uint32_t>(bgd.inode_table & 0xFFFFFFFFU));
    (void)core::store_le16(raw, 0x0CU, static_cast<uint16_t>(bgd.free_blocks_count & 0xFFFFU));
    (void)core::store_le16(raw, 0x0EU, static_cast<uint16_t>(bgd.free_inodes_count & 0xFFFFU));
    (void)core::store_le16(raw, 0x10U, static_cast<uint16_t>(bgd.used_dirs_count & 0xFFFFU));
    (void)core::store_le16(raw, 0x12U, bgd.flags);
    (void)core::store_le16(raw, 0x1CU, static_cast<uint16_t>(bgd.itable_unused & 0xFFFFU));
    (void)core::store_le16(raw, 0x1EU, bgd.checksum);
}

[[nodiscard]] inline bool parse_inode(std::span<const uint8_t> raw, inode& out) noexcept
{
    if (raw.size() < k_inode_size_rev0)
    {
        return false;
    }
    const uint8_t* p = raw.data();
    out = inode{};
    out.mode = core::read_le16_unchecked(p + 0x00U);
    out.uid = core::read_le16_unchecked(p + 0x02U);
    const uint32_t size_lo = core::read_le32_unchecked(p + 0x04U);
    out.atime = core::read_le32_unchecked(p + 0x08U);
    out.ctime = core::read_le32_unchecked(p + 0x0CU);
    out.mtime = core::read_le32_unchecked(p + 0x10U);
    out.dtime = core::read_le32_unchecked(p + 0x14U);
    out.gid = core::read_le16_unchecked(p + 0x18U);
    out.links_count = core::read_le16_unchecked(p + 0x1AU);
    out.blocks_lo = core::read_le32_unchecked(p + 0x1CU);
    out.flags = core::read_le32_unchecked(p + 0x20U);
    for (std::size_t i = 0U; i < k_n_blocks; ++i)
    {
        out.block[i] = core::read_le32_unchecked(p + 0x28U + i * 4U);
    }
    out.generation = core::read_le32_unchecked(p + 0x64U);
    out.file_acl_lo = core::read_le32_unchecked(p + 0x68U);
    const uint32_t size_hi = core::read_le32_unchecked(p + 0x6CU);
    out.checksum_lo = core::read_le16_unchecked(p + 0x7CU);

    if (out.is_reg())
    {
        out.size = (static_cast<uint64_t>(size_hi) << 32U) | size_lo;
    }
    else
    {
        out.size = size_lo;
    }

    if (raw.size() >= 0x84U)
    {
        out.extra_isize = core::read_le16_unchecked(p + 0x80U);
        out.checksum_hi = core::read_le16_unchecked(p + 0x82U);
    }
    return true;
}

inline void serialize_inode(const inode& ino, std::span<uint8_t> raw) noexcept
{
    if (raw.size() < k_inode_size_rev0)
    {
        return;
    }
    (void)core::store_le16(raw, 0x00U, ino.mode);
    (void)core::store_le16(raw, 0x02U, ino.uid);
    (void)core::store_le32(raw, 0x04U, static_cast<uint32_t>(ino.size & 0xFFFFFFFFU));
    (void)core::store_le32(raw, 0x08U, ino.atime);
    (void)core::store_le32(raw, 0x0CU, ino.ctime);
    (void)core::store_le32(raw, 0x10U, ino.mtime);
    (void)core::store_le32(raw, 0x14U, ino.dtime);
    (void)core::store_le16(raw, 0x18U, ino.gid);
    (void)core::store_le16(raw, 0x1AU, ino.links_count);
    (void)core::store_le32(raw, 0x1CU, ino.blocks_lo);
    (void)core::store_le32(raw, 0x20U, ino.flags);
    for (std::size_t i = 0U; i < k_n_blocks; ++i)
    {
        (void)core::store_le32(raw, 0x28U + i * 4U, ino.block[i]);
    }
    (void)core::store_le32(raw, 0x64U, ino.generation);
    (void)core::store_le32(raw, 0x68U, ino.file_acl_lo);
    if (ino.is_reg())
    {
        (void)core::store_le32(raw, 0x6CU, static_cast<uint32_t>((ino.size >> 32U) & 0xFFFFFFFFU));
    }
    else
    {
        (void)core::store_le32(raw, 0x6CU, 0U);
    }
}

[[nodiscard]] inline bool parse_extent_header(std::span<const uint8_t> raw,
                                              extent_header& out) noexcept
{
    if (raw.size() < 12U)
    {
        return false;
    }
    const uint8_t* p = raw.data();
    out.magic = core::read_le16_unchecked(p + 0x00U);
    out.entries = core::read_le16_unchecked(p + 0x02U);
    out.max_entries = core::read_le16_unchecked(p + 0x04U);
    out.depth = core::read_le16_unchecked(p + 0x06U);
    out.generation = core::read_le32_unchecked(p + 0x08U);
    return true;
}

[[nodiscard]] inline bool parse_extent_idx(std::span<const uint8_t> raw, extent_idx& out) noexcept
{
    if (raw.size() < 12U)
    {
        return false;
    }
    const uint8_t* p = raw.data();
    out.block = core::read_le32_unchecked(p + 0x00U);
    const uint32_t lo = core::read_le32_unchecked(p + 0x04U);
    const uint16_t hi = core::read_le16_unchecked(p + 0x08U);
    out.leaf = (static_cast<uint64_t>(hi) << 32U) | lo;
    return true;
}

[[nodiscard]] inline bool parse_extent_leaf(std::span<const uint8_t> raw, extent_leaf& out) noexcept
{
    if (raw.size() < 12U)
    {
        return false;
    }
    const uint8_t* p = raw.data();
    out.block = core::read_le32_unchecked(p + 0x00U);
    out.len = core::read_le16_unchecked(p + 0x04U);
    const uint16_t hi = core::read_le16_unchecked(p + 0x06U);
    const uint32_t lo = core::read_le32_unchecked(p + 0x08U);
    out.start = (static_cast<uint64_t>(hi) << 32U) | lo;
    return true;
}

[[nodiscard]] inline bool parse_jbd2_superblock(std::span<const uint8_t> raw,
                                                jbd2_superblock& out) noexcept
{
    out = jbd2_superblock{};
    out.present = true;
    if (raw.size() < 36U)
    {
        return false;
    }
    const uint8_t* p = raw.data();
    const uint32_t magic = core::read_be32_unchecked(p + 0x00U);
    if (magic != k_jbd2_magic)
    {
        return false;
    }
    out.blocktype = core::read_be32_unchecked(p + 0x04U);
    if (out.blocktype != 3U && out.blocktype != 4U)
    {
        return false;
    }
    out.blocksize = core::read_be32_unchecked(p + 0x0CU);
    out.maxlen = core::read_be32_unchecked(p + 0x10U);
    out.first = core::read_be32_unchecked(p + 0x14U);
    out.sequence = core::read_be32_unchecked(p + 0x18U);
    out.start = core::read_be32_unchecked(p + 0x1CU);
    out.err_num = core::read_be32_unchecked(p + 0x20U);
    out.dirty = (out.start != 0U);
    out.valid = true;
    return true;
}

[[nodiscard]] constexpr uint16_t dir_entry_min_len(uint8_t name_len) noexcept
{
    const uint32_t raw_len = 8U + static_cast<uint32_t>(name_len);
    return static_cast<uint16_t>((raw_len + 3U) & ~uint32_t{3U});
}

} // namespace atlas::ext
