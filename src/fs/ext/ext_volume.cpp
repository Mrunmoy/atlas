// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/ext/ext_volume.hpp"

#include "atlas/core/byte_order.hpp"

#include <algorithm>
#include <cstring>

namespace atlas::ext
{

namespace
{

constexpr uint32_t k_max_symlink_depth = 8U;

[[nodiscard]] constexpr bool is_power_of_two(uint32_t v) noexcept
{
    return v != 0U && (v & (v - 1U)) == 0U;
}

[[nodiscard]] constexpr uint64_t div_ceil_u64(uint64_t num, uint64_t den) noexcept
{
    return (num + den - 1U) / den;
}

[[nodiscard]] constexpr fs::file_type mode_to_file_type(uint16_t mode) noexcept
{
    switch (mode & inode_mode::type_mask)
    {
        case inode_mode::ifreg: return fs::file_type::regular;
        case inode_mode::ifdir: return fs::file_type::directory;
        case inode_mode::iflnk: return fs::file_type::symlink;
        default: return fs::file_type::other;
    }
}

[[nodiscard]] constexpr fs::file_type dir_ft_to_file_type(uint8_t ft) noexcept
{
    switch (ft)
    {
        case dir_ft::reg_file: return fs::file_type::regular;
        case dir_ft::dir: return fs::file_type::directory;
        case dir_ft::symlink: return fs::file_type::symlink;
        case dir_ft::unknown: return fs::file_type::none;
        default: return fs::file_type::other;
    }
}

[[nodiscard]] constexpr uint8_t mode_to_dir_ft(uint16_t mode) noexcept
{
    switch (mode & inode_mode::type_mask)
    {
        case inode_mode::ifreg: return dir_ft::reg_file;
        case inode_mode::ifdir: return dir_ft::dir;
        case inode_mode::iflnk: return dir_ft::symlink;
        default: return dir_ft::unknown;
    }
}

[[nodiscard]] inline bool bitmap_get(std::span<const uint8_t> bm, uint32_t bit) noexcept
{
    const std::size_t byte_idx = bit >> 3U;
    if (byte_idx >= bm.size())
    {
        return true;
    }
    return (bm[byte_idx] & static_cast<uint8_t>(1U << (bit & 7U))) != 0U;
}

inline void bitmap_set(std::span<uint8_t> bm, uint32_t bit) noexcept
{
    const std::size_t byte_idx = bit >> 3U;
    if (byte_idx < bm.size())
    {
        bm[byte_idx] = static_cast<uint8_t>(bm[byte_idx] | static_cast<uint8_t>(1U << (bit & 7U)));
    }
}

inline void bitmap_clear(std::span<uint8_t> bm, uint32_t bit) noexcept
{
    const std::size_t byte_idx = bit >> 3U;
    if (byte_idx < bm.size())
    {
        bm[byte_idx] =
            static_cast<uint8_t>(bm[byte_idx] & static_cast<uint8_t>(~(1U << (bit & 7U))));
    }
}

} // namespace

// ── Construction / Destruction ───────────────────────────────────────────────

ext_volume::ext_volume(block::block_device& dev, ext_arena_view arena) noexcept
    : m_dev(dev)
    , m_arena(arena)
{
}

ext_volume::~ext_volume() noexcept
{
    if (m_mounted)
    {
        (void)unmount();
    }
}

fs::backend_capabilities ext_volume::capabilities() const noexcept
{
    std::string_view name = "ext2";
    if (m_mounted && (m_sb.has_extents() || m_sb.is_64bit() || m_sb.has_metadata_csum()))
    {
        name = "ext4";
    }
    const bool is_journaled =
        m_mounted && m_sb.has_journal() && m_journal.present && m_journal.valid;
    const uint64_t p = m_mounted ? static_cast<uint64_t>(m_ptrs_per_block) : 1024U;
    const uint64_t bsz = m_mounted ? static_cast<uint64_t>(m_block_size) : 4096U;
    const uint64_t max_blocks = k_direct_blocks + p + (p * p) + (p * p * p);
    return fs::backend_capabilities{
        .fs_name = name,
        .concurrency = fs::concurrency_mode::volume_serialized,
        .durability = is_journaled ? fs::durability_model::power_loss_atomic
                                   : fs::durability_model::non_journaled,
        .max_file_size = max_blocks * bsz,
        .max_name_len = static_cast<uint32_t>(fs::k_max_name_len),
        .supports_rename = true,
        .supports_truncate = true,
        .supports_case_sensitive = true,
        .supports_stable_file_id = true,
        .supports_symlinks = true,
        .supports_hard_links = true,
        .supports_preallocate = false,
    };
}

// ── Low-level block & raw byte I/O ───────────────────────────────────────────

core::error ext_volume::read_bytes_raw(uint64_t byte_offset, std::span<uint8_t> out) noexcept
{
    if (out.empty())
    {
        return core::error::ok;
    }
    const uint32_t sec_sz = m_dev.info().sector_size;
    if (!is_power_of_two(sec_sz) || sec_sz > ext_arena::k_max_block_size)
    {
        return core::error::unsupported;
    }

    uint64_t cur_off = byte_offset;
    std::size_t done = 0U;
    while (done < out.size())
    {
        const uint64_t lba = cur_off / sec_sz;
        const std::size_t in_sec = static_cast<std::size_t>(cur_off % sec_sz);
        const std::size_t remaining = out.size() - done;

        if (in_sec == 0U && remaining >= sec_sz)
        {
            const uint32_t whole_secs = static_cast<uint32_t>(remaining / sec_sz);
            const std::size_t chunk = static_cast<std::size_t>(whole_secs) * sec_sz;
            const core::error err = m_dev.read_sectors(lba, whole_secs, out.subspan(done, chunk));
            if (err != core::error::ok)
            {
                return err;
            }
            done += chunk;
            cur_off += chunk;
        }
        else
        {
            const std::span<uint8_t> tmp(m_arena.data_block.data(), sec_sz);
            const core::error err = m_dev.read_sectors(lba, 1U, tmp);
            if (err != core::error::ok)
            {
                return err;
            }
            const std::size_t avail = sec_sz - in_sec;
            const std::size_t copy_n = (remaining < avail) ? remaining : avail;
            std::memcpy(out.data() + done, tmp.data() + in_sec, copy_n);
            done += copy_n;
            cur_off += copy_n;
        }
    }
    return core::error::ok;
}

core::error ext_volume::write_bytes_raw(uint64_t byte_offset,
                                        std::span<const uint8_t> data) noexcept
{
    if (data.empty())
    {
        return core::error::ok;
    }
    const uint32_t sec_sz = m_dev.info().sector_size;
    if (!is_power_of_two(sec_sz) || sec_sz > ext_arena::k_max_block_size)
    {
        return core::error::unsupported;
    }

    uint64_t cur_off = byte_offset;
    std::size_t done = 0U;
    while (done < data.size())
    {
        const uint64_t lba = cur_off / sec_sz;
        const std::size_t in_sec = static_cast<std::size_t>(cur_off % sec_sz);
        const std::size_t remaining = data.size() - done;

        if (in_sec == 0U && remaining >= sec_sz)
        {
            const uint32_t whole_secs = static_cast<uint32_t>(remaining / sec_sz);
            const std::size_t chunk = static_cast<std::size_t>(whole_secs) * sec_sz;
            const core::error err = m_dev.write_sectors(lba, whole_secs, data.subspan(done, chunk));
            if (err != core::error::ok)
            {
                return err;
            }
            done += chunk;
            cur_off += chunk;
        }
        else
        {
            const std::span<uint8_t> tmp(m_arena.data_block.data(), sec_sz);
            core::error err = m_dev.read_sectors(lba, 1U, tmp);
            if (err != core::error::ok)
            {
                return err;
            }
            const std::size_t avail = sec_sz - in_sec;
            const std::size_t copy_n = (remaining < avail) ? remaining : avail;
            std::memcpy(tmp.data() + in_sec, data.data() + done, copy_n);
            err = m_dev.write_sectors(lba, 1U, tmp);
            if (err != core::error::ok)
            {
                return err;
            }
            done += copy_n;
            cur_off += copy_n;
        }
    }
    return core::error::ok;
}

core::error ext_volume::read_block_raw(uint64_t block_num, std::span<uint8_t> out) noexcept
{
    if (block_num >= m_sb.blocks_count || out.size() < m_block_size)
    {
        return core::error::out_of_range;
    }
    if (m_sector_size <= m_block_size)
    {
        const uint64_t lba = block_num * static_cast<uint64_t>(m_sectors_per_block);
        return m_dev.read_sectors(lba, m_sectors_per_block, out.subspan(0U, m_block_size));
    }
    return read_bytes_raw(block_num * static_cast<uint64_t>(m_block_size),
                          out.subspan(0U, m_block_size));
}

core::error ext_volume::write_block_raw(uint64_t block_num, std::span<const uint8_t> data) noexcept
{
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (block_num >= m_sb.blocks_count || data.size() < m_block_size)
    {
        return core::error::out_of_range;
    }
    if (m_sector_size <= m_block_size)
    {
        const uint64_t lba = block_num * static_cast<uint64_t>(m_sectors_per_block);
        return m_dev.write_sectors(lba, m_sectors_per_block, data.subspan(0U, m_block_size));
    }
    return write_bytes_raw(block_num * static_cast<uint64_t>(m_block_size),
                           data.subspan(0U, m_block_size));
}

core::error ext_volume::zero_block_raw(uint64_t block_num) noexcept
{
    std::memset(m_arena.data_block.data(), 0, m_block_size);
    return write_block_raw(block_num,
                           std::span<const uint8_t>(m_arena.data_block.data(), m_block_size));
}

core::error ext_volume::read_block(uint64_t block_num, std::span<uint8_t> out) noexcept
{
    if (block_num >= m_sb.blocks_count || out.size() < m_block_size)
    {
        return core::error::out_of_range;
    }
    if (m_tx_active)
    {
        for (std::size_t i = 0U; i < m_tx_count; ++i)
        {
            if (m_arena.jbd2_tx_fs_blocks[i] == block_num)
            {
                std::memcpy(out.data(), m_arena.jbd2_tx_data[i].data(), m_block_size);
                return core::error::ok;
            }
        }
    }
    return read_block_raw(block_num, out);
}

core::error ext_volume::write_block(uint64_t block_num, std::span<const uint8_t> data) noexcept
{
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (block_num >= m_sb.blocks_count || data.size() < m_block_size)
    {
        return core::error::out_of_range;
    }
    if (m_tx_active)
    {
        return jbd2_journal_block(block_num, data.data());
    }
    return write_block_raw(block_num, data);
}

core::error ext_volume::zero_block(uint64_t block_num) noexcept
{
    std::memset(m_arena.data_block.data(), 0, m_block_size);
    return write_block(block_num,
                       std::span<const uint8_t>(m_arena.data_block.data(), m_block_size));
}

core::error ext_volume::flush_superblock() noexcept
{
    if (m_read_only)
    {
        return core::error::read_only;
    }
    serialize_superblock(m_sb, m_arena.superblock_buf);
    if (m_tx_active)
    {
        const uint64_t sb_block = (m_block_size == k_min_block_size) ? 1U : 0U;
        const std::size_t sb_off = (m_block_size == k_min_block_size) ? 0U : k_superblock_offset;
        const core::error err = read_block(sb_block, m_arena.jbd2_scratch);
        if (err != core::error::ok)
        {
            return err;
        }
        std::memcpy(m_arena.jbd2_scratch.data() + sb_off, m_arena.superblock_buf.data(),
                    k_superblock_size);
        return jbd2_journal_block(sb_block, m_arena.jbd2_scratch.data());
    }
    return write_bytes_raw(k_superblock_offset, m_arena.superblock_buf);
}

// ── Mount / Unmount / Format ─────────────────────────────────────────────────

core::error ext_volume::validate_backup_superblock() noexcept
{
    if (m_group_count <= 1U)
    {
        return core::error::ok;
    }
    if ((m_sb.feature_compat & compat_flags::sparse_super2) != 0U)
    {
        return core::error::ok;
    }

    const uint64_t backup_block =
        static_cast<uint64_t>(m_sb.first_data_block) + static_cast<uint64_t>(m_sb.blocks_per_group);
    if (backup_block >= m_sb.blocks_count)
    {
        return core::error::corrupt_metadata;
    }

    const core::error err =
        read_bytes_raw(backup_block * static_cast<uint64_t>(m_block_size), m_arena.superblock_buf);
    if (err != core::error::ok)
    {
        return err;
    }

    superblock backup{};
    if (!parse_superblock(m_arena.superblock_buf, backup))
    {
        return core::error::corrupt_metadata;
    }
    if (backup.magic != k_ext_magic || backup.log_block_size != m_sb.log_block_size ||
        backup.blocks_per_group != m_sb.blocks_per_group ||
        backup.inodes_per_group != m_sb.inodes_per_group ||
        backup.inodes_count != m_sb.inodes_count)
    {
        return core::error::corrupt_metadata;
    }
    if (m_sb.has_metadata_csum() && !verify_superblock_checksum(m_arena.superblock_buf))
    {
        return core::error::corrupt_metadata;
    }
    return core::error::ok;
}

core::error ext_volume::inspect_journal() noexcept
{
    m_journal = jbd2_superblock{};
    m_journal_ino = inode{};
    if (!m_sb.has_journal())
    {
        return core::error::ok;
    }
    const uint32_t j_ino_num = (m_sb.journal_inum != 0U) ? m_sb.journal_inum : k_journal_inode;
    inode j_ino{};
    core::error err = read_inode(j_ino_num, j_ino);
    if (err != core::error::ok)
    {
        return err;
    }
    uint64_t j_block0 = 0U;
    err = map_block(j_ino, 0U, j_block0);
    if (err != core::error::ok)
    {
        return err;
    }
    if (j_block0 == 0U)
    {
        return core::error::corrupt_metadata;
    }
    err = read_block(j_block0, m_arena.dir_block);
    if (err != core::error::ok)
    {
        return err;
    }
    const std::span<const uint8_t> jsb_span(m_arena.dir_block.data(), m_block_size);
    if (!parse_jbd2_superblock(jsb_span, m_journal))
    {
        return core::error::corrupt_metadata;
    }
    if (m_journal.blocksize != m_block_size || m_journal.first == 0U ||
        m_journal.maxlen <= m_journal.first)
    {
        return core::error::corrupt_metadata;
    }
    if ((m_journal.feature_incompat & ~jbd2::k_supported_incompat_mask) != 0U)
    {
        return core::error::unsupported;
    }
    if (m_journal.has_csum())
    {
        if (m_journal.checksum_type != jbd2::csum_type_crc32c)
        {
            return core::error::unsupported;
        }
        const uint32_t calc = compute_jbd2_superblock_checksum(jsb_span);
        if (calc != m_journal.checksum)
        {
            return core::error::corrupt_metadata;
        }
    }
    m_journal_ino = j_ino;
    return core::error::ok;
}

core::error ext_volume::replay_journal() noexcept
{
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (!m_journal.present || !m_journal.valid)
    {
        return core::error::corrupt_metadata;
    }

    const uint32_t j_ino_num = (m_sb.journal_inum != 0U) ? m_sb.journal_inum : k_journal_inode;
    inode j_ino{};
    core::error err = read_inode(j_ino_num, j_ino);
    if (err != core::error::ok)
    {
        return err;
    }

    const uint32_t first = m_journal.first;
    const uint32_t maxlen = m_journal.maxlen;
    const uint32_t max_scan = maxlen - first;
    const bool has_csum = m_journal.has_csum();
    const bool csum_v3 = m_journal.has_csum_v3();
    const bool is_64 = m_journal.is_64bit();
    const uint32_t j_csum_seed =
        crc32c_raw(~uint32_t{0U}, std::span<const uint8_t>(m_journal.uuid.data(), 16U));
    const std::size_t tag_base_size = csum_v3 ? 16U : (is_64 ? 12U : 8U);
    const std::size_t desc_limit = has_csum ? (m_block_size - 4U) : m_block_size;

    auto wrap_next = [&](uint32_t blk) noexcept -> uint32_t
    { return (blk + 1U >= maxlen) ? first : (blk + 1U); };

    auto read_jblk = [&](uint32_t jblk, std::span<uint8_t> dst) noexcept -> core::error
    {
        uint64_t phys = 0U;
        const core::error merr = map_block(j_ino, jblk, phys);
        if (merr != core::error::ok)
        {
            return merr;
        }
        if (phys == 0U || phys >= m_sb.blocks_count)
        {
            return core::error::corrupt_metadata;
        }
        return read_block(phys, dst);
    };

    struct parsed_tag
    {
        uint64_t fs_block{0U};
        uint32_t flags{0U};
        uint32_t checksum{0U};
    };

    auto parse_tag_at = [&](std::span<const uint8_t> blk, std::size_t& off,
                            parsed_tag& out_tag) noexcept -> bool
    {
        if (off + tag_base_size > desc_limit)
        {
            return false;
        }
        const uint8_t* p = blk.data() + off;
        out_tag = parsed_tag{};
        if (csum_v3)
        {
            const uint32_t lo = core::read_be32_unchecked(p + 0U);
            out_tag.flags = core::read_be32_unchecked(p + 4U);
            const uint32_t hi = core::read_be32_unchecked(p + 8U);
            out_tag.checksum = core::read_be32_unchecked(p + 12U);
            out_tag.fs_block = (static_cast<uint64_t>(hi) << 32U) | lo;
        }
        else if (is_64)
        {
            const uint32_t lo = core::read_be32_unchecked(p + 0U);
            out_tag.checksum = core::read_be16_unchecked(p + 4U);
            out_tag.flags = core::read_be16_unchecked(p + 6U);
            const uint32_t hi = core::read_be32_unchecked(p + 8U);
            out_tag.fs_block = (static_cast<uint64_t>(hi) << 32U) | lo;
        }
        else
        {
            out_tag.fs_block = core::read_be32_unchecked(p + 0U);
            out_tag.checksum = core::read_be16_unchecked(p + 4U);
            out_tag.flags = core::read_be16_unchecked(p + 6U);
        }
        off += tag_base_size;
        if ((out_tag.flags & jbd2::flag_same_uuid) == 0U)
        {
            if (off + 16U > desc_limit)
            {
                return false;
            }
            off += 16U;
        }
        return true;
    };

    bool any_committed = false;
    uint32_t last_committed_seq = m_journal.sequence;

    if (m_journal.start != 0U)
    {
        if (m_journal.start < first || m_journal.start >= maxlen)
        {
            return core::error::corrupt_metadata;
        }

        // ── PASS 1: SCAN for highest committed transaction ───────────────────
        {
            uint32_t cur = m_journal.start;
            uint32_t expected_seq = m_journal.sequence;
            uint32_t scanned = 0U;

            while (scanned < max_scan)
            {
                err = read_jblk(cur, m_arena.dir_block);
                if (err != core::error::ok)
                {
                    return err;
                }
                const std::span<const uint8_t> blk(m_arena.dir_block.data(), m_block_size);
                const uint32_t magic = core::read_be32_unchecked(blk.data() + 0U);
                const uint32_t btype = core::read_be32_unchecked(blk.data() + 4U);
                const uint32_t seq = core::read_be32_unchecked(blk.data() + 8U);
                if (magic != k_jbd2_magic || seq != expected_seq)
                {
                    break;
                }

                if (btype == jbd2::blocktype_descriptor)
                {
                    if (has_csum && !verify_jbd2_block_tail_checksum(j_csum_seed, blk))
                    {
                        break;
                    }
                    std::size_t off = 12U;
                    uint32_t tag_count = 0U;
                    bool tag_ok = true;
                    while (off + tag_base_size <= desc_limit)
                    {
                        parsed_tag tag{};
                        if (!parse_tag_at(blk, off, tag))
                        {
                            tag_ok = false;
                            break;
                        }
                        ++tag_count;
                        if ((tag.flags & jbd2::flag_last_tag) != 0U)
                        {
                            break;
                        }
                    }
                    if (!tag_ok)
                    {
                        break;
                    }
                    cur = wrap_next(cur);
                    ++scanned;
                    for (uint32_t t = 0U; t < tag_count && scanned < max_scan; ++t)
                    {
                        cur = wrap_next(cur);
                        ++scanned;
                    }
                }
                else if (btype == jbd2::blocktype_revoke)
                {
                    if (has_csum && !verify_jbd2_block_tail_checksum(j_csum_seed, blk))
                    {
                        break;
                    }
                    cur = wrap_next(cur);
                    ++scanned;
                }
                else if (btype == jbd2::blocktype_commit)
                {
                    if (has_csum && !verify_jbd2_commit_checksum(j_csum_seed, blk))
                    {
                        break;
                    }
                    any_committed = true;
                    last_committed_seq = expected_seq;
                    ++expected_seq;
                    cur = wrap_next(cur);
                    ++scanned;
                }
                else
                {
                    break;
                }
            }
        }

        // ── PASS 2: REVOKE table collection ──────────────────────────────────
        for (auto& entry : m_arena.jbd2_revokes)
        {
            entry = jbd2_revoke_entry{};
        }
        if (any_committed)
        {
            uint32_t cur = m_journal.start;
            uint32_t expected_seq = m_journal.sequence;
            uint32_t scanned = 0U;

            while (scanned < max_scan && expected_seq <= last_committed_seq)
            {
                err = read_jblk(cur, m_arena.dir_block);
                if (err != core::error::ok)
                {
                    return err;
                }
                const std::span<const uint8_t> blk(m_arena.dir_block.data(), m_block_size);
                const uint32_t btype = core::read_be32_unchecked(blk.data() + 4U);

                if (btype == jbd2::blocktype_descriptor)
                {
                    std::size_t off = 12U;
                    uint32_t tag_count = 0U;
                    while (off + tag_base_size <= desc_limit)
                    {
                        parsed_tag tag{};
                        if (!parse_tag_at(blk, off, tag))
                        {
                            return core::error::corrupt_metadata;
                        }
                        ++tag_count;
                        if ((tag.flags & jbd2::flag_last_tag) != 0U)
                        {
                            break;
                        }
                    }
                    cur = wrap_next(cur);
                    ++scanned;
                    for (uint32_t t = 0U; t < tag_count; ++t)
                    {
                        cur = wrap_next(cur);
                        ++scanned;
                    }
                }
                else if (btype == jbd2::blocktype_revoke)
                {
                    const uint32_t r_count = core::read_be32_unchecked(blk.data() + 12U);
                    const std::size_t rec_sz = is_64 ? 8U : 4U;
                    if (r_count < 16U || r_count > desc_limit || ((r_count - 16U) % rec_sz) != 0U)
                    {
                        return core::error::corrupt_metadata;
                    }
                    for (std::size_t off = 16U; off < r_count; off += rec_sz)
                    {
                        const uint64_t rblk =
                            is_64 ? core::read_be64_unchecked(blk.data() + off)
                                  : static_cast<uint64_t>(
                                        core::read_be32_unchecked(blk.data() + off));
                        bool inserted = false;
                        for (auto& entry : m_arena.jbd2_revokes)
                        {
                            if (entry.in_use && entry.fs_block == rblk)
                            {
                                if (expected_seq > entry.trans_id)
                                {
                                    entry.trans_id = expected_seq;
                                }
                                inserted = true;
                                break;
                            }
                        }
                        if (!inserted)
                        {
                            for (auto& entry : m_arena.jbd2_revokes)
                            {
                                if (!entry.in_use)
                                {
                                    entry.in_use = true;
                                    entry.fs_block = rblk;
                                    entry.trans_id = expected_seq;
                                    inserted = true;
                                    break;
                                }
                            }
                        }
                        if (!inserted)
                        {
                            return core::error::no_space;
                        }
                    }
                    cur = wrap_next(cur);
                    ++scanned;
                }
                else if (btype == jbd2::blocktype_commit)
                {
                    ++expected_seq;
                    cur = wrap_next(cur);
                    ++scanned;
                }
                else
                {
                    break;
                }
            }
        }

        // ── PASS 3: REPLAY committed non-revoked blocks ──────────────────────
        if (any_committed)
        {
            uint32_t cur = m_journal.start;
            uint32_t expected_seq = m_journal.sequence;
            uint32_t scanned = 0U;

            while (scanned < max_scan && expected_seq <= last_committed_seq)
            {
                err = read_jblk(cur, m_arena.dir_block);
                if (err != core::error::ok)
                {
                    return err;
                }
                const std::span<const uint8_t> blk(m_arena.dir_block.data(), m_block_size);
                const uint32_t btype = core::read_be32_unchecked(blk.data() + 4U);

                if (btype == jbd2::blocktype_descriptor)
                {
                    cur = wrap_next(cur);
                    ++scanned;

                    std::size_t off = 12U;
                    while (off + tag_base_size <= desc_limit)
                    {
                        parsed_tag tag{};
                        if (!parse_tag_at(blk, off, tag))
                        {
                            return core::error::corrupt_metadata;
                        }

                        // Check revoke table
                        bool revoked = false;
                        for (const auto& r : m_arena.jbd2_revokes)
                        {
                            if (r.in_use && r.fs_block == tag.fs_block &&
                                r.trans_id >= expected_seq)
                            {
                                revoked = true;
                                break;
                            }
                        }

                        if (!revoked)
                        {
                            if (tag.fs_block >= m_sb.blocks_count)
                            {
                                return core::error::corrupt_metadata;
                            }
                            err = read_jblk(cur, m_arena.bitmap_block);
                            if (err != core::error::ok)
                            {
                                return err;
                            }
                            const std::span<uint8_t> dblk(m_arena.bitmap_block.data(),
                                                          m_block_size);
                            if (has_csum)
                            {
                                uint8_t be_seq[4]{};
                                (void)core::store_be32(be_seq, 0U, expected_seq);
                                uint32_t crc = crc32c_raw(j_csum_seed, be_seq);
                                crc = crc32c_raw(crc, dblk);
                                const uint32_t expected_csum = csum_v3 ? crc : (crc & 0xFFFFU);
                                if (expected_csum != tag.checksum)
                                {
                                    return core::error::corrupt_metadata;
                                }
                            }
                            if ((tag.flags & jbd2::flag_escape) != 0U)
                            {
                                (void)core::store_be32(dblk, 0U, k_jbd2_magic);
                            }
                            err = write_block(tag.fs_block, dblk);
                            if (err != core::error::ok)
                            {
                                return err;
                            }
                        }

                        cur = wrap_next(cur);
                        ++scanned;
                        if ((tag.flags & jbd2::flag_last_tag) != 0U)
                        {
                            break;
                        }
                    }
                }
                else if (btype == jbd2::blocktype_revoke)
                {
                    cur = wrap_next(cur);
                    ++scanned;
                }
                else if (btype == jbd2::blocktype_commit)
                {
                    ++expected_seq;
                    cur = wrap_next(cur);
                    ++scanned;
                }
                else
                {
                    break;
                }
            }
        }
    }

    // Sync replayed data blocks before clearing journal superblock
    err = m_dev.sync();
    if (err != core::error::ok)
    {
        return err;
    }

    // Clear JBD2 superblock s_start and advance s_sequence
    uint64_t j_block0 = 0U;
    err = map_block(j_ino, 0U, j_block0);
    if (err != core::error::ok || j_block0 == 0U)
    {
        return (err != core::error::ok) ? err : core::error::corrupt_metadata;
    }
    err = read_block(j_block0, m_arena.dir_block);
    if (err != core::error::ok)
    {
        return err;
    }
    const std::span<uint8_t> jsb_buf(m_arena.dir_block.data(), m_block_size);
    const uint32_t new_seq = any_committed ? (last_committed_seq + 1U) : m_journal.sequence;
    (void)core::store_be32(jsb_buf, 0x18U, new_seq);
    (void)core::store_be32(jsb_buf, 0x1CU, 0U);
    if (has_csum)
    {
        const uint32_t csum = compute_jbd2_superblock_checksum(jsb_buf);
        (void)core::store_be32(jsb_buf, 0xFCU, csum);
        m_journal.checksum = csum;
    }
    err = write_block(j_block0, jsb_buf);
    if (err != core::error::ok)
    {
        return err;
    }

    m_journal.sequence = new_seq;
    m_journal.start = 0U;
    m_journal.dirty = false;

    // Re-read primary ext4 superblock (in case replay updated it), clear INCOMPAT_RECOVER, flush
    err = read_bytes_raw(k_superblock_offset, m_arena.superblock_buf);
    if (err != core::error::ok)
    {
        return err;
    }
    if (!parse_superblock(m_arena.superblock_buf, m_sb))
    {
        return core::error::corrupt_metadata;
    }
    m_sb.feature_incompat &= ~incompat_flags::recover;
    if (m_sb.has_metadata_csum())
    {
        m_csum_seed = compute_csum_seed(m_sb);
    }
    err = flush_superblock();
    if (err != core::error::ok)
    {
        return err;
    }
    return m_dev.sync();
}

// ── JBD2 write transactions & compound batching ──────────────────────────────

std::size_t ext_volume::tx_capacity() const noexcept
{
    return std::min(m_arena.jbd2_tx_fs_blocks.size(), m_arena.jbd2_tx_data.size());
}

std::size_t ext_volume::tx_flush_threshold() const noexcept
{
    const std::size_t cap = tx_capacity();
    const std::size_t headroom = std::min<std::size_t>(6U, cap / 2U);
    return (cap > headroom) ? (cap - headroom) : 1U;
}

core::error ext_volume::set_compound_batching(bool enabled) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (enabled)
    {
        m_compound_batching = true;
        return core::error::ok;
    }
    m_compound_batching = false;
    if (m_tx_active)
    {
        return jbd2_commit_and_checkpoint();
    }
    return core::error::ok;
}

core::error ext_volume::begin_compound_tx() noexcept
{
    const core::error err = set_compound_batching(true);
    if (err != core::error::ok)
    {
        return err;
    }
    if (jbd2_journaling_active() && !m_tx_active)
    {
        return jbd2_begin_tx();
    }
    return core::error::ok;
}

core::error ext_volume::commit_compound_tx() noexcept
{
    return set_compound_batching(false);
}

bool ext_volume::jbd2_journaling_active() const noexcept
{
    return m_mounted && !m_read_only && m_sb.has_journal() && m_journal.present && m_journal.valid;
}

uint32_t ext_volume::jbd2_wrap_next(uint32_t blk) const noexcept
{
    return (blk + 1U >= m_journal.maxlen) ? m_journal.first : (blk + 1U);
}

bool ext_volume::jbd2_needs_flush() const noexcept
{
    if (!m_tx_active)
    {
        return false;
    }
    if (m_tx_count >= tx_flush_threshold())
    {
        return true;
    }
    const uint64_t end_pos =
        static_cast<uint64_t>(m_j_head) + static_cast<uint64_t>(m_tx_count) + 2ULL;
    return end_pos >= static_cast<uint64_t>(m_journal.maxlen);
}

core::error ext_volume::jbd2_begin_tx() noexcept
{
    if (!jbd2_journaling_active())
    {
        return core::error::unsupported;
    }
    if (tx_capacity() < ext_arena::k_min_jbd2_tx_blocks)
    {
        return core::error::invalid_argument;
    }
    if (m_tx_active)
    {
        return core::error::busy;
    }
    if (m_j_head < m_journal.first || m_j_head >= m_journal.maxlen)
    {
        m_j_head = m_journal.first;
        m_j_tail = m_journal.first;
    }
    m_tx_active = true;
    m_tx_committed = false;
    m_tx_count = 0U;
    m_tx_saved_sb = m_sb;
    return core::error::ok;
}

core::error ext_volume::jbd2_journal_block(uint64_t fs_block, const uint8_t* data) noexcept
{
    if (!m_tx_active || data == nullptr)
    {
        return core::error::invalid_argument;
    }
    if (fs_block >= m_sb.blocks_count)
    {
        return core::error::out_of_range;
    }
    for (std::size_t i = 0U; i < m_tx_count; ++i)
    {
        if (m_arena.jbd2_tx_fs_blocks[i] == fs_block)
        {
            std::memcpy(m_arena.jbd2_tx_data[i].data(), data, m_block_size);
            return core::error::ok;
        }
    }
    if (m_tx_count >= tx_capacity())
    {
        return core::error::no_space;
    }
    m_arena.jbd2_tx_fs_blocks[m_tx_count] = fs_block;
    std::memcpy(m_arena.jbd2_tx_data[m_tx_count].data(), data, m_block_size);
    ++m_tx_count;
    return core::error::ok;
}

void ext_volume::jbd2_abort_tx() noexcept
{
    if (!m_tx_active)
    {
        return;
    }
    m_sb = m_tx_saved_sb;
    serialize_superblock(m_sb, m_arena.superblock_buf);
    m_tx_active = false;
    m_tx_committed = false;
    m_tx_count = 0U;
}

core::error ext_volume::jbd2_commit_tx() noexcept
{
    if (!m_tx_active)
    {
        return core::error::invalid_argument;
    }
    if (m_tx_count == 0U)
    {
        m_tx_active = false;
        m_tx_committed = false;
        return core::error::ok;
    }

    if (m_j_head < m_journal.first || m_j_head >= m_journal.maxlen)
    {
        m_j_head = m_journal.first;
    }
    const uint32_t tx_start = m_j_head;
    const uint32_t tx_seq = m_journal.sequence;
    const uint32_t needed_jblks = static_cast<uint32_t>(m_tx_count) + 2U;
    if (m_journal.maxlen <= m_journal.first || needed_jblks > (m_journal.maxlen - m_journal.first))
    {
        return core::error::no_space;
    }

    const bool has_csum = m_journal.has_csum();
    const bool csum_v3 = m_journal.has_csum_v3();
    const bool is_64 = m_journal.is_64bit();
    const uint32_t j_csum_seed =
        crc32c_raw(~uint32_t{0U}, std::span<const uint8_t>(m_journal.uuid.data(), 16U));
    const std::size_t tag_size = csum_v3 ? 16U : (is_64 ? 12U : 8U);
    const std::size_t desc_limit = has_csum ? (m_block_size - 4U) : m_block_size;
    if (12U + m_tx_count * tag_size > desc_limit)
    {
        return core::error::no_space;
    }

    auto write_jblk = [&](uint32_t jblk, std::span<const uint8_t> src) noexcept -> core::error
    {
        uint64_t phys = 0U;
        const core::error merr = map_block(m_journal_ino, jblk, phys);
        if (merr != core::error::ok)
        {
            return merr;
        }
        if (phys == 0U || phys >= m_sb.blocks_count)
        {
            return core::error::corrupt_metadata;
        }
        return write_block_raw(phys, src);
    };

    // 1. Mark JBD2 superblock active (s_start = tx_start, s_sequence = tx_seq) and set
    //    INCOMPAT_RECOVER on the on-disk primary superblock before writing journal records.
    uint64_t j_block0 = 0U;
    core::error err = map_block(m_journal_ino, 0U, j_block0);
    if (err != core::error::ok || j_block0 == 0U)
    {
        return (err != core::error::ok) ? err : core::error::corrupt_metadata;
    }
    err = read_block_raw(j_block0, m_arena.jbd2_scratch);
    if (err != core::error::ok)
    {
        return err;
    }
    const std::span<uint8_t> jsb_buf(m_arena.jbd2_scratch.data(), m_block_size);
    (void)core::store_be32(jsb_buf, 0x18U, tx_seq);
    (void)core::store_be32(jsb_buf, 0x1CU, tx_start);
    if (has_csum)
    {
        const uint32_t csum = compute_jbd2_superblock_checksum(jsb_buf);
        (void)core::store_be32(jsb_buf, 0xFCU, csum);
        m_journal.checksum = csum;
    }
    err = write_block_raw(j_block0, jsb_buf);
    if (err != core::error::ok)
    {
        return err;
    }

    // Set INCOMPAT_RECOVER on current on-disk pre-transaction primary superblock
    const std::span<uint8_t> sb_raw(m_arena.jbd2_scratch.data(), k_superblock_size);
    err = read_bytes_raw(k_superblock_offset, sb_raw);
    if (err != core::error::ok)
    {
        return err;
    }
    uint32_t disk_incompat = core::read_le32_unchecked(sb_raw.data() + 0x60U);
    if ((disk_incompat & incompat_flags::recover) == 0U)
    {
        disk_incompat |= incompat_flags::recover;
        (void)core::store_le32(sb_raw, 0x60U, disk_incompat);
        if (m_sb.has_metadata_csum())
        {
            const uint32_t sb_csum = compute_superblock_checksum(sb_raw);
            (void)core::store_le32(sb_raw, 0x3FCU, sb_csum);
        }
        err = write_bytes_raw(k_superblock_offset, sb_raw);
        if (err != core::error::ok)
        {
            return err;
        }
    }

    // Also keep INCOMPAT_RECOVER set in staged superblock block until checkpoint completes
    const uint64_t sb_block = (m_block_size == k_min_block_size) ? 1U : 0U;
    const std::size_t sb_off = (m_block_size == k_min_block_size) ? 0U : k_superblock_offset;
    for (std::size_t i = 0U; i < m_tx_count; ++i)
    {
        if (m_arena.jbd2_tx_fs_blocks[i] == sb_block)
        {
            const std::span<uint8_t> staged_sb(m_arena.jbd2_tx_data[i].data() + sb_off,
                                               k_superblock_size);
            uint32_t staged_incompat = core::read_le32_unchecked(staged_sb.data() + 0x60U);
            staged_incompat |= incompat_flags::recover;
            (void)core::store_le32(staged_sb, 0x60U, staged_incompat);
            if (m_sb.has_metadata_csum())
            {
                const uint32_t csum = compute_superblock_checksum(staged_sb);
                (void)core::store_le32(staged_sb, 0x3FCU, csum);
            }
            break;
        }
    }

    // Flush data=ordered payload blocks + s_start + INCOMPAT_RECOVER before writing tx records
    err = m_dev.sync();
    if (err != core::error::ok)
    {
        return err;
    }

    // 2. Build and write JBD2_DESCRIPTOR_BLOCK at tx_start
    std::memset(m_arena.jbd2_scratch.data(), 0, m_block_size);
    const std::span<uint8_t> desc(m_arena.jbd2_scratch.data(), m_block_size);
    (void)core::store_be32(desc, 0U, k_jbd2_magic);
    (void)core::store_be32(desc, 4U, jbd2::blocktype_descriptor);
    (void)core::store_be32(desc, 8U, tx_seq);

    std::size_t off = 12U;
    for (std::size_t i = 0U; i < m_tx_count; ++i)
    {
        const uint64_t fs_blk = m_arena.jbd2_tx_fs_blocks[i];
        const uint8_t* blk_ptr = m_arena.jbd2_tx_data[i].data();
        const bool escape = (core::read_be32_unchecked(blk_ptr) == k_jbd2_magic);

        uint32_t flags = jbd2::flag_same_uuid;
        if (escape)
        {
            flags |= jbd2::flag_escape;
        }
        if (i + 1U == m_tx_count)
        {
            flags |= jbd2::flag_last_tag;
        }

        uint32_t tag_csum = 0U;
        if (has_csum)
        {
            uint8_t be_seq[4]{};
            (void)core::store_be32(be_seq, 0U, tx_seq);
            uint32_t crc = crc32c_raw(j_csum_seed, be_seq);
            if (escape)
            {
                const uint8_t zero4[4]{0U, 0U, 0U, 0U};
                crc = crc32c_raw(crc, zero4);
                crc = crc32c_raw(crc, std::span<const uint8_t>(blk_ptr + 4U, m_block_size - 4U));
            }
            else
            {
                crc = crc32c_raw(crc, std::span<const uint8_t>(blk_ptr, m_block_size));
            }
            tag_csum = csum_v3 ? crc : (crc & 0xFFFFU);
        }

        if (csum_v3)
        {
            (void)core::store_be32(desc, off + 0U, static_cast<uint32_t>(fs_blk & 0xFFFFFFFFU));
            (void)core::store_be32(desc, off + 4U, flags);
            (void)core::store_be32(desc, off + 8U, static_cast<uint32_t>(fs_blk >> 32U));
            (void)core::store_be32(desc, off + 12U, tag_csum);
        }
        else if (is_64)
        {
            (void)core::store_be32(desc, off + 0U, static_cast<uint32_t>(fs_blk & 0xFFFFFFFFU));
            (void)core::store_be16(desc, off + 4U, static_cast<uint16_t>(tag_csum & 0xFFFFU));
            (void)core::store_be16(desc, off + 6U, static_cast<uint16_t>(flags & 0xFFFFU));
            (void)core::store_be32(desc, off + 8U, static_cast<uint32_t>(fs_blk >> 32U));
        }
        else
        {
            (void)core::store_be32(desc, off + 0U, static_cast<uint32_t>(fs_blk & 0xFFFFFFFFU));
            (void)core::store_be16(desc, off + 4U, static_cast<uint16_t>(tag_csum & 0xFFFFU));
            (void)core::store_be16(desc, off + 6U, static_cast<uint16_t>(flags & 0xFFFFU));
        }
        off += tag_size;
    }

    if (has_csum)
    {
        const uint32_t tail_csum = crc32c_raw(j_csum_seed, desc);
        (void)core::store_be32(desc, m_block_size - 4U, tail_csum);
    }

    uint32_t cur_jblk = tx_start;
    err = write_jblk(cur_jblk, desc);
    if (err != core::error::ok)
    {
        return err;
    }

    // 3. Write all journaled metadata blocks (escaping 0xC03B3998 magic if present)
    for (std::size_t i = 0U; i < m_tx_count; ++i)
    {
        cur_jblk = jbd2_wrap_next(cur_jblk);
        const uint8_t* blk_ptr = m_arena.jbd2_tx_data[i].data();
        if (core::read_be32_unchecked(blk_ptr) == k_jbd2_magic)
        {
            std::memcpy(m_arena.jbd2_scratch.data(), blk_ptr, m_block_size);
            std::memset(m_arena.jbd2_scratch.data(), 0, 4U);
            err = write_jblk(cur_jblk,
                             std::span<const uint8_t>(m_arena.jbd2_scratch.data(), m_block_size));
        }
        else
        {
            err = write_jblk(cur_jblk, std::span<const uint8_t>(blk_ptr, m_block_size));
        }
        if (err != core::error::ok)
        {
            return err;
        }
    }

    // Sync descriptor + journaled blocks before writing commit block
    err = m_dev.sync();
    if (err != core::error::ok)
    {
        return err;
    }

    // 4. Build and write JBD2_COMMIT_BLOCK
    std::memset(m_arena.jbd2_scratch.data(), 0, m_block_size);
    const std::span<uint8_t> com(m_arena.jbd2_scratch.data(), m_block_size);
    (void)core::store_be32(com, 0U, k_jbd2_magic);
    (void)core::store_be32(com, 4U, jbd2::blocktype_commit);
    (void)core::store_be32(com, 8U, tx_seq);
    if (has_csum)
    {
        const uint32_t com_csum = crc32c_raw(j_csum_seed, com);
        (void)core::store_be32(com, 0x10U, com_csum);
    }

    cur_jblk = jbd2_wrap_next(cur_jblk);
    err = write_jblk(cur_jblk, com);
    if (err != core::error::ok)
    {
        return err;
    }

    // Sync commit block — transaction is now durably committed!
    err = m_dev.sync();
    if (err != core::error::ok)
    {
        return err;
    }

    m_j_head = jbd2_wrap_next(cur_jblk);
    m_journal.start = tx_start;
    m_journal.dirty = true;
    m_tx_committed = true;
    return core::error::ok;
}

core::error ext_volume::jbd2_checkpoint_and_reset() noexcept
{
    if (!m_tx_active || !m_tx_committed)
    {
        return core::error::invalid_argument;
    }

    // 1. Write all committed metadata blocks to their home filesystem locations
    for (std::size_t i = 0U; i < m_tx_count; ++i)
    {
        const core::error err =
            write_block_raw(m_arena.jbd2_tx_fs_blocks[i],
                            std::span<const uint8_t>(m_arena.jbd2_tx_data[i].data(), m_block_size));
        if (err != core::error::ok)
        {
            return err;
        }
    }

    core::error err = m_dev.sync();
    if (err != core::error::ok)
    {
        return err;
    }

    // 2. Clear JBD2 superblock s_start and advance s_sequence
    uint64_t j_block0 = 0U;
    err = map_block(m_journal_ino, 0U, j_block0);
    if (err != core::error::ok || j_block0 == 0U)
    {
        return (err != core::error::ok) ? err : core::error::corrupt_metadata;
    }
    err = read_block_raw(j_block0, m_arena.jbd2_scratch);
    if (err != core::error::ok)
    {
        return err;
    }
    const std::span<uint8_t> jsb_buf(m_arena.jbd2_scratch.data(), m_block_size);
    const uint32_t next_seq = m_journal.sequence + 1U;
    (void)core::store_be32(jsb_buf, 0x18U, next_seq);
    (void)core::store_be32(jsb_buf, 0x1CU, 0U);
    if (m_journal.has_csum())
    {
        const uint32_t csum = compute_jbd2_superblock_checksum(jsb_buf);
        (void)core::store_be32(jsb_buf, 0xFCU, csum);
        m_journal.checksum = csum;
    }
    err = write_block_raw(j_block0, jsb_buf);
    if (err != core::error::ok)
    {
        return err;
    }

    m_journal.sequence = next_seq;
    m_journal.start = 0U;
    m_journal.dirty = false;

    // 3. Clear INCOMPAT_RECOVER on primary ext4 superblock and flush
    m_sb.feature_incompat &= ~incompat_flags::recover;
    serialize_superblock(m_sb, m_arena.superblock_buf);
    err = write_bytes_raw(k_superblock_offset, m_arena.superblock_buf);
    if (err != core::error::ok)
    {
        return err;
    }

    err = m_dev.sync();
    if (err != core::error::ok)
    {
        return err;
    }

    m_j_tail = m_j_head;
    m_tx_active = false;
    m_tx_committed = false;
    m_tx_count = 0U;
    return core::error::ok;
}

core::error ext_volume::jbd2_commit_and_checkpoint() noexcept
{
    if (!m_tx_active)
    {
        return core::error::ok;
    }
    if (m_tx_count == 0U)
    {
        m_tx_active = false;
        m_tx_committed = false;
        return core::error::ok;
    }
    core::error err = jbd2_commit_tx();
    if (err != core::error::ok)
    {
        jbd2_abort_tx();
        return err;
    }
    err = jbd2_checkpoint_and_reset();
    if (err != core::error::ok)
    {
        m_tx_active = false;
        m_tx_committed = false;
        m_tx_count = 0U;
        return err;
    }
    return core::error::ok;
}

core::error ext_volume::mount(bool read_only) noexcept
{
    if (m_mounted)
    {
        return core::error::already_mounted;
    }
    if (tx_capacity() < ext_arena::k_min_jbd2_tx_blocks)
    {
        return core::error::invalid_argument;
    }
    if (!m_dev.is_present())
    {
        return core::error::device_not_ready;
    }

    const block::block_device_info dev_info = m_dev.info();
    if (!is_power_of_two(dev_info.sector_size) ||
        dev_info.capacity_bytes() < (k_superblock_offset + k_superblock_size))
    {
        return core::error::corrupt_metadata;
    }
    m_sector_size = dev_info.sector_size;

    core::error err = read_bytes_raw(k_superblock_offset, m_arena.superblock_buf);
    if (err != core::error::ok)
    {
        return err;
    }

    superblock sb{};
    if (!parse_superblock(m_arena.superblock_buf, sb))
    {
        return core::error::corrupt_metadata;
    }

    if (sb.magic != k_ext_magic)
    {
        return core::error::corrupt_metadata;
    }
    if (sb.log_block_size > k_max_log_block_size)
    {
        return core::error::unsupported;
    }
    const uint32_t bsz = sb.block_size();
    if (bsz < k_min_block_size || bsz > ext_arena::k_max_block_size)
    {
        return core::error::unsupported;
    }
    if (sb.blocks_per_group == 0U || sb.inodes_per_group == 0U || sb.inodes_count == 0U ||
        sb.blocks_count == 0U || sb.first_data_block >= sb.blocks_count)
    {
        return core::error::corrupt_metadata;
    }
    if ((bsz == 1024U && sb.first_data_block != 1U) || (bsz > 1024U && sb.first_data_block != 0U))
    {
        return core::error::corrupt_metadata;
    }
    if (sb.blocks_count * static_cast<uint64_t>(bsz) > dev_info.capacity_bytes())
    {
        return core::error::corrupt_metadata;
    }
    if (sb.inode_size < k_inode_size_rev0 || sb.inode_size > bsz || !is_power_of_two(sb.inode_size))
    {
        return core::error::corrupt_metadata;
    }
    if (sb.blocks_per_group > bsz * 8U || sb.inodes_per_group > bsz * 8U)
    {
        return core::error::corrupt_metadata;
    }

    // Strict feature-flag compatibility enforcement
    if ((sb.feature_incompat & ~incompat_flags::k_supported_ro_mask) != 0U)
    {
        return core::error::unsupported;
    }

    if (!read_only)
    {
        if (dev_info.read_only)
        {
            return core::error::read_only;
        }
        if ((sb.feature_incompat & ~incompat_flags::k_supported_rw_mask) != 0U)
        {
            return core::error::read_only;
        }
        if ((sb.feature_ro_compat & ~ro_compat_flags::k_supported_rw_mask) != 0U)
        {
            return core::error::read_only;
        }
    }

    // Verify metadata CRC32c on primary superblock if enabled
    uint32_t csum_seed = 0U;
    if (sb.has_metadata_csum())
    {
        if (sb.checksum_type != k_checksum_crc32c)
        {
            return core::error::unsupported;
        }
        if (!verify_superblock_checksum(m_arena.superblock_buf))
        {
            return core::error::corrupt_metadata;
        }
        csum_seed = compute_csum_seed(sb);
    }

    const uint64_t usable_blocks = sb.blocks_count - sb.first_data_block;
    const uint64_t groups_u64 = div_ceil_u64(usable_blocks, sb.blocks_per_group);
    if (groups_u64 == 0U || groups_u64 > UINT32_MAX)
    {
        return core::error::corrupt_metadata;
    }
    const uint32_t groups = static_cast<uint32_t>(groups_u64);
    if (static_cast<uint64_t>(groups) * static_cast<uint64_t>(sb.inodes_per_group) !=
        static_cast<uint64_t>(sb.inodes_count))
    {
        return core::error::corrupt_metadata;
    }

    // Commit geometry temporarily so helpers can validate backup SB, BGD, root inode, and journal
    m_sb = sb;
    m_read_only = read_only || dev_info.read_only;
    m_block_size = bsz;
    m_sectors_per_block = (m_sector_size <= m_block_size) ? (m_block_size / m_sector_size) : 1U;
    m_group_count = groups;
    m_gdt_start_block = sb.first_data_block + 1U;
    m_csum_seed = csum_seed;
    m_ptrs_per_block = m_block_size / 4U;

    // Validate backup superblock if multi-group
    err = validate_backup_superblock();
    if (err != core::error::ok)
    {
        m_sb = superblock{};
        return err;
    }

    // Re-read primary superblock into m_arena.superblock_buf (preserved for RW flushes)
    err = read_bytes_raw(k_superblock_offset, m_arena.superblock_buf);
    if (err != core::error::ok)
    {
        m_sb = superblock{};
        return err;
    }

    // Inspect JBD2 journal if present
    err = inspect_journal();
    if (err != core::error::ok)
    {
        m_sb = superblock{};
        return err;
    }

    const bool needs_recovery = ((m_sb.feature_incompat & incompat_flags::recover) != 0U) ||
                                (m_journal.present && m_journal.dirty);

    if (!m_read_only && needs_recovery)
    {
        if (!m_journal.present)
        {
            m_sb = superblock{};
            return core::error::corrupt_metadata;
        }
        err = replay_journal();
        if (err != core::error::ok)
        {
            m_sb = superblock{};
            return err;
        }
    }

    // Validate group 0 descriptor and root inode (after any journal replay)
    block_group_desc bgd0{};
    err = read_bgd(0U, bgd0);
    if (err != core::error::ok)
    {
        m_sb = superblock{};
        return err;
    }
    inode root_ino{};
    err = read_inode(k_root_inode, root_ino);
    if (err != core::error::ok || !root_ino.is_dir())
    {
        m_sb = superblock{};
        return (err != core::error::ok) ? err : core::error::corrupt_metadata;
    }

    m_files = {};
    m_dirs = {};
    m_tx_active = false;
    m_tx_committed = false;
    m_compound_batching = false;
    m_tx_count = 0U;
    m_j_head = (m_journal.present && m_journal.valid) ? m_journal.first : 0U;
    m_j_tail = m_j_head;
    m_mounted = true;
    return core::error::ok;
}

core::error ext_volume::unmount() noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    core::error err = core::error::ok;
    if (!m_read_only)
    {
        err = sync_volume();
    }
    m_files = {};
    m_dirs = {};
    m_mounted = false;
    m_read_only = false;
    m_journal = jbd2_superblock{};
    m_journal_ino = inode{};
    m_tx_active = false;
    m_tx_committed = false;
    m_compound_batching = false;
    m_tx_count = 0U;
    m_j_head = 0U;
    m_j_tail = 0U;
    return err;
}

bool ext_volume::is_mounted() const noexcept
{
    return m_mounted;
}

core::error ext_volume::format(partition::destructive_authorization auth) noexcept
{
    return format_impl(auth, false, false);
}

core::error ext_volume::format_ext4(partition::destructive_authorization auth,
                                    bool enable_journal) noexcept
{
    return format_impl(auth, true, enable_journal);
}

core::error ext_volume::format_impl(partition::destructive_authorization auth, bool ext4_mode,
                                    bool enable_journal) noexcept
{
    if (!auth.confirmed)
    {
        return core::error::authorization_required;
    }
    if (m_mounted)
    {
        return core::error::busy;
    }
    if (!m_dev.is_present())
    {
        return core::error::device_not_ready;
    }
    const block::block_device_info dev_info = m_dev.info();
    if (dev_info.read_only)
    {
        return core::error::read_only;
    }
    if (!is_power_of_two(dev_info.sector_size) ||
        dev_info.sector_size > ext_arena::k_max_block_size)
    {
        return core::error::unsupported;
    }

    const uint64_t cap = dev_info.capacity_bytes();
    if (cap < 65536U)
    {
        return core::error::no_space;
    }

    // JBD2 requires at least 1024 blocks for e2fsck compatibility; use 1 KiB blocks below 8 MiB
    // when journaling is enabled so 2 MiB and 4 MiB images have room for a 1024-block (1 MiB)
    // journal.
    const bool use_journal = ext4_mode && enable_journal;
    const uint64_t bsz_threshold =
        use_journal ? (8ULL * 1024ULL * 1024ULL) : (4ULL * 1024ULL * 1024ULL);
    const uint32_t log_bsz = (cap < bsz_threshold) ? 0U : 2U;
    const uint32_t bsz = k_min_block_size << log_bsz;
    const uint32_t first_data_block = (bsz == 1024U) ? 1U : 0U;
    const uint32_t blocks_per_group = bsz * 8U;
    const uint16_t inode_size = ext4_mode ? k_inode_size_ext4 : k_inode_size_rev0;
    const uint16_t desc_size = ext4_mode ? k_bgd_size_64 : k_bgd_size_32;
    const uint32_t inodes_per_block = bsz / inode_size;
    constexpr uint32_t k_default_journal_blocks = 1024U;
    const uint32_t journal_blocks = use_journal ? k_default_journal_blocks : 0U;

    uint64_t total_blocks_u64 = cap / bsz;
    if (total_blocks_u64 > UINT32_MAX)
    {
        total_blocks_u64 = UINT32_MAX;
    }
    if (total_blocks_u64 <= first_data_block + 16U + journal_blocks)
    {
        return core::error::no_space;
    }

    uint32_t total_blocks = static_cast<uint32_t>(total_blocks_u64);
    uint32_t usable_blocks = total_blocks - first_data_block;
    uint32_t group_count = static_cast<uint32_t>(div_ceil_u64(usable_blocks, blocks_per_group));

    // Compute inodes per group (balanced for embedded and desktop images)
    const uint32_t avg_group_blocks =
        (usable_blocks < blocks_per_group) ? usable_blocks : blocks_per_group;
    uint32_t inodes_per_group = avg_group_blocks / 4U;
    if (inodes_per_group < 16U)
    {
        inodes_per_group = 16U;
    }
    inodes_per_group =
        ((inodes_per_group + inodes_per_block - 1U) / inodes_per_block) * inodes_per_block;
    if (inodes_per_group > bsz * 8U)
    {
        inodes_per_group = bsz * 8U;
    }
    uint32_t inode_table_blocks = inodes_per_group / inodes_per_block;

    // Ensure every group (including the last) has enough blocks for metadata + at least 4 data
    // blocks
    uint32_t gdt_blocks =
        static_cast<uint32_t>(div_ceil_u64(static_cast<uint64_t>(group_count) * desc_size, bsz));
    while (group_count > 1U)
    {
        const uint32_t last_g = group_count - 1U;
        const uint32_t last_group_blocks = usable_blocks - last_g * blocks_per_group;
        const uint32_t last_meta =
            (is_sparse_super_group(last_g) ? (1U + gdt_blocks) : 0U) + 2U + inode_table_blocks;
        if (last_group_blocks >= last_meta + 4U)
        {
            break;
        }
        // Trim runt last group
        total_blocks = first_data_block + last_g * blocks_per_group;
        usable_blocks = total_blocks - first_data_block;
        --group_count;
        gdt_blocks = static_cast<uint32_t>(
            div_ceil_u64(static_cast<uint64_t>(group_count) * desc_size, bsz));
    }

    const uint32_t g0_meta = 1U + gdt_blocks + 2U + inode_table_blocks;
    const uint32_t g0_blocks = (group_count == 1U) ? usable_blocks : blocks_per_group;
    if (g0_blocks <= g0_meta + 2U + journal_blocks)
    {
        return core::error::no_space;
    }

    // Set up temporary geometry so block helpers work
    m_sector_size = dev_info.sector_size;
    m_block_size = bsz;
    m_sectors_per_block = (m_sector_size <= m_block_size) ? (m_block_size / m_sector_size) : 1U;
    m_group_count = group_count;
    m_gdt_start_block = first_data_block + 1U;
    m_read_only = false;
    m_tx_active = false;
    m_tx_committed = false;
    m_tx_count = 0U;

    m_sb = superblock{};
    m_sb.inodes_count = inodes_per_group * group_count;
    m_sb.blocks_count = total_blocks;
    m_sb.r_blocks_count = 0U;
    m_sb.first_data_block = first_data_block;
    m_sb.log_block_size = log_bsz;
    m_sb.log_cluster_size = log_bsz;
    m_sb.blocks_per_group = blocks_per_group;
    m_sb.clusters_per_group = blocks_per_group;
    m_sb.inodes_per_group = inodes_per_group;
    m_sb.max_mnt_count = 0xFFFFU;
    m_sb.magic = k_ext_magic;
    m_sb.state = k_state_valid_fs;
    m_sb.errors = k_errors_continue;
    m_sb.creator_os = k_os_linux;
    m_sb.rev_level = k_rev_dynamic;
    m_sb.first_ino = k_first_non_reserved_inode;
    m_sb.inode_size = inode_size;
    m_sb.feature_compat = use_journal ? compat_flags::has_journal : 0U;
    m_sb.journal_inum = use_journal ? k_journal_inode : 0U;
    m_sb.desc_size = desc_size;

    if (ext4_mode)
    {
        m_sb.feature_compat |= compat_flags::dir_index;
        m_sb.hash_seed = {0x41544C41U, 0x53455854U, 0x34485452U, 0x45455344U};
        m_sb.def_hash_version = dx_hash_version::half_md4;
        m_sb.flags = sb_flags::signed_dir_hash;
        m_sb.feature_incompat =
            incompat_flags::filetype | incompat_flags::extents | incompat_flags::bit64;
        m_sb.feature_ro_compat = ro_compat_flags::sparse_super | ro_compat_flags::large_file |
                                 ro_compat_flags::huge_file | ro_compat_flags::dir_nlink |
                                 ro_compat_flags::extra_isize | ro_compat_flags::metadata_csum;
        m_sb.min_extra_isize = 32U;
        m_sb.want_extra_isize = 32U;
        m_sb.checksum_type = k_checksum_crc32c;
    }
    else
    {
        m_sb.feature_incompat = incompat_flags::filetype;
        m_sb.feature_ro_compat = ro_compat_flags::sparse_super | ro_compat_flags::large_file;
    }

    // Deterministic non-zero UUID (v4-formatted)
    const uint8_t uuid_bytes[16] = {
        0x41U, 0x54U,
        0x4CU, 0x41U,
        0x53U, 0x45U,
        0x4DU, 0x58U,
        0x80U, static_cast<uint8_t>(ext4_mode ? 0x34U : 0x32U),
        0x45U, 0x58U,
        0x54U, static_cast<uint8_t>(ext4_mode ? 0x34U : 0x32U),
        0x00U, 0x01U,
    };
    std::memcpy(m_sb.uuid.data(), uuid_bytes, sizeof(uuid_bytes));
    std::memcpy(m_sb.volume_name.data(), ext4_mode ? "ATLAS_EXT4" : "ATLAS_EXT2", 10U);
    m_csum_seed = ext4_mode ? compute_csum_seed(m_sb) : 0U;

    // Zero boot area (first 1024 bytes)
    std::memset(m_arena.superblock_buf.data(), 0, k_superblock_size);
    core::error err = write_bytes_raw(0U, m_arena.superblock_buf);
    if (err != core::error::ok)
    {
        return err;
    }

    // Zero primary GDT blocks
    for (uint32_t i = 0U; i < gdt_blocks; ++i)
    {
        err = zero_block(m_gdt_start_block + i);
        if (err != core::error::ok)
        {
            return err;
        }
    }

    uint64_t total_free_blocks = 0U;
    uint32_t total_free_inodes = 0U;
    uint32_t root_dir_block = 0U;
    uint32_t journal_start_block = 0U;

    for (uint32_t g = 0U; g < group_count; ++g)
    {
        const uint32_t group_start = first_data_block + g * blocks_per_group;
        const uint32_t group_blocks =
            (g + 1U < group_count) ? blocks_per_group : (total_blocks - group_start);
        const bool has_super = is_sparse_super_group(g);
        const uint32_t overhead_sb_gdt = has_super ? (1U + gdt_blocks) : 0U;

        const uint32_t bb_block = group_start + overhead_sb_gdt;
        const uint32_t ib_block = bb_block + 1U;
        const uint32_t it_block = ib_block + 1U;
        const uint32_t meta_blocks = overhead_sb_gdt + 2U + inode_table_blocks;

        uint32_t used_blocks = meta_blocks;
        uint32_t used_inodes = 0U;
        uint32_t used_dirs = 0U;

        // Build block bitmap
        std::memset(m_arena.bitmap_block.data(), 0, bsz);
        const std::span<uint8_t> bbm(m_arena.bitmap_block.data(), bsz);
        for (uint32_t b = 0U; b < meta_blocks; ++b)
        {
            bitmap_set(bbm, b);
        }
        if (g == 0U)
        {
            root_dir_block = group_start + meta_blocks;
            bitmap_set(bbm, meta_blocks);
            ++used_blocks;
            if (use_journal)
            {
                journal_start_block = root_dir_block + 1U;
                for (uint32_t jb = 0U; jb < journal_blocks; ++jb)
                {
                    bitmap_set(bbm, meta_blocks + 1U + jb);
                }
                used_blocks += journal_blocks;
            }
            used_dirs = 1U;
        }
        // Pad trailing bits beyond group_blocks with 1 (required by e2fsck)
        for (uint32_t b = group_blocks; b < bsz * 8U; ++b)
        {
            bitmap_set(bbm, b);
        }
        const uint32_t bb_csum =
            ext4_mode ? compute_bitmap_checksum(m_csum_seed, bbm, blocks_per_group) : 0U;
        err = write_block(bb_block, bbm);
        if (err != core::error::ok)
        {
            return err;
        }

        // Build inode bitmap
        std::memset(m_arena.bitmap_block.data(), 0, bsz);
        const std::span<uint8_t> ibm(m_arena.bitmap_block.data(), bsz);
        if (g == 0U)
        {
            // Reserve inodes 1..10 (bits 0..9)
            for (uint32_t i = 0U; i < k_first_non_reserved_inode - 1U; ++i)
            {
                bitmap_set(ibm, i);
            }
            used_inodes = k_first_non_reserved_inode - 1U;
        }
        // Pad trailing bits beyond inodes_per_group with 1 (required by e2fsck)
        for (uint32_t i = inodes_per_group; i < bsz * 8U; ++i)
        {
            bitmap_set(ibm, i);
        }
        const uint32_t ib_csum =
            ext4_mode ? compute_bitmap_checksum(m_csum_seed, ibm, inodes_per_group) : 0U;
        err = write_block(ib_block, ibm);
        if (err != core::error::ok)
        {
            return err;
        }

        // Zero inode table
        for (uint32_t t = 0U; t < inode_table_blocks; ++t)
        {
            err = zero_block(it_block + t);
            if (err != core::error::ok)
            {
                return err;
            }
        }

        block_group_desc bgd{};
        bgd.block_bitmap = bb_block;
        bgd.inode_bitmap = ib_block;
        bgd.inode_table = it_block;
        bgd.free_blocks_count = group_blocks - used_blocks;
        bgd.free_inodes_count = inodes_per_group - used_inodes;
        bgd.used_dirs_count = used_dirs;
        if (ext4_mode)
        {
            bgd.flags = bgd_flags::inode_zeroed;
            bgd.block_bitmap_csum = bb_csum;
            bgd.inode_bitmap_csum = ib_csum;
        }

        total_free_blocks += bgd.free_blocks_count;
        total_free_inodes += bgd.free_inodes_count;

        err = write_bgd(g, bgd);
        if (err != core::error::ok)
        {
            return err;
        }
    }

    m_sb.free_blocks_count = total_free_blocks;
    m_sb.free_inodes_count = total_free_inodes;

    // Write root directory block ("." and "..", plus ext4 dir_entry_tail if metadata_csum)
    std::memset(m_arena.dir_block.data(), 0, bsz);
    const std::span<uint8_t> db(m_arena.dir_block.data(), bsz);
    const uint16_t dotdot_reclen =
        static_cast<uint16_t>(bsz - 12U - (ext4_mode ? k_dir_entry_tail_size : 0U));
    // "."
    (void)core::store_le32(db, 0U, k_root_inode);
    (void)core::store_le16(db, 4U, 12U);
    db[6U] = 1U;
    db[7U] = dir_ft::dir;
    db[8U] = '.';
    // ".."
    (void)core::store_le32(db, 12U, k_root_inode);
    (void)core::store_le16(db, 16U, dotdot_reclen);
    db[18U] = 2U;
    db[19U] = dir_ft::dir;
    db[20U] = '.';
    db[21U] = '.';
    if (ext4_mode)
    {
        update_dir_block_checksum(m_csum_seed, k_root_inode, 0U, db);
    }
    err = write_block(root_dir_block, db);
    if (err != core::error::ok)
    {
        return err;
    }

    // Write root inode (inode 2)
    inode root_ino{};
    init_new_inode(root_ino, static_cast<uint16_t>(inode_mode::ifdir | 0755U), ext4_mode);
    root_ino.size = bsz;
    root_ino.links_count = 2U;
    root_ino.blocks_lo = bsz / 512U;
    if (ext4_mode)
    {
        uint8_t root_ext[60]{};
        const extent_header eh{
            .magic = k_extent_magic,
            .entries = 1U,
            .max_entries = 4U,
            .depth = 0U,
            .generation = 0U,
        };
        const extent_leaf leaf{
            .block = 0U,
            .len = 1U,
            .start = root_dir_block,
        };
        serialize_extent_header(eh, std::span<uint8_t>(root_ext, 12U));
        serialize_extent_leaf(leaf, std::span<uint8_t>(root_ext + 12U, 12U));
        for (std::size_t i = 0U; i < k_n_blocks; ++i)
        {
            root_ino.block[i] = core::read_le32_unchecked(root_ext + i * 4U);
        }
    }
    else
    {
        root_ino.block[0U] = root_dir_block;
    }
    err = write_inode(k_root_inode, root_ino, true);
    if (err != core::error::ok)
    {
        return err;
    }

    // Initialize JBD2 v2 CSUM_V3 + 64BIT journal in inode 8 if requested
    if (use_journal)
    {
        std::memset(m_arena.jbd2_scratch.data(), 0, bsz);
        const std::span<uint8_t> jsb(m_arena.jbd2_scratch.data(), bsz);
        (void)core::store_be32(jsb, 0x00U, k_jbd2_magic);
        (void)core::store_be32(jsb, 0x04U, jbd2::blocktype_superblock_v2);
        (void)core::store_be32(jsb, 0x08U, 0U);
        (void)core::store_be32(jsb, 0x0CU, bsz);
        (void)core::store_be32(jsb, 0x10U, journal_blocks);
        (void)core::store_be32(jsb, 0x14U, 1U); // s_first
        (void)core::store_be32(jsb, 0x18U, 1U); // s_sequence
        (void)core::store_be32(jsb, 0x1CU, 0U); // s_start (clean)
        (void)core::store_be32(jsb, 0x20U, 0U); // s_errno
        (void)core::store_be32(jsb, 0x24U, 0U); // s_feature_compat
        const uint32_t j_incompat =
            jbd2::incompat_revoke | jbd2::incompat_64bit | jbd2::incompat_csum_v3;
        (void)core::store_be32(jsb, 0x28U, j_incompat);
        (void)core::store_be32(jsb, 0x2CU, 0U); // s_feature_ro_compat
        std::memcpy(jsb.data() + 0x30U, m_sb.uuid.data(), m_sb.uuid.size());
        (void)core::store_be32(jsb, 0x40U, 1U); // s_nr_users
        jsb[0x50U] = jbd2::csum_type_crc32c;
        const uint32_t jsb_csum = compute_jbd2_superblock_checksum(jsb);
        (void)core::store_be32(jsb, 0xFCU, jsb_csum);

        err = write_block_raw(journal_start_block, jsb);
        if (err != core::error::ok)
        {
            return err;
        }

        // Zero remaining journal data blocks
        for (uint32_t jb = 1U; jb < journal_blocks; ++jb)
        {
            err = zero_block_raw(journal_start_block + jb);
            if (err != core::error::ok)
            {
                return err;
            }
        }

        // Write journal inode (inode 8) with single contiguous extent
        inode j_ino{};
        init_new_inode(j_ino, static_cast<uint16_t>(inode_mode::ifreg | 0600U), true);
        j_ino.size = static_cast<uint64_t>(journal_blocks) * bsz;
        j_ino.links_count = 1U;
        j_ino.blocks_lo =
            static_cast<uint32_t>((static_cast<uint64_t>(journal_blocks) * bsz) / 512U);
        uint8_t j_ext[60]{};
        const extent_header j_eh{
            .magic = k_extent_magic,
            .entries = 1U,
            .max_entries = 4U,
            .depth = 0U,
            .generation = 0U,
        };
        const extent_leaf j_leaf{
            .block = 0U,
            .len = static_cast<uint16_t>(journal_blocks),
            .start = journal_start_block,
        };
        serialize_extent_header(j_eh, std::span<uint8_t>(j_ext, 12U));
        serialize_extent_leaf(j_leaf, std::span<uint8_t>(j_ext + 12U, 12U));
        for (std::size_t i = 0U; i < k_n_blocks; ++i)
        {
            j_ino.block[i] = core::read_le32_unchecked(j_ext + i * 4U);
        }
        err = write_inode(k_journal_inode, j_ino, true);
        if (err != core::error::ok)
        {
            return err;
        }
    }

    // Write primary superblock
    std::memset(m_arena.superblock_buf.data(), 0, k_superblock_size);
    m_sb.block_group_nr = 0U;
    serialize_superblock(m_sb, m_arena.superblock_buf);
    err = write_bytes_raw(k_superblock_offset, m_arena.superblock_buf);
    if (err != core::error::ok)
    {
        return err;
    }

    // Write backup superblocks and backup GDTs in all sparse-super groups g > 0
    for (uint32_t g = 1U; g < group_count; ++g)
    {
        if (!is_sparse_super_group(g))
        {
            continue;
        }
        const uint32_t group_start = first_data_block + g * blocks_per_group;
        superblock backup_sb = m_sb;
        backup_sb.block_group_nr = static_cast<uint16_t>(g);
        std::memset(m_arena.data_block.data(), 0, bsz);
        serialize_superblock(backup_sb,
                             std::span<uint8_t>(m_arena.data_block.data(), k_superblock_size));
        err = write_block(group_start, std::span<const uint8_t>(m_arena.data_block.data(), bsz));
        if (err != core::error::ok)
        {
            return err;
        }
        for (uint32_t gb = 0U; gb < gdt_blocks; ++gb)
        {
            err = read_block(m_gdt_start_block + gb, m_arena.data_block);
            if (err != core::error::ok)
            {
                return err;
            }
            err = write_block(group_start + 1U + gb,
                              std::span<const uint8_t>(m_arena.data_block.data(), bsz));
            if (err != core::error::ok)
            {
                return err;
            }
        }
    }

    return m_dev.sync();
}

// ── Block group descriptors & bitmaps ────────────────────────────────────────

core::error ext_volume::read_bgd(uint32_t group, block_group_desc& out) noexcept
{
    if (group >= m_group_count)
    {
        return core::error::out_of_range;
    }
    const uint16_t desc_sz = m_sb.effective_desc_size();
    const uint64_t byte_off = static_cast<uint64_t>(group) * desc_sz;
    const uint64_t gdt_block = m_gdt_start_block + (byte_off / m_block_size);
    const std::size_t in_block = static_cast<std::size_t>(byte_off % m_block_size);
    if (in_block + desc_sz > m_block_size)
    {
        return core::error::corrupt_metadata;
    }

    const core::error err = read_block(gdt_block, m_arena.meta_block);
    if (err != core::error::ok)
    {
        return err;
    }
    const std::span<const uint8_t> raw(m_arena.meta_block.data() + in_block, desc_sz);
    if (m_sb.has_metadata_csum() && !verify_bgd_checksum(m_csum_seed, group, raw))
    {
        return core::error::corrupt_metadata;
    }
    if (!parse_bgd(raw, m_sb.is_64bit(), out))
    {
        return core::error::corrupt_metadata;
    }
    return core::error::ok;
}

core::error ext_volume::write_bgd(uint32_t group, const block_group_desc& bgd) noexcept
{
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (group >= m_group_count)
    {
        return core::error::out_of_range;
    }
    const uint16_t desc_sz = m_sb.effective_desc_size();
    const uint64_t byte_off = static_cast<uint64_t>(group) * desc_sz;
    const uint64_t gdt_block = m_gdt_start_block + (byte_off / m_block_size);
    const std::size_t in_block = static_cast<std::size_t>(byte_off % m_block_size);

    core::error err = read_block(gdt_block, m_arena.meta_block);
    if (err != core::error::ok)
    {
        return err;
    }
    const std::span<uint8_t> dst(m_arena.meta_block.data() + in_block, desc_sz);
    serialize_bgd(bgd, m_sb.is_64bit(), dst);
    if (m_sb.has_metadata_csum())
    {
        const uint16_t csum = compute_bgd_checksum(m_csum_seed, group, dst);
        (void)core::store_le16(dst, 0x1EU, csum);
    }
    return write_block(gdt_block,
                       std::span<const uint8_t>(m_arena.meta_block.data(), m_block_size));
}

core::error ext_volume::alloc_block(uint32_t preferred_group, uint32_t& out_block) noexcept
{
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (m_sb.free_blocks_count == 0U)
    {
        return core::error::no_space;
    }

    const uint32_t start_g = (preferred_group < m_group_count) ? preferred_group : 0U;
    for (uint32_t step = 0U; step < m_group_count; ++step)
    {
        const uint32_t g = (start_g + step) % m_group_count;
        block_group_desc bgd{};
        core::error err = read_bgd(g, bgd);
        if (err != core::error::ok)
        {
            return err;
        }
        if (bgd.free_blocks_count == 0U)
        {
            continue;
        }

        const uint64_t group_start = static_cast<uint64_t>(m_sb.first_data_block) +
                                     static_cast<uint64_t>(g) * m_sb.blocks_per_group;
        const uint64_t rem = m_sb.blocks_count - group_start;
        const uint32_t group_blocks =
            (rem < m_sb.blocks_per_group) ? static_cast<uint32_t>(rem) : m_sb.blocks_per_group;
        const std::span<uint8_t> bm(m_arena.bitmap_block.data(), m_block_size);

        if ((bgd.flags & bgd_flags::block_uninit) != 0U)
        {
            std::memset(bm.data(), 0, m_block_size);
            // Mark sparse superblock + GDT if present in this group
            if (is_sparse_super_group(g) &&
                (m_sb.feature_compat & compat_flags::sparse_super2) == 0U)
            {
                const uint32_t gdt_blocks = static_cast<uint32_t>(
                    div_ceil_u64(static_cast<uint64_t>(m_group_count) * m_sb.effective_desc_size(),
                                 m_block_size));
                const uint32_t sb_gdt_end = std::min<uint32_t>(1U + gdt_blocks, group_blocks);
                for (uint32_t b = 0U; b < sb_gdt_end; ++b)
                {
                    bitmap_set(bm, b);
                }
            }
            // Mark group metadata blocks if they fall inside this group
            auto mark_if_local = [&](uint64_t blk, uint32_t count) noexcept
            {
                if (blk >= group_start && blk < group_start + group_blocks)
                {
                    const uint32_t rel = static_cast<uint32_t>(blk - group_start);
                    for (uint32_t i = 0U; i < count && (rel + i) < group_blocks; ++i)
                    {
                        bitmap_set(bm, rel + i);
                    }
                }
            };
            const uint32_t it_blocks = static_cast<uint32_t>(div_ceil_u64(
                static_cast<uint64_t>(m_sb.inodes_per_group) * m_sb.inode_size, m_block_size));
            mark_if_local(bgd.block_bitmap, 1U);
            mark_if_local(bgd.inode_bitmap, 1U);
            mark_if_local(bgd.inode_table, it_blocks);
            for (uint32_t b = group_blocks; b < m_block_size * 8U; ++b)
            {
                bitmap_set(bm, b);
            }
            bgd.flags = static_cast<uint16_t>(bgd.flags & ~bgd_flags::block_uninit);
        }
        else
        {
            err = read_block(bgd.block_bitmap, m_arena.bitmap_block);
            if (err != core::error::ok)
            {
                return err;
            }
        }

        for (uint32_t bit = 0U; bit < group_blocks; ++bit)
        {
            if (!bitmap_get(bm, bit))
            {
                bitmap_set(bm, bit);
                err = write_block(bgd.block_bitmap, bm);
                if (err != core::error::ok)
                {
                    return err;
                }
                --bgd.free_blocks_count;
                if (m_sb.has_metadata_csum())
                {
                    bgd.block_bitmap_csum =
                        compute_bitmap_checksum(m_csum_seed, bm, m_sb.blocks_per_group);
                }
                err = write_bgd(g, bgd);
                if (err != core::error::ok)
                {
                    return err;
                }
                --m_sb.free_blocks_count;
                err = flush_superblock();
                if (err != core::error::ok)
                {
                    return err;
                }
                out_block = static_cast<uint32_t>(group_start + bit);
                return core::error::ok;
            }
        }
    }
    return core::error::no_space;
}

core::error ext_volume::free_block(uint32_t block_num) noexcept
{
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (block_num < m_sb.first_data_block || block_num >= m_sb.blocks_count)
    {
        return core::error::out_of_range;
    }
    const uint32_t rel = block_num - m_sb.first_data_block;
    const uint32_t g = rel / m_sb.blocks_per_group;
    const uint32_t bit = rel % m_sb.blocks_per_group;

    block_group_desc bgd{};
    core::error err = read_bgd(g, bgd);
    if (err != core::error::ok)
    {
        return err;
    }
    err = read_block(bgd.block_bitmap, m_arena.bitmap_block);
    if (err != core::error::ok)
    {
        return err;
    }
    const std::span<uint8_t> bm(m_arena.bitmap_block.data(), m_block_size);
    if (!bitmap_get(bm, bit))
    {
        return core::error::ok;
    }
    bitmap_clear(bm, bit);
    err = write_block(bgd.block_bitmap, bm);
    if (err != core::error::ok)
    {
        return err;
    }
    ++bgd.free_blocks_count;
    if (m_sb.has_metadata_csum())
    {
        bgd.block_bitmap_csum = compute_bitmap_checksum(m_csum_seed, bm, m_sb.blocks_per_group);
    }
    err = write_bgd(g, bgd);
    if (err != core::error::ok)
    {
        return err;
    }
    ++m_sb.free_blocks_count;
    return flush_superblock();
}

core::error ext_volume::alloc_inode(uint32_t preferred_group, bool is_dir,
                                    uint32_t& out_ino) noexcept
{
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (m_sb.free_inodes_count == 0U)
    {
        return core::error::no_space;
    }

    const uint32_t start_g = (preferred_group < m_group_count) ? preferred_group : 0U;
    for (uint32_t step = 0U; step < m_group_count; ++step)
    {
        const uint32_t g = (start_g + step) % m_group_count;
        block_group_desc bgd{};
        core::error err = read_bgd(g, bgd);
        if (err != core::error::ok)
        {
            return err;
        }
        if (bgd.free_inodes_count == 0U)
        {
            continue;
        }

        const std::span<uint8_t> bm(m_arena.bitmap_block.data(), m_block_size);
        if ((bgd.flags & bgd_flags::inode_uninit) != 0U)
        {
            std::memset(bm.data(), 0, m_block_size);
            for (uint32_t i = m_sb.inodes_per_group; i < m_block_size * 8U; ++i)
            {
                bitmap_set(bm, i);
            }
            if ((bgd.flags & bgd_flags::inode_zeroed) == 0U)
            {
                const uint32_t it_blocks = static_cast<uint32_t>(div_ceil_u64(
                    static_cast<uint64_t>(m_sb.inodes_per_group) * m_sb.inode_size, m_block_size));
                for (uint32_t t = 0U; t < it_blocks; ++t)
                {
                    err = zero_block_raw(bgd.inode_table + t);
                    if (err != core::error::ok)
                    {
                        return err;
                    }
                }
                bgd.flags = static_cast<uint16_t>(bgd.flags | bgd_flags::inode_zeroed);
            }
            bgd.flags = static_cast<uint16_t>(bgd.flags & ~bgd_flags::inode_uninit);
        }
        else
        {
            err = read_block(bgd.inode_bitmap, m_arena.bitmap_block);
            if (err != core::error::ok)
            {
                return err;
            }
        }

        const uint32_t first_bit = (g == 0U && m_sb.first_ino > 1U) ? (m_sb.first_ino - 1U) : 0U;

        for (uint32_t bit = first_bit; bit < m_sb.inodes_per_group; ++bit)
        {
            if (!bitmap_get(bm, bit))
            {
                bitmap_set(bm, bit);
                err = write_block(bgd.inode_bitmap, bm);
                if (err != core::error::ok)
                {
                    return err;
                }
                --bgd.free_inodes_count;
                if (is_dir)
                {
                    ++bgd.used_dirs_count;
                }
                const uint32_t max_unused = m_sb.inodes_per_group - (bit + 1U);
                if (bgd.itable_unused > max_unused)
                {
                    bgd.itable_unused = max_unused;
                }
                if (m_sb.has_metadata_csum())
                {
                    bgd.inode_bitmap_csum =
                        compute_bitmap_checksum(m_csum_seed, bm, m_sb.inodes_per_group);
                }
                err = write_bgd(g, bgd);
                if (err != core::error::ok)
                {
                    return err;
                }
                --m_sb.free_inodes_count;
                err = flush_superblock();
                if (err != core::error::ok)
                {
                    return err;
                }
                out_ino = g * m_sb.inodes_per_group + bit + 1U;
                return core::error::ok;
            }
        }
    }
    return core::error::no_space;
}

core::error ext_volume::free_inode(uint32_t ino, bool is_dir) noexcept
{
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (ino == 0U || ino > m_sb.inodes_count)
    {
        return core::error::out_of_range;
    }
    const uint32_t idx = ino - 1U;
    const uint32_t g = idx / m_sb.inodes_per_group;
    const uint32_t bit = idx % m_sb.inodes_per_group;

    block_group_desc bgd{};
    core::error err = read_bgd(g, bgd);
    if (err != core::error::ok)
    {
        return err;
    }
    err = read_block(bgd.inode_bitmap, m_arena.bitmap_block);
    if (err != core::error::ok)
    {
        return err;
    }
    const std::span<uint8_t> bm(m_arena.bitmap_block.data(), m_block_size);
    if (!bitmap_get(bm, bit))
    {
        return core::error::ok;
    }
    bitmap_clear(bm, bit);
    err = write_block(bgd.inode_bitmap, bm);
    if (err != core::error::ok)
    {
        return err;
    }
    ++bgd.free_inodes_count;
    if (is_dir && bgd.used_dirs_count > 0U)
    {
        --bgd.used_dirs_count;
    }
    if (m_sb.has_metadata_csum())
    {
        bgd.inode_bitmap_csum = compute_bitmap_checksum(m_csum_seed, bm, m_sb.inodes_per_group);
    }
    err = write_bgd(g, bgd);
    if (err != core::error::ok)
    {
        return err;
    }
    ++m_sb.free_inodes_count;
    return flush_superblock();
}

// ── Inode I/O ────────────────────────────────────────────────────────────────

void ext_volume::init_new_inode(inode& ino, uint16_t mode, bool use_extents) const noexcept
{
    ino = inode{};
    ino.mode = mode;
    if (m_sb.inode_size > k_inode_size_rev0)
    {
        const uint16_t avail = static_cast<uint16_t>(m_sb.inode_size - k_inode_size_rev0);
        uint16_t want = (m_sb.min_extra_isize >= 32U) ? m_sb.min_extra_isize : 32U;
        if (want > avail)
        {
            want = avail;
        }
        ino.extra_isize = want;
    }
    if (use_extents)
    {
        ino.flags |= inode_flags::extents;
        uint8_t eh_buf[12]{};
        const extent_header eh{
            .magic = k_extent_magic,
            .entries = 0U,
            .max_entries = 4U,
            .depth = 0U,
            .generation = 0U,
        };
        serialize_extent_header(eh, eh_buf);
        ino.block[0U] = core::read_le32_unchecked(eh_buf + 0U);
        ino.block[1U] = core::read_le32_unchecked(eh_buf + 4U);
        ino.block[2U] = core::read_le32_unchecked(eh_buf + 8U);
    }
}

uint16_t ext_volume::extent_leaf_max_entries() const noexcept
{
    const std::size_t tail_reserve = m_sb.has_metadata_csum() ? k_extent_tail_size : 0U;
    return static_cast<uint16_t>((m_block_size - 12U - tail_reserve) / 12U);
}

core::error ext_volume::read_inode(uint32_t ino, inode& out) noexcept
{
    if (ino == 0U || ino > m_sb.inodes_count)
    {
        return core::error::out_of_range;
    }
    const uint32_t idx = ino - 1U;
    const uint32_t g = idx / m_sb.inodes_per_group;
    const uint32_t local_idx = idx % m_sb.inodes_per_group;

    block_group_desc bgd{};
    core::error err = read_bgd(g, bgd);
    if (err != core::error::ok)
    {
        return err;
    }

    const uint64_t byte_off = static_cast<uint64_t>(local_idx) * m_sb.inode_size;
    const uint64_t block_num = bgd.inode_table + (byte_off / m_block_size);
    const std::size_t in_block = static_cast<std::size_t>(byte_off % m_block_size);
    if (in_block + m_sb.inode_size > m_block_size)
    {
        return core::error::corrupt_metadata;
    }

    err = read_block(block_num, m_arena.meta_block);
    if (err != core::error::ok)
    {
        return err;
    }
    const std::span<const uint8_t> raw(m_arena.meta_block.data() + in_block, m_sb.inode_size);
    if (m_sb.has_metadata_csum() && !verify_inode_checksum(m_csum_seed, ino, raw))
    {
        return core::error::corrupt_metadata;
    }
    if (!parse_inode(raw, out))
    {
        return core::error::corrupt_metadata;
    }
    return core::error::ok;
}

core::error ext_volume::write_inode(uint32_t ino, const inode& ino_data, bool clear_extra) noexcept
{
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (ino == 0U || ino > m_sb.inodes_count)
    {
        return core::error::out_of_range;
    }
    const uint32_t idx = ino - 1U;
    const uint32_t g = idx / m_sb.inodes_per_group;
    const uint32_t local_idx = idx % m_sb.inodes_per_group;

    block_group_desc bgd{};
    core::error err = read_bgd(g, bgd);
    if (err != core::error::ok)
    {
        return err;
    }

    const uint64_t byte_off = static_cast<uint64_t>(local_idx) * m_sb.inode_size;
    const uint64_t block_num = bgd.inode_table + (byte_off / m_block_size);
    const std::size_t in_block = static_cast<std::size_t>(byte_off % m_block_size);

    err = read_block(block_num, m_arena.meta_block);
    if (err != core::error::ok)
    {
        return err;
    }
    const std::span<uint8_t> dst(m_arena.meta_block.data() + in_block, m_sb.inode_size);
    if (clear_extra)
    {
        std::memset(dst.data(), 0, dst.size());
    }
    serialize_inode(ino_data, dst);
    if (m_sb.has_metadata_csum())
    {
        update_inode_checksum(m_csum_seed, ino, dst);
    }
    return write_block(block_num,
                       std::span<const uint8_t>(m_arena.meta_block.data(), m_block_size));
}

// ── Block mapping (ext4 extents + ext2 direct/indirect) ──────────────────────

core::error ext_volume::map_extent_block(const inode& ino, uint32_t lblock,
                                         uint64_t& out_phys) noexcept
{
    out_phys = 0U;

    // Serialize inode.block[15] (60 bytes) into a local little-endian buffer for root extent node
    uint8_t root_buf[60]{};
    for (std::size_t i = 0U; i < k_n_blocks; ++i)
    {
        (void)core::store_le32(root_buf, i * 4U, ino.block[i]);
    }

    std::span<const uint8_t> node_span(root_buf, sizeof(root_buf));
    extent_header hdr{};
    if (!parse_extent_header(node_span, hdr) || hdr.magic != k_extent_magic)
    {
        return core::error::corrupt_metadata;
    }
    if (hdr.depth > 5U || hdr.entries > hdr.max_entries ||
        static_cast<std::size_t>(12U + hdr.entries * 12U) > node_span.size())
    {
        return core::error::corrupt_metadata;
    }

    uint16_t cur_depth = hdr.depth;
    while (cur_depth > 0U)
    {
        if (hdr.entries == 0U)
        {
            return core::error::ok; // Hole
        }
        bool found_idx = false;
        extent_idx chosen{};
        for (uint16_t i = 0U; i < hdr.entries; ++i)
        {
            extent_idx idx{};
            if (!parse_extent_idx(node_span.subspan(12U + static_cast<std::size_t>(i) * 12U, 12U),
                                  idx))
            {
                return core::error::corrupt_metadata;
            }
            if (idx.block <= lblock)
            {
                chosen = idx;
                found_idx = true;
            }
            else
            {
                break;
            }
        }
        if (!found_idx || chosen.leaf == 0U || chosen.leaf >= m_sb.blocks_count)
        {
            return found_idx ? core::error::corrupt_metadata : core::error::ok;
        }

        const core::error err = read_block(chosen.leaf, m_arena.indirect_1);
        if (err != core::error::ok)
        {
            return err;
        }
        node_span = std::span<const uint8_t>(m_arena.indirect_1.data(), m_block_size);
        if (!parse_extent_header(node_span, hdr) || hdr.magic != k_extent_magic ||
            hdr.depth != cur_depth - 1U || hdr.entries > hdr.max_entries ||
            static_cast<std::size_t>(12U + hdr.entries * 12U) > node_span.size())
        {
            return core::error::corrupt_metadata;
        }
        cur_depth = hdr.depth;
    }

    // Leaf level (depth == 0)
    for (uint16_t i = 0U; i < hdr.entries; ++i)
    {
        extent_leaf leaf{};
        if (!parse_extent_leaf(node_span.subspan(12U + static_cast<std::size_t>(i) * 12U, 12U),
                               leaf))
        {
            return core::error::corrupt_metadata;
        }
        const uint32_t len = leaf.actual_len();
        if (lblock >= leaf.block && lblock < leaf.block + len)
        {
            if (leaf.is_unwritten())
            {
                out_phys = 0U; // Preallocated unwritten extent reads as zeros
                return core::error::ok;
            }
            const uint64_t phys = leaf.start + static_cast<uint64_t>(lblock - leaf.block);
            if (phys >= m_sb.blocks_count)
            {
                return core::error::corrupt_metadata;
            }
            out_phys = phys;
            return core::error::ok;
        }
    }
    return core::error::ok; // Sparse hole
}

core::error ext_volume::map_indirect_block(const inode& ino, uint32_t lblock,
                                           uint64_t& out_phys) noexcept
{
    out_phys = 0U;
    const uint64_t p = m_ptrs_per_block;

    if (lblock < k_direct_blocks)
    {
        out_phys = ino.block[lblock];
        return core::error::ok;
    }

    uint64_t idx = static_cast<uint64_t>(lblock) - k_direct_blocks;
    if (idx < p)
    {
        const uint32_t ind = ino.block[k_ind_block];
        if (ind == 0U)
        {
            return core::error::ok;
        }
        const core::error err = read_block(ind, m_arena.indirect_1);
        if (err != core::error::ok)
        {
            return err;
        }
        out_phys = core::read_le32_unchecked(m_arena.indirect_1.data() + idx * 4U);
        return core::error::ok;
    }

    idx -= p;
    if (idx < p * p)
    {
        const uint32_t dind = ino.block[k_dind_block];
        if (dind == 0U)
        {
            return core::error::ok;
        }
        core::error err = read_block(dind, m_arena.indirect_2);
        if (err != core::error::ok)
        {
            return err;
        }
        const uint32_t ind = core::read_le32_unchecked(m_arena.indirect_2.data() + (idx / p) * 4U);
        if (ind == 0U)
        {
            return core::error::ok;
        }
        err = read_block(ind, m_arena.indirect_1);
        if (err != core::error::ok)
        {
            return err;
        }
        out_phys = core::read_le32_unchecked(m_arena.indirect_1.data() + (idx % p) * 4U);
        return core::error::ok;
    }

    idx -= p * p;
    if (idx < p * p * p)
    {
        const uint32_t tind = ino.block[k_tind_block];
        if (tind == 0U)
        {
            return core::error::ok;
        }
        core::error err = read_block(tind, m_arena.indirect_3);
        if (err != core::error::ok)
        {
            return err;
        }
        const uint32_t dind =
            core::read_le32_unchecked(m_arena.indirect_3.data() + (idx / (p * p)) * 4U);
        if (dind == 0U)
        {
            return core::error::ok;
        }
        err = read_block(dind, m_arena.indirect_2);
        if (err != core::error::ok)
        {
            return err;
        }
        const uint64_t rem = idx % (p * p);
        const uint32_t ind = core::read_le32_unchecked(m_arena.indirect_2.data() + (rem / p) * 4U);
        if (ind == 0U)
        {
            return core::error::ok;
        }
        err = read_block(ind, m_arena.indirect_1);
        if (err != core::error::ok)
        {
            return err;
        }
        out_phys = core::read_le32_unchecked(m_arena.indirect_1.data() + (rem % p) * 4U);
        return core::error::ok;
    }

    return core::error::out_of_range;
}

core::error ext_volume::map_block(const inode& ino, uint32_t lblock, uint64_t& out_phys) noexcept
{
    if (ino.uses_extents())
    {
        return map_extent_block(ino, lblock, out_phys);
    }
    return map_indirect_block(ino, lblock, out_phys);
}

core::error ext_volume::extent_get_or_alloc_block(uint32_t ino_num, inode& ino, uint32_t lblock,
                                                  uint32_t& out_phys) noexcept
{
    if (m_read_only)
    {
        return core::error::read_only;
    }

    // Fast path: check if lblock is already mapped
    uint64_t existing_phys = 0U;
    core::error err = map_extent_block(ino, lblock, existing_phys);
    if (err != core::error::ok)
    {
        return err;
    }
    if (existing_phys != 0U)
    {
        if (existing_phys > UINT32_MAX)
        {
            return core::error::unsupported;
        }
        out_phys = static_cast<uint32_t>(existing_phys);
        return core::error::ok;
    }

    // Load inline root (60 bytes) from inode.block[0..14]
    uint8_t root_buf[60]{};
    for (std::size_t i = 0U; i < k_n_blocks; ++i)
    {
        (void)core::store_le32(root_buf, i * 4U, ino.block[i]);
    }
    const std::span<uint8_t> root_span(root_buf, sizeof(root_buf));

    extent_header root_hdr{};
    if (!parse_extent_header(root_span, root_hdr) || root_hdr.magic != k_extent_magic ||
        root_hdr.max_entries != 4U || root_hdr.entries > root_hdr.max_entries)
    {
        return core::error::corrupt_metadata;
    }
    if (root_hdr.depth > 1U)
    {
        return core::error::unsupported;
    }

    const uint32_t pref_group = (ino_num > 0U) ? ((ino_num - 1U) / m_sb.inodes_per_group) : 0U;
    const uint32_t secs_per_blk = m_block_size / 512U;

    // Allocate & zero the new data block
    uint32_t new_blk = 0U;
    err = alloc_block(pref_group, new_blk);
    if (err != core::error::ok)
    {
        return err;
    }
    err = zero_block_raw(new_blk);
    if (err != core::error::ok)
    {
        (void)free_block(new_blk);
        return err;
    }

    auto store_root_to_inode = [&]() noexcept
    {
        for (std::size_t i = 0U; i < k_n_blocks; ++i)
        {
            ino.block[i] = core::read_le32_unchecked(root_buf + i * 4U);
        }
    };

    // Helper: try coalescing (lblock, 1, new_blk) into a sorted leaf array in `node_buf`,
    // or insert in sorted order if room exists. Returns true if handled, false if node is full.
    auto try_insert_leaf = [&](std::span<uint8_t> node_buf, extent_header& hdr, uint32_t lb,
                               uint64_t phys) noexcept -> bool
    {
        // Find insertion index (first leaf with leaf.block > lb)
        uint16_t pos = 0U;
        while (pos < hdr.entries)
        {
            extent_leaf cur{};
            (void)parse_extent_leaf(
                node_buf.subspan(12U + static_cast<std::size_t>(pos) * 12U, 12U), cur);
            if (cur.block > lb)
            {
                break;
            }
            ++pos;
        }

        // Try coalescing with preceding leaf (pos - 1)
        if (pos > 0U)
        {
            const std::size_t prev_off = 12U + static_cast<std::size_t>(pos - 1U) * 12U;
            extent_leaf prev{};
            (void)parse_extent_leaf(node_buf.subspan(prev_off, 12U), prev);
            if (!prev.is_unwritten() && prev.len < k_extent_max_init_len &&
                prev.block + prev.len == lb && prev.start + prev.len == phys)
            {
                ++prev.len;
                serialize_extent_leaf(prev, node_buf.subspan(prev_off, 12U));
                // Check if we can also merge with the next leaf at `pos`
                if (pos < hdr.entries)
                {
                    const std::size_t next_off = 12U + static_cast<std::size_t>(pos) * 12U;
                    extent_leaf next{};
                    (void)parse_extent_leaf(node_buf.subspan(next_off, 12U), next);
                    if (!next.is_unwritten() &&
                        static_cast<uint32_t>(prev.len) + static_cast<uint32_t>(next.len) <=
                            k_extent_max_init_len &&
                        prev.block + prev.len == next.block && prev.start + prev.len == next.start)
                    {
                        prev.len = static_cast<uint16_t>(prev.len + next.len);
                        serialize_extent_leaf(prev, node_buf.subspan(prev_off, 12U));
                        const uint16_t tail_count = static_cast<uint16_t>(hdr.entries - pos - 1U);
                        if (tail_count > 0U)
                        {
                            std::memmove(node_buf.data() + next_off,
                                         node_buf.data() + next_off + 12U,
                                         static_cast<std::size_t>(tail_count) * 12U);
                        }
                        std::memset(node_buf.data() + 12U +
                                        static_cast<std::size_t>(hdr.entries - 1U) * 12U,
                                    0, 12U);
                        --hdr.entries;
                        serialize_extent_header(hdr, node_buf.subspan(0U, 12U));
                    }
                }
                return true;
            }
        }

        // Try coalescing with following leaf (pos)
        if (pos < hdr.entries)
        {
            const std::size_t next_off = 12U + static_cast<std::size_t>(pos) * 12U;
            extent_leaf next{};
            (void)parse_extent_leaf(node_buf.subspan(next_off, 12U), next);
            if (!next.is_unwritten() && next.len < k_extent_max_init_len && lb + 1U == next.block &&
                phys + 1U == next.start)
            {
                next.block = lb;
                next.start = phys;
                ++next.len;
                serialize_extent_leaf(next, node_buf.subspan(next_off, 12U));
                return true;
            }
        }

        if (hdr.entries >= hdr.max_entries)
        {
            return false;
        }

        // Shift entries [pos .. entries) right by 1
        const std::size_t ins_off = 12U + static_cast<std::size_t>(pos) * 12U;
        if (pos < hdr.entries)
        {
            std::memmove(node_buf.data() + ins_off + 12U, node_buf.data() + ins_off,
                         static_cast<std::size_t>(hdr.entries - pos) * 12U);
        }
        const extent_leaf leaf{
            .block = lb,
            .len = 1U,
            .start = phys,
        };
        serialize_extent_leaf(leaf, node_buf.subspan(ins_off, 12U));
        ++hdr.entries;
        serialize_extent_header(hdr, node_buf.subspan(0U, 12U));
        return true;
    };

    if (root_hdr.depth == 0U)
    {
        if (try_insert_leaf(root_span, root_hdr, lblock, new_blk))
        {
            ino.blocks_lo += secs_per_blk;
            store_root_to_inode();
            err = write_inode(ino_num, ino);
            if (err != core::error::ok)
            {
                return err;
            }
            out_phys = new_blk;
            return core::error::ok;
        }

        // Root inline leaf is full (4 extents) -> grow tree to depth 1!
        uint32_t leaf_blk = 0U;
        err = alloc_block(pref_group, leaf_blk);
        if (err != core::error::ok)
        {
            (void)free_block(new_blk);
            return err;
        }

        std::memset(m_arena.indirect_1.data(), 0, m_block_size);
        const std::span<uint8_t> leaf_buf(m_arena.indirect_1.data(), m_block_size);
        extent_header leaf_hdr{
            .magic = k_extent_magic,
            .entries = root_hdr.entries,
            .max_entries = extent_leaf_max_entries(),
            .depth = 0U,
            .generation = 0U,
        };
        serialize_extent_header(leaf_hdr, leaf_buf.subspan(0U, 12U));
        std::memcpy(leaf_buf.data() + 12U, root_buf + 12U,
                    static_cast<std::size_t>(root_hdr.entries) * 12U);

        if (!try_insert_leaf(leaf_buf, leaf_hdr, lblock, new_blk))
        {
            (void)free_block(leaf_blk);
            (void)free_block(new_blk);
            return core::error::no_space;
        }

        if (m_sb.has_metadata_csum())
        {
            const std::size_t tail_off = 12U + static_cast<std::size_t>(leaf_hdr.max_entries) * 12U;
            update_extent_block_checksum(m_csum_seed, ino_num, ino.generation, leaf_buf, tail_off);
        }
        err = write_block(leaf_blk, leaf_buf);
        if (err != core::error::ok)
        {
            (void)free_block(leaf_blk);
            (void)free_block(new_blk);
            return err;
        }

        // Lowest logical block in the new leaf block
        extent_leaf first_leaf{};
        (void)parse_extent_leaf(leaf_buf.subspan(12U, 12U), first_leaf);

        // Convert root into depth-1 index node with 1 child
        std::memset(root_buf, 0, sizeof(root_buf));
        root_hdr.entries = 1U;
        root_hdr.max_entries = 4U;
        root_hdr.depth = 1U;
        serialize_extent_header(root_hdr, root_span.subspan(0U, 12U));
        const extent_idx idx0{
            .block = first_leaf.block,
            .leaf = leaf_blk,
        };
        serialize_extent_idx(idx0, root_span.subspan(12U, 12U));

        ino.blocks_lo += secs_per_blk * 2U; // data block + extent leaf block
        store_root_to_inode();
        err = write_inode(ino_num, ino);
        if (err != core::error::ok)
        {
            return err;
        }
        out_phys = new_blk;
        return core::error::ok;
    }

    // depth == 1: find target index entry in root
    if (root_hdr.entries == 0U)
    {
        (void)free_block(new_blk);
        return core::error::corrupt_metadata;
    }
    uint16_t chosen_idx = 0U;
    extent_idx chosen{};
    (void)parse_extent_idx(root_span.subspan(12U, 12U), chosen);
    for (uint16_t i = 1U; i < root_hdr.entries; ++i)
    {
        extent_idx cur{};
        (void)parse_extent_idx(root_span.subspan(12U + static_cast<std::size_t>(i) * 12U, 12U),
                               cur);
        if (cur.block <= lblock)
        {
            chosen = cur;
            chosen_idx = i;
        }
        else
        {
            break;
        }
    }

    err = read_block(chosen.leaf, m_arena.indirect_1);
    if (err != core::error::ok)
    {
        (void)free_block(new_blk);
        return err;
    }
    const std::span<uint8_t> leaf_buf(m_arena.indirect_1.data(), m_block_size);
    extent_header leaf_hdr{};
    if (!parse_extent_header(leaf_buf, leaf_hdr) || leaf_hdr.magic != k_extent_magic ||
        leaf_hdr.depth != 0U || leaf_hdr.entries > leaf_hdr.max_entries)
    {
        (void)free_block(new_blk);
        return core::error::corrupt_metadata;
    }

    if (try_insert_leaf(leaf_buf, leaf_hdr, lblock, new_blk))
    {
        if (m_sb.has_metadata_csum())
        {
            const std::size_t tail_off = 12U + static_cast<std::size_t>(leaf_hdr.max_entries) * 12U;
            update_extent_block_checksum(m_csum_seed, ino_num, ino.generation, leaf_buf, tail_off);
        }
        err = write_block(chosen.leaf, leaf_buf);
        if (err != core::error::ok)
        {
            return err;
        }
        if (lblock < chosen.block)
        {
            chosen.block = lblock;
            serialize_extent_idx(
                chosen, root_span.subspan(12U + static_cast<std::size_t>(chosen_idx) * 12U, 12U));
            store_root_to_inode();
        }
        ino.blocks_lo += secs_per_blk;
        err = write_inode(ino_num, ino);
        if (err != core::error::ok)
        {
            return err;
        }
        out_phys = new_blk;
        return core::error::ok;
    }

    // Leaf block is full -> split leaf block if root has room for another index entry
    if (root_hdr.entries >= root_hdr.max_entries)
    {
        (void)free_block(new_blk);
        return core::error::no_space;
    }

    uint32_t right_blk = 0U;
    err = alloc_block(pref_group, right_blk);
    if (err != core::error::ok)
    {
        (void)free_block(new_blk);
        return err;
    }

    const uint16_t left_count = static_cast<uint16_t>(leaf_hdr.entries / 2U);
    const uint16_t right_count = static_cast<uint16_t>(leaf_hdr.entries - left_count);

    std::memset(m_arena.indirect_2.data(), 0, m_block_size);
    const std::span<uint8_t> right_buf(m_arena.indirect_2.data(), m_block_size);
    extent_header right_hdr{
        .magic = k_extent_magic,
        .entries = right_count,
        .max_entries = extent_leaf_max_entries(),
        .depth = 0U,
        .generation = 0U,
    };
    serialize_extent_header(right_hdr, right_buf.subspan(0U, 12U));
    std::memcpy(right_buf.data() + 12U,
                leaf_buf.data() + 12U + static_cast<std::size_t>(left_count) * 12U,
                static_cast<std::size_t>(right_count) * 12U);
    std::memset(leaf_buf.data() + 12U + static_cast<std::size_t>(left_count) * 12U, 0,
                static_cast<std::size_t>(right_count) * 12U);
    leaf_hdr.entries = left_count;
    serialize_extent_header(leaf_hdr, leaf_buf.subspan(0U, 12U));

    extent_leaf right_first{};
    (void)parse_extent_leaf(right_buf.subspan(12U, 12U), right_first);
    const bool inserted = (lblock < right_first.block)
                              ? try_insert_leaf(leaf_buf, leaf_hdr, lblock, new_blk)
                              : try_insert_leaf(right_buf, right_hdr, lblock, new_blk);
    if (!inserted)
    {
        (void)free_block(right_blk);
        (void)free_block(new_blk);
        return core::error::no_space;
    }

    if (m_sb.has_metadata_csum())
    {
        const std::size_t left_tail = 12U + static_cast<std::size_t>(leaf_hdr.max_entries) * 12U;
        const std::size_t right_tail = 12U + static_cast<std::size_t>(right_hdr.max_entries) * 12U;
        update_extent_block_checksum(m_csum_seed, ino_num, ino.generation, leaf_buf, left_tail);
        update_extent_block_checksum(m_csum_seed, ino_num, ino.generation, right_buf, right_tail);
    }

    err = write_block(chosen.leaf, leaf_buf);
    if (err != core::error::ok)
    {
        return err;
    }
    err = write_block(right_blk, right_buf);
    if (err != core::error::ok)
    {
        return err;
    }

    extent_leaf left_first{};
    (void)parse_extent_leaf(leaf_buf.subspan(12U, 12U), left_first);
    (void)parse_extent_leaf(right_buf.subspan(12U, 12U), right_first);

    chosen.block = left_first.block;
    serialize_extent_idx(chosen,
                         root_span.subspan(12U + static_cast<std::size_t>(chosen_idx) * 12U, 12U));

    // Shift root index entries after chosen_idx right by 1
    const uint16_t ins_pos = static_cast<uint16_t>(chosen_idx + 1U);
    const std::size_t ins_off = 12U + static_cast<std::size_t>(ins_pos) * 12U;
    if (ins_pos < root_hdr.entries)
    {
        std::memmove(root_buf + ins_off + 12U, root_buf + ins_off,
                     static_cast<std::size_t>(root_hdr.entries - ins_pos) * 12U);
    }
    const extent_idx new_idx{
        .block = right_first.block,
        .leaf = right_blk,
    };
    serialize_extent_idx(new_idx, root_span.subspan(ins_off, 12U));
    ++root_hdr.entries;
    serialize_extent_header(root_hdr, root_span.subspan(0U, 12U));

    ino.blocks_lo += secs_per_blk * 2U; // data block + new leaf block
    store_root_to_inode();
    err = write_inode(ino_num, ino);
    if (err != core::error::ok)
    {
        return err;
    }
    out_phys = new_blk;
    return core::error::ok;
}

core::error ext_volume::get_or_alloc_block(uint32_t ino_num, inode& ino, uint32_t lblock,
                                           uint32_t& out_phys) noexcept
{
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (ino.uses_extents())
    {
        return extent_get_or_alloc_block(ino_num, ino, lblock, out_phys);
    }

    const uint32_t pref_group = (ino_num > 0U) ? ((ino_num - 1U) / m_sb.inodes_per_group) : 0U;
    const uint32_t secs_per_blk = m_block_size / 512U;
    const uint64_t p = m_ptrs_per_block;

    auto ensure_zeroed_block = [&](uint32_t& slot_val) noexcept -> core::error
    {
        if (slot_val != 0U)
        {
            return core::error::ok;
        }
        uint32_t nb = 0U;
        core::error e = alloc_block(pref_group, nb);
        if (e != core::error::ok)
        {
            return e;
        }
        e = zero_block(nb);
        if (e != core::error::ok)
        {
            return e;
        }
        slot_val = nb;
        ino.blocks_lo += secs_per_blk;
        return core::error::ok;
    };

    if (lblock < k_direct_blocks)
    {
        if (ino.block[lblock] == 0U)
        {
            const core::error err = ensure_zeroed_block(ino.block[lblock]);
            if (err != core::error::ok)
            {
                return err;
            }
            const core::error werr = write_inode(ino_num, ino);
            if (werr != core::error::ok)
            {
                return werr;
            }
        }
        out_phys = ino.block[lblock];
        return core::error::ok;
    }

    uint64_t idx = static_cast<uint64_t>(lblock) - k_direct_blocks;
    if (idx < p)
    {
        bool inode_dirty = (ino.block[k_ind_block] == 0U);
        core::error err = ensure_zeroed_block(ino.block[k_ind_block]);
        if (err != core::error::ok)
        {
            return err;
        }
        err = read_block(ino.block[k_ind_block], m_arena.indirect_1);
        if (err != core::error::ok)
        {
            return err;
        }
        uint32_t blk = core::read_le32_unchecked(m_arena.indirect_1.data() + idx * 4U);
        if (blk == 0U)
        {
            err = ensure_zeroed_block(blk);
            if (err != core::error::ok)
            {
                return err;
            }
            (void)core::store_le32(m_arena.indirect_1, static_cast<std::size_t>(idx * 4U), blk);
            err = write_block(ino.block[k_ind_block],
                              std::span<const uint8_t>(m_arena.indirect_1.data(), m_block_size));
            if (err != core::error::ok)
            {
                return err;
            }
            inode_dirty = true;
        }
        if (inode_dirty)
        {
            err = write_inode(ino_num, ino);
            if (err != core::error::ok)
            {
                return err;
            }
        }
        out_phys = blk;
        return core::error::ok;
    }

    idx -= p;
    if (idx < p * p)
    {
        bool inode_dirty = (ino.block[k_dind_block] == 0U);
        core::error err = ensure_zeroed_block(ino.block[k_dind_block]);
        if (err != core::error::ok)
        {
            return err;
        }
        err = read_block(ino.block[k_dind_block], m_arena.indirect_2);
        if (err != core::error::ok)
        {
            return err;
        }
        const std::size_t i2 = static_cast<std::size_t>(idx / p);
        const std::size_t i1 = static_cast<std::size_t>(idx % p);
        uint32_t ind = core::read_le32_unchecked(m_arena.indirect_2.data() + i2 * 4U);
        if (ind == 0U)
        {
            err = ensure_zeroed_block(ind);
            if (err != core::error::ok)
            {
                return err;
            }
            (void)core::store_le32(m_arena.indirect_2, i2 * 4U, ind);
            err = write_block(ino.block[k_dind_block],
                              std::span<const uint8_t>(m_arena.indirect_2.data(), m_block_size));
            if (err != core::error::ok)
            {
                return err;
            }
            inode_dirty = true;
        }
        err = read_block(ind, m_arena.indirect_1);
        if (err != core::error::ok)
        {
            return err;
        }
        uint32_t blk = core::read_le32_unchecked(m_arena.indirect_1.data() + i1 * 4U);
        if (blk == 0U)
        {
            err = ensure_zeroed_block(blk);
            if (err != core::error::ok)
            {
                return err;
            }
            (void)core::store_le32(m_arena.indirect_1, i1 * 4U, blk);
            err =
                write_block(ind, std::span<const uint8_t>(m_arena.indirect_1.data(), m_block_size));
            if (err != core::error::ok)
            {
                return err;
            }
            inode_dirty = true;
        }
        if (inode_dirty)
        {
            err = write_inode(ino_num, ino);
            if (err != core::error::ok)
            {
                return err;
            }
        }
        out_phys = blk;
        return core::error::ok;
    }

    idx -= p * p;
    if (idx < p * p * p)
    {
        bool inode_dirty = (ino.block[k_tind_block] == 0U);
        core::error err = ensure_zeroed_block(ino.block[k_tind_block]);
        if (err != core::error::ok)
        {
            return err;
        }
        err = read_block(ino.block[k_tind_block], m_arena.indirect_3);
        if (err != core::error::ok)
        {
            return err;
        }
        const std::size_t i3 = static_cast<std::size_t>(idx / (p * p));
        const uint64_t rem = idx % (p * p);
        const std::size_t i2 = static_cast<std::size_t>(rem / p);
        const std::size_t i1 = static_cast<std::size_t>(rem % p);

        uint32_t dind = core::read_le32_unchecked(m_arena.indirect_3.data() + i3 * 4U);
        if (dind == 0U)
        {
            err = ensure_zeroed_block(dind);
            if (err != core::error::ok)
            {
                return err;
            }
            (void)core::store_le32(m_arena.indirect_3, i3 * 4U, dind);
            err = write_block(ino.block[k_tind_block],
                              std::span<const uint8_t>(m_arena.indirect_3.data(), m_block_size));
            if (err != core::error::ok)
            {
                return err;
            }
            inode_dirty = true;
        }
        err = read_block(dind, m_arena.indirect_2);
        if (err != core::error::ok)
        {
            return err;
        }
        uint32_t ind = core::read_le32_unchecked(m_arena.indirect_2.data() + i2 * 4U);
        if (ind == 0U)
        {
            err = ensure_zeroed_block(ind);
            if (err != core::error::ok)
            {
                return err;
            }
            (void)core::store_le32(m_arena.indirect_2, i2 * 4U, ind);
            err = write_block(dind,
                              std::span<const uint8_t>(m_arena.indirect_2.data(), m_block_size));
            if (err != core::error::ok)
            {
                return err;
            }
            inode_dirty = true;
        }
        err = read_block(ind, m_arena.indirect_1);
        if (err != core::error::ok)
        {
            return err;
        }
        uint32_t blk = core::read_le32_unchecked(m_arena.indirect_1.data() + i1 * 4U);
        if (blk == 0U)
        {
            err = ensure_zeroed_block(blk);
            if (err != core::error::ok)
            {
                return err;
            }
            (void)core::store_le32(m_arena.indirect_1, i1 * 4U, blk);
            err =
                write_block(ind, std::span<const uint8_t>(m_arena.indirect_1.data(), m_block_size));
            if (err != core::error::ok)
            {
                return err;
            }
            inode_dirty = true;
        }
        if (inode_dirty)
        {
            err = write_inode(ino_num, ino);
            if (err != core::error::ok)
            {
                return err;
            }
        }
        out_phys = blk;
        return core::error::ok;
    }

    return core::error::no_space;
}

core::error ext_volume::free_indirect_tree(uint32_t block_num, uint32_t level,
                                           uint32_t first_idx_to_free, uint32_t& freed_512_sectors,
                                           bool& tree_emptied) noexcept
{
    tree_emptied = false;
    if (block_num == 0U)
    {
        tree_emptied = true;
        return core::error::ok;
    }

    const uint32_t secs_per_blk = m_block_size / 512U;
    const uint32_t p = m_ptrs_per_block;

    std::span<uint8_t> buf =
        (level == 1U)
            ? std::span<uint8_t>(m_arena.indirect_1.data(), m_block_size)
            : ((level == 2U) ? std::span<uint8_t>(m_arena.indirect_2.data(), m_block_size)
                             : std::span<uint8_t>(m_arena.indirect_3.data(), m_block_size));

    core::error err = read_block(block_num, buf);
    if (err != core::error::ok)
    {
        return err;
    }

    bool modified = false;
    bool any_remaining = false;

    const uint64_t sub_span =
        (level == 1U) ? 1U : ((level == 2U) ? p : (static_cast<uint64_t>(p) * p));

    for (uint32_t i = 0U; i < p; ++i)
    {
        const uint32_t child =
            core::read_le32_unchecked(buf.data() + static_cast<std::size_t>(i) * 4U);
        if (child == 0U)
        {
            continue;
        }
        const uint64_t entry_start = static_cast<uint64_t>(i) * sub_span;
        const uint64_t entry_end = entry_start + sub_span;
        if (entry_end <= first_idx_to_free)
        {
            any_remaining = true;
            continue;
        }

        if (level == 1U)
        {
            err = free_block(child);
            if (err != core::error::ok)
            {
                return err;
            }
            freed_512_sectors += secs_per_blk;
            (void)core::store_le32(buf, static_cast<std::size_t>(i) * 4U, 0U);
            modified = true;
        }
        else
        {
            const uint32_t sub_first = (first_idx_to_free > entry_start)
                                           ? static_cast<uint32_t>(first_idx_to_free - entry_start)
                                           : 0U;
            bool child_emptied = false;
            err =
                free_indirect_tree(child, level - 1U, sub_first, freed_512_sectors, child_emptied);
            if (err != core::error::ok)
            {
                return err;
            }
            if (child_emptied)
            {
                (void)core::store_le32(buf, static_cast<std::size_t>(i) * 4U, 0U);
                modified = true;
            }
            else
            {
                any_remaining = true;
            }
        }
    }

    if (!any_remaining)
    {
        err = free_block(block_num);
        if (err != core::error::ok)
        {
            return err;
        }
        freed_512_sectors += secs_per_blk;
        tree_emptied = true;
        return core::error::ok;
    }

    if (modified)
    {
        return write_block(block_num, buf);
    }
    return core::error::ok;
}

core::error ext_volume::free_extent_node(uint32_t ino_num, const inode& ino, uint64_t node_blk,
                                         uint16_t expected_depth, uint32_t first_lblock,
                                         uint32_t& freed_512_sectors, bool& node_emptied) noexcept
{
    node_emptied = false;
    if (node_blk == 0U || node_blk >= m_sb.blocks_count)
    {
        return core::error::corrupt_metadata;
    }
    if (expected_depth > 2U)
    {
        return core::error::unsupported;
    }

    const uint32_t secs_per_blk = m_block_size / 512U;
    std::span<uint8_t> buf =
        (expected_depth == 0U)
            ? std::span<uint8_t>(m_arena.indirect_1.data(), m_block_size)
            : ((expected_depth == 1U)
                   ? std::span<uint8_t>(m_arena.indirect_2.data(), m_block_size)
                   : std::span<uint8_t>(m_arena.indirect_3.data(), m_block_size));

    core::error err = read_block(node_blk, buf);
    if (err != core::error::ok)
    {
        return err;
    }

    extent_header hdr{};
    if (!parse_extent_header(buf, hdr) || hdr.magic != k_extent_magic ||
        hdr.depth != expected_depth || hdr.entries > hdr.max_entries ||
        static_cast<std::size_t>(12U + hdr.entries * 12U) > buf.size())
    {
        return core::error::corrupt_metadata;
    }

    bool modified = false;

    if (expected_depth == 0U)
    {
        uint16_t keep = 0U;
        for (uint16_t i = 0U; i < hdr.entries; ++i)
        {
            const std::size_t off = 12U + static_cast<std::size_t>(i) * 12U;
            extent_leaf leaf{};
            (void)parse_extent_leaf(buf.subspan(off, 12U), leaf);
            const uint32_t len = leaf.actual_len();
            const uint32_t leaf_end = leaf.block + len;

            if (leaf_end <= first_lblock)
            {
                if (keep != i)
                {
                    serialize_extent_leaf(
                        leaf, buf.subspan(12U + static_cast<std::size_t>(keep) * 12U, 12U));
                    modified = true;
                }
                ++keep;
            }
            else if (leaf.block >= first_lblock)
            {
                for (uint32_t k = 0U; k < len; ++k)
                {
                    err = free_block(static_cast<uint32_t>(leaf.start + k));
                    if (err != core::error::ok)
                    {
                        return err;
                    }
                    freed_512_sectors += secs_per_blk;
                }
                modified = true;
            }
            else
            {
                // Partial trim: keep [leaf.block .. first_lblock)
                const uint32_t keep_len = first_lblock - leaf.block;
                for (uint32_t k = keep_len; k < len; ++k)
                {
                    err = free_block(static_cast<uint32_t>(leaf.start + k));
                    if (err != core::error::ok)
                    {
                        return err;
                    }
                    freed_512_sectors += secs_per_blk;
                }
                leaf.len = leaf.is_unwritten() ? static_cast<uint16_t>(keep_len + 32768U)
                                               : static_cast<uint16_t>(keep_len);
                serialize_extent_leaf(leaf,
                                      buf.subspan(12U + static_cast<std::size_t>(keep) * 12U, 12U));
                ++keep;
                modified = true;
            }
        }

        if (keep == 0U)
        {
            err = free_block(static_cast<uint32_t>(node_blk));
            if (err != core::error::ok)
            {
                return err;
            }
            freed_512_sectors += secs_per_blk;
            node_emptied = true;
            return core::error::ok;
        }

        if (modified)
        {
            if (keep < hdr.entries)
            {
                std::memset(buf.data() + 12U + static_cast<std::size_t>(keep) * 12U, 0,
                            static_cast<std::size_t>(hdr.entries - keep) * 12U);
            }
            hdr.entries = keep;
            serialize_extent_header(hdr, buf.subspan(0U, 12U));
            if (m_sb.has_metadata_csum())
            {
                const std::size_t tail_off = 12U + static_cast<std::size_t>(hdr.max_entries) * 12U;
                update_extent_block_checksum(m_csum_seed, ino_num, ino.generation, buf, tail_off);
            }
            return write_block(node_blk, buf);
        }
        return core::error::ok;
    }

    // Internal index node (expected_depth >= 1)
    uint16_t keep = 0U;
    for (uint16_t i = 0U; i < hdr.entries; ++i)
    {
        const std::size_t off = 12U + static_cast<std::size_t>(i) * 12U;
        extent_idx idx{};
        (void)parse_extent_idx(buf.subspan(off, 12U), idx);

        bool child_emptied = false;
        err = free_extent_node(ino_num, ino, idx.leaf, static_cast<uint16_t>(expected_depth - 1U),
                               first_lblock, freed_512_sectors, child_emptied);
        if (err != core::error::ok)
        {
            return err;
        }
        if (child_emptied)
        {
            modified = true;
        }
        else
        {
            if (keep != i)
            {
                serialize_extent_idx(idx,
                                     buf.subspan(12U + static_cast<std::size_t>(keep) * 12U, 12U));
                modified = true;
            }
            ++keep;
        }
    }

    if (keep == 0U)
    {
        err = free_block(static_cast<uint32_t>(node_blk));
        if (err != core::error::ok)
        {
            return err;
        }
        freed_512_sectors += secs_per_blk;
        node_emptied = true;
        return core::error::ok;
    }

    if (modified)
    {
        if (keep < hdr.entries)
        {
            std::memset(buf.data() + 12U + static_cast<std::size_t>(keep) * 12U, 0,
                        static_cast<std::size_t>(hdr.entries - keep) * 12U);
        }
        hdr.entries = keep;
        serialize_extent_header(hdr, buf.subspan(0U, 12U));
        if (m_sb.has_metadata_csum())
        {
            const std::size_t tail_off = 12U + static_cast<std::size_t>(hdr.max_entries) * 12U;
            update_extent_block_checksum(m_csum_seed, ino_num, ino.generation, buf, tail_off);
        }
        return write_block(node_blk, buf);
    }
    return core::error::ok;
}

core::error ext_volume::free_extent_blocks_from(uint32_t ino_num, inode& ino,
                                                uint32_t first_lblock) noexcept
{
    uint8_t root_buf[60]{};
    for (std::size_t i = 0U; i < k_n_blocks; ++i)
    {
        (void)core::store_le32(root_buf, i * 4U, ino.block[i]);
    }
    const std::span<uint8_t> root_span(root_buf, sizeof(root_buf));

    extent_header hdr{};
    if (!parse_extent_header(root_span, hdr) || hdr.magic != k_extent_magic ||
        hdr.entries > hdr.max_entries ||
        static_cast<std::size_t>(12U + hdr.entries * 12U) > root_span.size())
    {
        return core::error::corrupt_metadata;
    }

    const uint32_t secs_per_blk = m_block_size / 512U;
    uint32_t freed_sectors = 0U;

    if (hdr.depth == 0U)
    {
        uint16_t keep = 0U;
        for (uint16_t i = 0U; i < hdr.entries; ++i)
        {
            const std::size_t off = 12U + static_cast<std::size_t>(i) * 12U;
            extent_leaf leaf{};
            (void)parse_extent_leaf(root_span.subspan(off, 12U), leaf);
            const uint32_t len = leaf.actual_len();
            const uint32_t leaf_end = leaf.block + len;

            if (leaf_end <= first_lblock)
            {
                if (keep != i)
                {
                    serialize_extent_leaf(
                        leaf, root_span.subspan(12U + static_cast<std::size_t>(keep) * 12U, 12U));
                }
                ++keep;
            }
            else if (leaf.block >= first_lblock)
            {
                for (uint32_t k = 0U; k < len; ++k)
                {
                    const core::error err = free_block(static_cast<uint32_t>(leaf.start + k));
                    if (err != core::error::ok)
                    {
                        return err;
                    }
                    freed_sectors += secs_per_blk;
                }
            }
            else
            {
                const uint32_t keep_len = first_lblock - leaf.block;
                for (uint32_t k = keep_len; k < len; ++k)
                {
                    const core::error err = free_block(static_cast<uint32_t>(leaf.start + k));
                    if (err != core::error::ok)
                    {
                        return err;
                    }
                    freed_sectors += secs_per_blk;
                }
                leaf.len = leaf.is_unwritten() ? static_cast<uint16_t>(keep_len + 32768U)
                                               : static_cast<uint16_t>(keep_len);
                serialize_extent_leaf(
                    leaf, root_span.subspan(12U + static_cast<std::size_t>(keep) * 12U, 12U));
                ++keep;
            }
        }
        if (keep < hdr.entries)
        {
            std::memset(root_buf + 12U + static_cast<std::size_t>(keep) * 12U, 0,
                        static_cast<std::size_t>(hdr.entries - keep) * 12U);
        }
        hdr.entries = keep;
        serialize_extent_header(hdr, root_span.subspan(0U, 12U));
    }
    else
    {
        uint16_t keep = 0U;
        for (uint16_t i = 0U; i < hdr.entries; ++i)
        {
            const std::size_t off = 12U + static_cast<std::size_t>(i) * 12U;
            extent_idx idx{};
            (void)parse_extent_idx(root_span.subspan(off, 12U), idx);

            bool child_emptied = false;
            const core::error err =
                free_extent_node(ino_num, ino, idx.leaf, static_cast<uint16_t>(hdr.depth - 1U),
                                 first_lblock, freed_sectors, child_emptied);
            if (err != core::error::ok)
            {
                return err;
            }
            if (!child_emptied)
            {
                if (keep != i)
                {
                    serialize_extent_idx(
                        idx, root_span.subspan(12U + static_cast<std::size_t>(keep) * 12U, 12U));
                }
                ++keep;
            }
        }
        if (keep < hdr.entries)
        {
            std::memset(root_buf + 12U + static_cast<std::size_t>(keep) * 12U, 0,
                        static_cast<std::size_t>(hdr.entries - keep) * 12U);
        }
        hdr.entries = keep;
        if (keep == 0U)
        {
            hdr.depth = 0U;
        }
        serialize_extent_header(hdr, root_span.subspan(0U, 12U));
    }

    for (std::size_t i = 0U; i < k_n_blocks; ++i)
    {
        ino.block[i] = core::read_le32_unchecked(root_buf + i * 4U);
    }

    if (freed_sectors <= ino.blocks_lo)
    {
        ino.blocks_lo -= freed_sectors;
    }
    else
    {
        ino.blocks_lo = 0U;
    }
    return core::error::ok;
}

core::error ext_volume::free_inode_blocks_from(uint32_t ino_num, inode& ino,
                                               uint32_t first_lblock) noexcept
{
    if (ino.uses_extents())
    {
        return free_extent_blocks_from(ino_num, ino, first_lblock);
    }

    const uint32_t secs_per_blk = m_block_size / 512U;
    uint32_t freed_sectors = 0U;

    // Direct blocks
    for (uint32_t i = first_lblock; i < k_direct_blocks; ++i)
    {
        if (ino.block[i] != 0U)
        {
            const core::error err = free_block(ino.block[i]);
            if (err != core::error::ok)
            {
                return err;
            }
            ino.block[i] = 0U;
            freed_sectors += secs_per_blk;
        }
    }

    const uint64_t p = m_ptrs_per_block;
    const uint64_t ind_start = k_direct_blocks;
    const uint64_t dind_start = ind_start + p;
    const uint64_t tind_start = dind_start + p * p;

    if (ino.block[k_ind_block] != 0U && first_lblock < dind_start)
    {
        const uint32_t sub =
            (first_lblock > ind_start) ? static_cast<uint32_t>(first_lblock - ind_start) : 0U;
        bool emptied = false;
        const core::error err =
            free_indirect_tree(ino.block[k_ind_block], 1U, sub, freed_sectors, emptied);
        if (err != core::error::ok)
        {
            return err;
        }
        if (emptied)
        {
            ino.block[k_ind_block] = 0U;
        }
    }

    if (ino.block[k_dind_block] != 0U && first_lblock < tind_start)
    {
        const uint32_t sub =
            (first_lblock > dind_start) ? static_cast<uint32_t>(first_lblock - dind_start) : 0U;
        bool emptied = false;
        const core::error err =
            free_indirect_tree(ino.block[k_dind_block], 2U, sub, freed_sectors, emptied);
        if (err != core::error::ok)
        {
            return err;
        }
        if (emptied)
        {
            ino.block[k_dind_block] = 0U;
        }
    }

    if (ino.block[k_tind_block] != 0U)
    {
        const uint32_t sub =
            (first_lblock > tind_start) ? static_cast<uint32_t>(first_lblock - tind_start) : 0U;
        bool emptied = false;
        const core::error err =
            free_indirect_tree(ino.block[k_tind_block], 3U, sub, freed_sectors, emptied);
        if (err != core::error::ok)
        {
            return err;
        }
        if (emptied)
        {
            ino.block[k_tind_block] = 0U;
        }
    }

    if (freed_sectors <= ino.blocks_lo)
    {
        ino.blocks_lo -= freed_sectors;
    }
    else
    {
        ino.blocks_lo = 0U;
    }
    return core::error::ok;
}

// ── Directory operations (Linear + HTree / DX indexed) ───────────────────────

bool ext_volume::dx_compute_hash(uint8_t hash_version, std::string_view name,
                                 uint32_t& out_hash) const noexcept
{
    if (hash_version == dx_hash_version::half_md4)
    {
        const bool is_unsigned = (m_sb.flags & sb_flags::unsigned_dir_hash) != 0U;
        out_hash = dx_hash_half_md4(name, m_sb.hash_seed, is_unsigned).major;
        return true;
    }
    if (hash_version == dx_hash_version::half_md4_unsigned)
    {
        out_hash = dx_hash_half_md4(name, m_sb.hash_seed, true).major;
        return true;
    }
    return false;
}

core::error ext_volume::dir_lookup_linear(const inode& dir_ino, std::string_view name,
                                          uint32_t& out_ino, uint8_t* out_ft) noexcept
{
    const uint32_t num_blocks = static_cast<uint32_t>(div_ceil_u64(dir_ino.size, m_block_size));
    for (uint32_t lb = 0U; lb < num_blocks; ++lb)
    {
        uint64_t phys = 0U;
        core::error err = map_block(dir_ino, lb, phys);
        if (err != core::error::ok)
        {
            return err;
        }
        if (phys == 0U)
        {
            continue;
        }
        err = read_block(phys, m_arena.dir_block);
        if (err != core::error::ok)
        {
            return err;
        }
        std::size_t off = 0U;
        while (off + 8U <= m_block_size)
        {
            const uint32_t entry_ino = core::read_le32_unchecked(m_arena.dir_block.data() + off);
            const uint16_t rec_len = core::read_le16_unchecked(m_arena.dir_block.data() + off + 4U);
            const uint8_t name_len = m_arena.dir_block[off + 6U];
            const uint8_t ft = m_arena.dir_block[off + 7U];
            if (rec_len < 8U || (rec_len & 3U) != 0U || off + rec_len > m_block_size)
            {
                return core::error::corrupt_metadata;
            }
            if (entry_ino != 0U && name_len == name.size() && off + 8U + name_len <= m_block_size)
            {
                const std::string_view entry_name(
                    reinterpret_cast<const char*>(m_arena.dir_block.data() + off + 8U), name_len);
                if (entry_name == name)
                {
                    out_ino = entry_ino;
                    if (out_ft != nullptr)
                    {
                        *out_ft = ft;
                    }
                    return core::error::ok;
                }
            }
            off += rec_len;
        }
    }
    return core::error::not_found;
}

core::error ext_volume::dir_lookup_htree(const inode& dir_ino, std::string_view name,
                                         uint32_t& out_ino, uint8_t* out_ft,
                                         bool* out_fallback) noexcept
{
    if (out_fallback != nullptr)
    {
        *out_fallback = false;
    }

    auto scan_leaf_block = [&](uint32_t leaf_lb, bool& found) noexcept -> core::error
    {
        found = false;
        uint64_t phys = 0U;
        core::error err = map_block(dir_ino, leaf_lb, phys);
        if (err != core::error::ok)
        {
            return err;
        }
        if (phys == 0U)
        {
            return core::error::ok;
        }
        err = read_block(phys, m_arena.dir_block);
        if (err != core::error::ok)
        {
            return err;
        }
        std::size_t off = 0U;
        while (off + 8U <= m_block_size)
        {
            const uint32_t entry_ino = core::read_le32_unchecked(m_arena.dir_block.data() + off);
            const uint16_t rec_len = core::read_le16_unchecked(m_arena.dir_block.data() + off + 4U);
            const uint8_t name_len = m_arena.dir_block[off + 6U];
            const uint8_t ft = m_arena.dir_block[off + 7U];
            if (rec_len < 8U || (rec_len & 3U) != 0U || off + rec_len > m_block_size)
            {
                return core::error::corrupt_metadata;
            }
            if (entry_ino != 0U && name_len == name.size() && off + 8U + name_len <= m_block_size)
            {
                const std::string_view entry_name(
                    reinterpret_cast<const char*>(m_arena.dir_block.data() + off + 8U), name_len);
                if (entry_name == name)
                {
                    out_ino = entry_ino;
                    if (out_ft != nullptr)
                    {
                        *out_ft = ft;
                    }
                    found = true;
                    return core::error::ok;
                }
            }
            off += rec_len;
        }
        return core::error::ok;
    };

    if (name == "." || name == "..")
    {
        bool found = false;
        const core::error err = scan_leaf_block(0U, found);
        if (err != core::error::ok)
        {
            return err;
        }
        return found ? core::error::ok : core::error::not_found;
    }

    uint64_t blk0_phys = 0U;
    core::error err = map_block(dir_ino, 0U, blk0_phys);
    if (err != core::error::ok)
    {
        return err;
    }
    if (blk0_phys == 0U)
    {
        return core::error::corrupt_metadata;
    }
    err = read_block(blk0_phys, m_arena.htree_block);
    if (err != core::error::ok)
    {
        return err;
    }

    const uint8_t* root = m_arena.htree_block.data();
    const uint32_t reserved_zero = core::read_le32_unchecked(root + k_dx_root_info_offset);
    const uint8_t hash_version = root[k_dx_root_info_offset + 4U];
    const uint8_t info_length = root[k_dx_root_info_offset + 5U];
    const uint8_t indirect_levels = root[k_dx_root_info_offset + 6U];
    std::size_t entries_off = k_dx_root_info_offset + static_cast<std::size_t>(info_length);
    if (reserved_zero != 0U || info_length < 8U || indirect_levels > 2U ||
        entries_off + k_dx_entry_size > m_block_size)
    {
        if (out_fallback != nullptr)
        {
            *out_fallback = true;
        }
        return core::error::not_found;
    }

    uint32_t target_hash = 0U;
    if (!dx_compute_hash(hash_version, name, target_hash))
    {
        if (out_fallback != nullptr)
        {
            *out_fallback = true;
        }
        return core::error::not_found;
    }

    uint16_t slot = 0U;
    uint16_t count = 0U;
    for (uint8_t lvl = 0U; lvl <= indirect_levels; ++lvl)
    {
        const uint8_t* node = m_arena.htree_block.data();
        const uint16_t limit = core::read_le16_unchecked(node + entries_off);
        count = core::read_le16_unchecked(node + entries_off + 2U);
        if (count == 0U || count > limit ||
            entries_off + static_cast<std::size_t>(limit) * k_dx_entry_size > m_block_size)
        {
            return core::error::corrupt_metadata;
        }

        // Binary search dx_entries[1 .. count - 1]
        slot = 0U;
        if (count > 1U)
        {
            uint16_t lo = 1U;
            uint16_t hi = static_cast<uint16_t>(count - 1U);
            while (lo <= hi)
            {
                const uint16_t mid = static_cast<uint16_t>(lo + (hi - lo) / 2U);
                const uint32_t mid_hash = core::read_le32_unchecked(
                    node + entries_off + static_cast<std::size_t>(mid) * k_dx_entry_size);
                if (mid_hash <= target_hash)
                {
                    slot = mid;
                    lo = static_cast<uint16_t>(mid + 1U);
                }
                else
                {
                    if (mid == 0U)
                    {
                        break;
                    }
                    hi = static_cast<uint16_t>(mid - 1U);
                }
            }
        }

        if (lvl < indirect_levels)
        {
            const uint32_t child_lb =
                core::read_le32_unchecked(node + entries_off +
                                          static_cast<std::size_t>(slot) * k_dx_entry_size + 4U) &
                0x00FFFFFFU;
            uint64_t child_phys = 0U;
            err = map_block(dir_ino, child_lb, child_phys);
            if (err != core::error::ok || child_phys == 0U)
            {
                return (err != core::error::ok) ? err : core::error::corrupt_metadata;
            }
            err = read_block(child_phys, m_arena.htree_block);
            if (err != core::error::ok)
            {
                return err;
            }
            entries_off = k_dx_node_entries_offset;
        }
    }

    // Scan selected leaf block and any hash-collision continuation blocks (LSB == 1)
    const uint8_t* leaf_idx_node = m_arena.htree_block.data();
    for (;;)
    {
        const uint32_t leaf_lb =
            core::read_le32_unchecked(leaf_idx_node + entries_off +
                                      static_cast<std::size_t>(slot) * k_dx_entry_size + 4U) &
            0x00FFFFFFU;
        bool found = false;
        err = scan_leaf_block(leaf_lb, found);
        if (err != core::error::ok)
        {
            return err;
        }
        if (found)
        {
            return core::error::ok;
        }
        if (static_cast<uint32_t>(slot) + 1U >= count)
        {
            break;
        }
        const uint32_t next_hash = core::read_le32_unchecked(
            leaf_idx_node + entries_off +
            static_cast<std::size_t>(static_cast<uint32_t>(slot) + 1U) * k_dx_entry_size);
        if ((next_hash & 1U) == 0U)
        {
            break;
        }
        ++slot;
    }
    return core::error::not_found;
}

core::error ext_volume::dir_lookup(const inode& dir_ino, std::string_view name, uint32_t& out_ino,
                                   uint8_t* out_ft) noexcept
{
    if (!dir_ino.is_dir())
    {
        return core::error::not_a_directory;
    }
    if ((dir_ino.flags & inode_flags::dir_index) != 0U && dir_ino.size >= m_block_size)
    {
        bool fallback = false;
        const core::error err = dir_lookup_htree(dir_ino, name, out_ino, out_ft, &fallback);
        if (!fallback)
        {
            return err;
        }
    }
    return dir_lookup_linear(dir_ino, name, out_ino, out_ft);
}

core::error ext_volume::dx_promote_dir(uint32_t dir_ino_num, inode& dir_ino) noexcept
{
    uint64_t blk0_phys = 0U;
    core::error err = map_block(dir_ino, 0U, blk0_phys);
    if (err != core::error::ok || blk0_phys == 0U)
    {
        return (err != core::error::ok) ? err : core::error::corrupt_metadata;
    }
    err = read_block(blk0_phys, m_arena.htree_block);
    if (err != core::error::ok)
    {
        return err;
    }

    const uint8_t* old0 = m_arena.htree_block.data();
    const uint32_t dot_ino = core::read_le32_unchecked(old0 + 0U);
    const uint16_t dot_rec_len = core::read_le16_unchecked(old0 + 4U);
    if (dot_ino == 0U || dot_rec_len < 12U || dot_rec_len >= m_block_size)
    {
        return core::error::corrupt_metadata;
    }
    const uint32_t dotdot_ino = core::read_le32_unchecked(old0 + dot_rec_len);
    const uint16_t dotdot_rec_len = core::read_le16_unchecked(old0 + dot_rec_len + 4U);
    const std::size_t entries_start =
        static_cast<std::size_t>(dot_rec_len) + static_cast<std::size_t>(dotdot_rec_len);
    if (dotdot_ino == 0U || dotdot_rec_len < 12U || entries_start > m_block_size)
    {
        return core::error::corrupt_metadata;
    }

    // Allocate logical block 1 as the first HTree leaf block
    uint32_t leaf_phys = 0U;
    err = get_or_alloc_block(dir_ino_num, dir_ino, 1U, leaf_phys);
    if (err != core::error::ok)
    {
        return err;
    }

    const bool has_csum = m_sb.has_metadata_csum();
    const std::size_t usable_size =
        has_csum ? (m_block_size - k_dir_entry_tail_size) : m_block_size;

    // Pack all live entries after ".." from old block 0 into leaf block 1
    std::memset(m_arena.dir_block.data(), 0, m_block_size);
    const std::span<uint8_t> leaf(m_arena.dir_block.data(), m_block_size);
    std::size_t dst_off = 0U;
    std::size_t last_off = SIZE_MAX;
    std::size_t src_off = entries_start;
    while (src_off + 8U <= usable_size)
    {
        const uint32_t e_ino = core::read_le32_unchecked(old0 + src_off);
        const uint16_t e_rec_len = core::read_le16_unchecked(old0 + src_off + 4U);
        const uint8_t e_name_len = old0[src_off + 6U];
        const uint8_t e_ft = old0[src_off + 7U];
        if (e_rec_len < 8U || (e_rec_len & 3U) != 0U || src_off + e_rec_len > m_block_size)
        {
            return core::error::corrupt_metadata;
        }
        if (e_ino != 0U && e_name_len > 0U && src_off + 8U + e_name_len <= m_block_size)
        {
            const uint16_t min_len = dir_entry_min_len(e_name_len);
            if (dst_off + min_len > usable_size)
            {
                return core::error::corrupt_metadata;
            }
            (void)core::store_le32(leaf, dst_off + 0U, e_ino);
            (void)core::store_le16(leaf, dst_off + 4U, min_len);
            leaf[dst_off + 6U] = e_name_len;
            leaf[dst_off + 7U] = e_ft;
            std::memcpy(leaf.data() + dst_off + 8U, old0 + src_off + 8U, e_name_len);
            last_off = dst_off;
            dst_off += min_len;
        }
        src_off += e_rec_len;
    }

    if (last_off != SIZE_MAX)
    {
        (void)core::store_le16(leaf, last_off + 4U, static_cast<uint16_t>(usable_size - last_off));
    }
    else
    {
        (void)core::store_le32(leaf, 0U, 0U);
        (void)core::store_le16(leaf, 4U, static_cast<uint16_t>(usable_size));
    }

    if (has_csum)
    {
        update_dir_block_checksum(m_csum_seed, dir_ino_num, dir_ino.generation, leaf);
    }
    err = write_block(leaf_phys, leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    // Rebuild logical block 0 as dx_root
    std::memset(m_arena.htree_block.data(), 0, m_block_size);
    const std::span<uint8_t> root(m_arena.htree_block.data(), m_block_size);
    const uint8_t dir_file_type = m_sb.has_filetype() ? dir_ft::dir : dir_ft::unknown;

    // "." entry (12 bytes)
    (void)core::store_le32(root, 0x00U, dot_ino);
    (void)core::store_le16(root, 0x04U, 12U);
    root[0x06U] = 1U;
    root[0x07U] = dir_file_type;
    root[0x08U] = '.';

    // ".." entry spanning remainder of block 0
    (void)core::store_le32(root, 0x0CU, dotdot_ino);
    (void)core::store_le16(root, 0x10U, static_cast<uint16_t>(m_block_size - 12U));
    root[0x12U] = 2U;
    root[0x13U] = dir_file_type;
    root[0x14U] = '.';
    root[0x15U] = '.';

    // dx_root_info at 0x18
    const uint8_t h_ver = (m_sb.def_hash_version == dx_hash_version::half_md4 ||
                           m_sb.def_hash_version == dx_hash_version::half_md4_unsigned)
                              ? m_sb.def_hash_version
                              : dx_hash_version::half_md4;
    (void)core::store_le32(root, k_dx_root_info_offset + 0U, 0U);
    root[k_dx_root_info_offset + 4U] = h_ver;
    root[k_dx_root_info_offset + 5U] = 8U;
    root[k_dx_root_info_offset + 6U] = 0U;
    root[k_dx_root_info_offset + 7U] = 0U;

    // dx_countlimit + entries[0] at 0x20
    const std::size_t dx_space =
        m_block_size - k_dx_root_entries_offset - (has_csum ? k_dx_tail_size : 0U);
    const uint16_t limit = static_cast<uint16_t>(dx_space / k_dx_entry_size);
    (void)core::store_le16(root, k_dx_root_entries_offset + 0U, limit);
    (void)core::store_le16(root, k_dx_root_entries_offset + 2U, 1U);
    (void)core::store_le32(root, k_dx_root_entries_offset + 4U, 1U);

    if (has_csum)
    {
        update_dx_block_checksum(m_csum_seed, dir_ino_num, dir_ino.generation, root,
                                 k_dx_root_entries_offset, 1U, limit);
    }

    err = write_block(blk0_phys, root);
    if (err != core::error::ok)
    {
        return err;
    }

    dir_ino.size = static_cast<uint64_t>(m_block_size) * 2U;
    dir_ino.flags |= inode_flags::dir_index;
    return write_inode(dir_ino_num, dir_ino);
}

core::error ext_volume::dx_split_leaf(uint32_t dir_ino_num, inode& dir_ino, uint64_t blk0_phys,
                                      uint64_t leaf_phys, uint16_t slot, uint16_t count,
                                      uint16_t limit, std::size_t entries_off, uint8_t hash_version,
                                      std::string_view name, uint32_t target_ino, uint8_t stored_ft,
                                      uint32_t new_hash) noexcept
{
    if (count >= limit)
    {
        return core::error::no_space;
    }

    // Allocate new leaf block first (get_or_alloc_block may use indirect_1/indirect_2)
    const uint32_t new_lb = static_cast<uint32_t>(div_ceil_u64(dir_ino.size, m_block_size));
    uint32_t new_phys = 0U;
    core::error err = get_or_alloc_block(dir_ino_num, dir_ino, new_lb, new_phys);
    if (err != core::error::ok)
    {
        return err;
    }

    // Ensure original leaf is in m_arena.dir_block
    err = read_block(leaf_phys, m_arena.dir_block);
    if (err != core::error::ok)
    {
        return err;
    }

    struct dx_map_entry
    {
        uint32_t hash{0U};
        uint16_t off{0U};
        uint16_t size{0U};
    };

    // Max entries in a 4 KiB block is 4096 / 12 = 341
    constexpr std::size_t k_max_entries_per_block = 342U;
    std::array<dx_map_entry, k_max_entries_per_block> map{};
    std::size_t n_entries = 0U;

    const bool has_csum = m_sb.has_metadata_csum();
    const std::size_t usable_size =
        has_csum ? (m_block_size - k_dir_entry_tail_size) : m_block_size;
    const uint8_t* src = m_arena.dir_block.data();

    std::size_t off = 0U;
    while (off + 8U <= usable_size)
    {
        const uint32_t e_ino = core::read_le32_unchecked(src + off);
        const uint16_t e_rec_len = core::read_le16_unchecked(src + off + 4U);
        const uint8_t e_name_len = src[off + 6U];
        if (e_rec_len < 8U || (e_rec_len & 3U) != 0U || off + e_rec_len > m_block_size)
        {
            return core::error::corrupt_metadata;
        }
        if (e_ino != 0U && e_name_len > 0U && off + 8U + e_name_len <= m_block_size)
        {
            if (n_entries >= k_max_entries_per_block)
            {
                return core::error::corrupt_metadata;
            }
            const std::string_view ename(reinterpret_cast<const char*>(src + off + 8U), e_name_len);
            uint32_t eh = 0U;
            if (!dx_compute_hash(hash_version, ename, eh))
            {
                return core::error::unsupported;
            }
            map[n_entries++] = dx_map_entry{
                .hash = eh,
                .off = static_cast<uint16_t>(off),
                .size = dir_entry_min_len(e_name_len),
            };
        }
        off += e_rec_len;
    }

    if (n_entries < 2U)
    {
        return core::error::corrupt_metadata;
    }

    std::sort(map.begin(), map.begin() + static_cast<std::ptrdiff_t>(n_entries),
              [](const dx_map_entry& a, const dx_map_entry& b) noexcept -> bool
              {
                  if (a.hash != b.hash)
                  {
                      return a.hash < b.hash;
                  }
                  return a.off < b.off;
              });

    // Find median split point by byte size
    const std::size_t half_bytes = usable_size / 2U;
    std::size_t acc = 0U;
    std::size_t split = 1U;
    for (std::size_t i = 0U; i + 1U < n_entries; ++i)
    {
        acc += map[i].size;
        split = i + 1U;
        if (acc >= half_bytes)
        {
            break;
        }
    }

    const uint32_t split_hash = map[split].hash;
    const bool continued = (map[split - 1U].hash == split_hash);
    const uint32_t entry_hash = continued ? (split_hash | 1U) : (split_hash & ~uint32_t{1U});

    // Pack left half [0 .. split) into m_arena.indirect_2 and right half [split .. n) into
    // m_arena.indirect_3
    auto pack_half = [&](std::span<uint8_t> dst, std::size_t begin_idx, std::size_t end_idx,
                         bool insert_new, bool& inserted) noexcept -> core::error
    {
        inserted = false;
        std::memset(dst.data(), 0, m_block_size);
        std::size_t d_off = 0U;
        std::size_t last_off = SIZE_MAX;
        for (std::size_t i = begin_idx; i < end_idx; ++i)
        {
            const std::size_t s_off = map[i].off;
            const uint32_t e_ino = core::read_le32_unchecked(src + s_off);
            const uint8_t e_name_len = src[s_off + 6U];
            const uint8_t e_ft = src[s_off + 7U];
            const uint16_t min_len = map[i].size;
            if (d_off + min_len > usable_size)
            {
                return core::error::no_space;
            }
            (void)core::store_le32(dst, d_off + 0U, e_ino);
            (void)core::store_le16(dst, d_off + 4U, min_len);
            dst[d_off + 6U] = e_name_len;
            dst[d_off + 7U] = e_ft;
            std::memcpy(dst.data() + d_off + 8U, src + s_off + 8U, e_name_len);
            last_off = d_off;
            d_off += min_len;
        }
        if (insert_new)
        {
            const uint16_t needed = dir_entry_min_len(static_cast<uint8_t>(name.size()));
            if (d_off + needed <= usable_size)
            {
                (void)core::store_le32(dst, d_off + 0U, target_ino);
                (void)core::store_le16(dst, d_off + 4U, needed);
                dst[d_off + 6U] = static_cast<uint8_t>(name.size());
                dst[d_off + 7U] = stored_ft;
                std::memcpy(dst.data() + d_off + 8U, name.data(), name.size());
                last_off = d_off;
                d_off += needed;
                inserted = true;
            }
        }
        if (last_off != SIZE_MAX)
        {
            (void)core::store_le16(dst, last_off + 4U,
                                   static_cast<uint16_t>(usable_size - last_off));
        }
        else
        {
            (void)core::store_le32(dst, 0U, 0U);
            (void)core::store_le16(dst, 4U, static_cast<uint16_t>(usable_size));
        }
        if (has_csum)
        {
            update_dir_block_checksum(m_csum_seed, dir_ino_num, dir_ino.generation, dst);
        }
        return core::error::ok;
    };

    const bool goes_right = (new_hash >= split_hash);
    bool inserted_left = false;
    bool inserted_right = false;
    const std::span<uint8_t> left_blk(m_arena.indirect_2.data(), m_block_size);
    const std::span<uint8_t> right_blk(m_arena.indirect_3.data(), m_block_size);

    err = pack_half(left_blk, 0U, split, !goes_right, inserted_left);
    if (err != core::error::ok)
    {
        return err;
    }
    err = pack_half(right_blk, split, n_entries, goes_right, inserted_right);
    if (err != core::error::ok)
    {
        return err;
    }
    if (!inserted_left && !inserted_right)
    {
        return core::error::no_space;
    }

    err = write_block(leaf_phys, left_blk);
    if (err != core::error::ok)
    {
        return err;
    }
    err = write_block(new_phys, right_blk);
    if (err != core::error::ok)
    {
        return err;
    }

    // Re-read dx_root into m_arena.htree_block and insert {entry_hash, new_lb} at slot + 1
    err = read_block(blk0_phys, m_arena.htree_block);
    if (err != core::error::ok)
    {
        return err;
    }
    const std::span<uint8_t> root(m_arena.htree_block.data(), m_block_size);
    const uint16_t insert_pos = static_cast<uint16_t>(slot + 1U);
    if (insert_pos < count)
    {
        const std::size_t move_src =
            entries_off + static_cast<std::size_t>(insert_pos) * k_dx_entry_size;
        const std::size_t move_dst =
            entries_off + static_cast<std::size_t>(insert_pos + 1U) * k_dx_entry_size;
        const std::size_t move_bytes =
            static_cast<std::size_t>(count - insert_pos) * k_dx_entry_size;
        std::memmove(root.data() + move_dst, root.data() + move_src, move_bytes);
    }
    const std::size_t ins_off =
        entries_off + static_cast<std::size_t>(insert_pos) * k_dx_entry_size;
    (void)core::store_le32(root, ins_off + 0U, entry_hash);
    (void)core::store_le32(root, ins_off + 4U, new_lb);

    const uint16_t new_count = static_cast<uint16_t>(count + 1U);
    (void)core::store_le16(root, entries_off + 2U, new_count);
    if (has_csum)
    {
        update_dx_block_checksum(m_csum_seed, dir_ino_num, dir_ino.generation, root, entries_off,
                                 new_count, limit);
    }

    err = write_block(blk0_phys, root);
    if (err != core::error::ok)
    {
        return err;
    }

    dir_ino.size = static_cast<uint64_t>(new_lb + 1U) * m_block_size;
    return write_inode(dir_ino_num, dir_ino);
}

core::error ext_volume::dir_add_entry(uint32_t dir_ino_num, inode& dir_ino, std::string_view name,
                                      uint32_t target_ino, uint8_t file_type) noexcept
{
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (name.empty() || name.size() > fs::k_max_name_len)
    {
        return core::error::name_too_long;
    }
    const uint16_t needed = dir_entry_min_len(static_cast<uint8_t>(name.size()));
    const uint8_t stored_ft = m_sb.has_filetype() ? file_type : dir_ft::unknown;
    const bool has_csum = m_sb.has_metadata_csum();

    auto try_insert_in_block = [&](uint64_t phys, bool& inserted) noexcept -> core::error
    {
        inserted = false;
        core::error err = read_block(phys, m_arena.dir_block);
        if (err != core::error::ok)
        {
            return err;
        }
        const std::span<uint8_t> db(m_arena.dir_block.data(), m_block_size);
        const std::size_t tail_pos =
            has_csum ? (m_block_size - k_dir_entry_tail_size) : m_block_size;
        std::size_t off = 0U;
        while (off + 8U <= m_block_size)
        {
            const uint32_t entry_ino = core::read_le32_unchecked(db.data() + off);
            const uint16_t rec_len = core::read_le16_unchecked(db.data() + off + 4U);
            const uint8_t name_len = db[off + 6U];
            if (rec_len < 8U || (rec_len & 3U) != 0U || off + rec_len > m_block_size)
            {
                return core::error::corrupt_metadata;
            }
            if (has_csum && off == tail_pos && entry_ino == 0U &&
                rec_len == k_dir_entry_tail_size && db[off + 7U] == dir_ft::dir_csum)
            {
                break;
            }
            if (entry_ino == 0U && rec_len >= needed)
            {
                (void)core::store_le32(db, off, target_ino);
                (void)core::store_le16(db, off + 4U, rec_len);
                db[off + 6U] = static_cast<uint8_t>(name.size());
                db[off + 7U] = stored_ft;
                std::memcpy(db.data() + off + 8U, name.data(), name.size());
                if (has_csum)
                {
                    update_dir_block_checksum(m_csum_seed, dir_ino_num, dir_ino.generation, db);
                }
                inserted = true;
                return write_block(phys, db);
            }
            if (entry_ino != 0U)
            {
                const uint16_t actual_len = dir_entry_min_len(name_len);
                if (rec_len >= actual_len + needed)
                {
                    const uint16_t new_rec_len = static_cast<uint16_t>(rec_len - actual_len);
                    (void)core::store_le16(db, off + 4U, actual_len);
                    const std::size_t new_off = off + actual_len;
                    (void)core::store_le32(db, new_off, target_ino);
                    (void)core::store_le16(db, new_off + 4U, new_rec_len);
                    db[new_off + 6U] = static_cast<uint8_t>(name.size());
                    db[new_off + 7U] = stored_ft;
                    std::memcpy(db.data() + new_off + 8U, name.data(), name.size());
                    if (has_csum)
                    {
                        update_dir_block_checksum(m_csum_seed, dir_ino_num, dir_ino.generation, db);
                    }
                    inserted = true;
                    return write_block(phys, db);
                }
            }
            off += rec_len;
        }
        return core::error::ok;
    };

    // HTree indexed directory insertion path
    if ((dir_ino.flags & inode_flags::dir_index) != 0U)
    {
        uint64_t blk0_phys = 0U;
        core::error err = map_block(dir_ino, 0U, blk0_phys);
        if (err != core::error::ok || blk0_phys == 0U)
        {
            return (err != core::error::ok) ? err : core::error::corrupt_metadata;
        }
        err = read_block(blk0_phys, m_arena.htree_block);
        if (err != core::error::ok)
        {
            return err;
        }
        const uint8_t* root = m_arena.htree_block.data();
        const uint32_t reserved_zero = core::read_le32_unchecked(root + k_dx_root_info_offset);
        const uint8_t hash_version = root[k_dx_root_info_offset + 4U];
        const uint8_t info_length = root[k_dx_root_info_offset + 5U];
        const uint8_t indirect_levels = root[k_dx_root_info_offset + 6U];
        const std::size_t entries_off =
            k_dx_root_info_offset + static_cast<std::size_t>(info_length);

        uint32_t new_hash = 0U;
        if (reserved_zero == 0U && info_length >= 8U && indirect_levels == 0U &&
            entries_off + k_dx_entry_size <= m_block_size &&
            dx_compute_hash(hash_version, name, new_hash))
        {
            const uint16_t limit = core::read_le16_unchecked(root + entries_off);
            const uint16_t count = core::read_le16_unchecked(root + entries_off + 2U);
            if (count == 0U || count > limit ||
                entries_off + static_cast<std::size_t>(limit) * k_dx_entry_size > m_block_size)
            {
                return core::error::corrupt_metadata;
            }

            // Binary search dx_root entries[1 .. count - 1]
            uint16_t slot = 0U;
            if (count > 1U)
            {
                uint16_t lo = 1U;
                uint16_t hi = static_cast<uint16_t>(count - 1U);
                while (lo <= hi)
                {
                    const uint16_t mid = static_cast<uint16_t>(lo + (hi - lo) / 2U);
                    const uint32_t mid_hash = core::read_le32_unchecked(
                        root + entries_off + static_cast<std::size_t>(mid) * k_dx_entry_size);
                    if (mid_hash <= new_hash)
                    {
                        slot = mid;
                        lo = static_cast<uint16_t>(mid + 1U);
                    }
                    else
                    {
                        if (mid == 0U)
                        {
                            break;
                        }
                        hi = static_cast<uint16_t>(mid - 1U);
                    }
                }
            }

            const uint32_t leaf_lb =
                core::read_le32_unchecked(root + entries_off +
                                          static_cast<std::size_t>(slot) * k_dx_entry_size + 4U) &
                0x00FFFFFFU;
            uint64_t leaf_phys = 0U;
            err = map_block(dir_ino, leaf_lb, leaf_phys);
            if (err != core::error::ok || leaf_phys == 0U)
            {
                return (err != core::error::ok) ? err : core::error::corrupt_metadata;
            }
            bool inserted = false;
            err = try_insert_in_block(leaf_phys, inserted);
            if (err != core::error::ok)
            {
                return err;
            }
            if (inserted)
            {
                return core::error::ok;
            }
            return dx_split_leaf(dir_ino_num, dir_ino, blk0_phys, leaf_phys, slot, count, limit,
                                 entries_off, hash_version, name, target_ino, stored_ft, new_hash);
        }

        // Unsupported HTree layout (e.g. indirect_levels > 0 or legacy/TEA hash): degrade cleanly
        dir_ino.flags &= ~inode_flags::dir_index;
        err = write_inode(dir_ino_num, dir_ino);
        if (err != core::error::ok)
        {
            return err;
        }
    }

    // Linear directory insertion path
    const uint32_t num_blocks = static_cast<uint32_t>(div_ceil_u64(dir_ino.size, m_block_size));
    for (uint32_t lb = 0U; lb < num_blocks; ++lb)
    {
        uint64_t phys = 0U;
        core::error err = map_block(dir_ino, lb, phys);
        if (err != core::error::ok)
        {
            return err;
        }
        if (phys == 0U)
        {
            continue;
        }
        bool inserted = false;
        err = try_insert_in_block(phys, inserted);
        if (err != core::error::ok)
        {
            return err;
        }
        if (inserted)
        {
            return core::error::ok;
        }
    }

    // Promote single-block linear directory to HTree on overflow when compat_flags::dir_index is
    // enabled
    if (m_sb.has_dir_index() && num_blocks == 1U && dir_ino.size == m_block_size)
    {
        const core::error perr = dx_promote_dir(dir_ino_num, dir_ino);
        if (perr != core::error::ok)
        {
            return perr;
        }
        return dir_add_entry(dir_ino_num, dir_ino, name, target_ino, file_type);
    }

    // Allocate a new linear directory block
    uint32_t new_phys = 0U;
    core::error err = get_or_alloc_block(dir_ino_num, dir_ino, num_blocks, new_phys);
    if (err != core::error::ok)
    {
        return err;
    }
    std::memset(m_arena.dir_block.data(), 0, m_block_size);
    const std::span<uint8_t> db(m_arena.dir_block.data(), m_block_size);
    const uint16_t first_rec_len =
        static_cast<uint16_t>(m_block_size - (has_csum ? k_dir_entry_tail_size : 0U));
    (void)core::store_le32(db, 0U, target_ino);
    (void)core::store_le16(db, 4U, first_rec_len);
    db[6U] = static_cast<uint8_t>(name.size());
    db[7U] = stored_ft;
    std::memcpy(db.data() + 8U, name.data(), name.size());
    if (has_csum)
    {
        update_dir_block_checksum(m_csum_seed, dir_ino_num, dir_ino.generation, db);
    }
    err = write_block(new_phys, db);
    if (err != core::error::ok)
    {
        return err;
    }

    dir_ino.size = static_cast<uint64_t>(num_blocks + 1U) * m_block_size;
    return write_inode(dir_ino_num, dir_ino);
}

core::error ext_volume::dir_remove_entry(uint32_t dir_ino_num, inode& dir_ino,
                                         std::string_view name, uint32_t* out_removed_ino) noexcept
{
    if (m_read_only)
    {
        return core::error::read_only;
    }

    auto remove_from_leaf = [&](uint32_t leaf_lb, bool& removed) noexcept -> core::error
    {
        removed = false;
        uint64_t phys = 0U;
        core::error err = map_block(dir_ino, leaf_lb, phys);
        if (err != core::error::ok)
        {
            return err;
        }
        if (phys == 0U)
        {
            return core::error::ok;
        }
        err = read_block(phys, m_arena.dir_block);
        if (err != core::error::ok)
        {
            return err;
        }
        const std::span<uint8_t> db(m_arena.dir_block.data(), m_block_size);
        std::size_t off = 0U;
        std::size_t prev_off = SIZE_MAX;
        while (off + 8U <= m_block_size)
        {
            const uint32_t entry_ino = core::read_le32_unchecked(db.data() + off);
            const uint16_t rec_len = core::read_le16_unchecked(db.data() + off + 4U);
            const uint8_t name_len = db[off + 6U];
            if (rec_len < 8U || (rec_len & 3U) != 0U || off + rec_len > m_block_size)
            {
                return core::error::corrupt_metadata;
            }
            if (entry_ino != 0U && name_len == name.size() && off + 8U + name_len <= m_block_size)
            {
                const std::string_view entry_name(
                    reinterpret_cast<const char*>(db.data() + off + 8U), name_len);
                if (entry_name == name)
                {
                    if (out_removed_ino != nullptr)
                    {
                        *out_removed_ino = entry_ino;
                    }
                    if (prev_off != SIZE_MAX)
                    {
                        const uint16_t prev_rec_len =
                            core::read_le16_unchecked(db.data() + prev_off + 4U);
                        (void)core::store_le16(db, prev_off + 4U,
                                               static_cast<uint16_t>(prev_rec_len + rec_len));
                    }
                    else
                    {
                        (void)core::store_le32(db, off, 0U);
                    }
                    if (m_sb.has_metadata_csum())
                    {
                        update_dir_block_checksum(m_csum_seed, dir_ino_num, dir_ino.generation, db);
                    }
                    removed = true;
                    return write_block(phys, db);
                }
            }
            prev_off = off;
            off += rec_len;
        }
        return core::error::ok;
    };

    // Preserve inode_flags::dir_index when removing entries from HTree directories
    if ((dir_ino.flags & inode_flags::dir_index) != 0U && dir_ino.size >= m_block_size)
    {
        uint64_t blk0_phys = 0U;
        core::error err = map_block(dir_ino, 0U, blk0_phys);
        if (err != core::error::ok)
        {
            return err;
        }
        if (blk0_phys != 0U)
        {
            err = read_block(blk0_phys, m_arena.htree_block);
            if (err != core::error::ok)
            {
                return err;
            }
            const uint8_t* root = m_arena.htree_block.data();
            const uint32_t reserved_zero = core::read_le32_unchecked(root + k_dx_root_info_offset);
            const uint8_t hash_version = root[k_dx_root_info_offset + 4U];
            const uint8_t info_length = root[k_dx_root_info_offset + 5U];
            const uint8_t indirect_levels = root[k_dx_root_info_offset + 6U];
            std::size_t entries_off = k_dx_root_info_offset + static_cast<std::size_t>(info_length);
            uint32_t target_hash = 0U;
            if (reserved_zero == 0U && info_length >= 8U && indirect_levels <= 2U &&
                entries_off + k_dx_entry_size <= m_block_size &&
                dx_compute_hash(hash_version, name, target_hash))
            {
                uint16_t slot = 0U;
                uint16_t count = 0U;
                for (uint8_t lvl = 0U; lvl <= indirect_levels; ++lvl)
                {
                    const uint8_t* node = m_arena.htree_block.data();
                    const uint16_t limit = core::read_le16_unchecked(node + entries_off);
                    count = core::read_le16_unchecked(node + entries_off + 2U);
                    if (count == 0U || count > limit ||
                        entries_off + static_cast<std::size_t>(limit) * k_dx_entry_size >
                            m_block_size)
                    {
                        return core::error::corrupt_metadata;
                    }
                    slot = 0U;
                    if (count > 1U)
                    {
                        uint16_t lo = 1U;
                        uint16_t hi = static_cast<uint16_t>(count - 1U);
                        while (lo <= hi)
                        {
                            const uint16_t mid = static_cast<uint16_t>(lo + (hi - lo) / 2U);
                            const uint32_t mid_hash = core::read_le32_unchecked(
                                node + entries_off +
                                static_cast<std::size_t>(mid) * k_dx_entry_size);
                            if (mid_hash <= target_hash)
                            {
                                slot = mid;
                                lo = static_cast<uint16_t>(mid + 1U);
                            }
                            else
                            {
                                if (mid == 0U)
                                {
                                    break;
                                }
                                hi = static_cast<uint16_t>(mid - 1U);
                            }
                        }
                    }
                    if (lvl < indirect_levels)
                    {
                        const uint32_t child_lb =
                            core::read_le32_unchecked(
                                node + entries_off +
                                static_cast<std::size_t>(slot) * k_dx_entry_size + 4U) &
                            0x00FFFFFFU;
                        uint64_t child_phys = 0U;
                        err = map_block(dir_ino, child_lb, child_phys);
                        if (err != core::error::ok || child_phys == 0U)
                        {
                            return (err != core::error::ok) ? err : core::error::corrupt_metadata;
                        }
                        err = read_block(child_phys, m_arena.htree_block);
                        if (err != core::error::ok)
                        {
                            return err;
                        }
                        entries_off = k_dx_node_entries_offset;
                    }
                }

                const uint8_t* leaf_idx_node = m_arena.htree_block.data();
                for (;;)
                {
                    const uint32_t leaf_lb =
                        core::read_le32_unchecked(leaf_idx_node + entries_off +
                                                  static_cast<std::size_t>(slot) * k_dx_entry_size +
                                                  4U) &
                        0x00FFFFFFU;
                    bool removed = false;
                    err = remove_from_leaf(leaf_lb, removed);
                    if (err != core::error::ok)
                    {
                        return err;
                    }
                    if (removed)
                    {
                        return core::error::ok;
                    }
                    if (static_cast<uint32_t>(slot) + 1U >= count)
                    {
                        break;
                    }
                    const uint32_t next_hash = core::read_le32_unchecked(
                        leaf_idx_node + entries_off +
                        static_cast<std::size_t>(static_cast<uint32_t>(slot) + 1U) *
                            k_dx_entry_size);
                    if ((next_hash & 1U) == 0U)
                    {
                        break;
                    }
                    ++slot;
                }
                return core::error::not_found;
            }
        }
    }

    const uint32_t num_blocks = static_cast<uint32_t>(div_ceil_u64(dir_ino.size, m_block_size));
    const uint32_t start_lb = ((dir_ino.flags & inode_flags::dir_index) != 0U) ? 1U : 0U;
    for (uint32_t lb = start_lb; lb < num_blocks; ++lb)
    {
        bool removed = false;
        const core::error err = remove_from_leaf(lb, removed);
        if (err != core::error::ok)
        {
            return err;
        }
        if (removed)
        {
            return core::error::ok;
        }
    }
    return core::error::not_found;
}

core::error ext_volume::dir_update_entry_inode(uint32_t dir_ino_num, const inode& dir_ino,
                                               std::string_view name, uint32_t new_ino,
                                               uint8_t new_ft) noexcept
{
    const uint32_t num_blocks = static_cast<uint32_t>(div_ceil_u64(dir_ino.size, m_block_size));
    for (uint32_t lb = 0U; lb < num_blocks; ++lb)
    {
        uint64_t phys = 0U;
        core::error err = map_block(dir_ino, lb, phys);
        if (err != core::error::ok)
        {
            return err;
        }
        if (phys == 0U)
        {
            continue;
        }
        err = read_block(phys, m_arena.dir_block);
        if (err != core::error::ok)
        {
            return err;
        }
        const std::span<uint8_t> db(m_arena.dir_block.data(), m_block_size);
        std::size_t off = 0U;
        while (off + 8U <= m_block_size)
        {
            const uint32_t entry_ino = core::read_le32_unchecked(db.data() + off);
            const uint16_t rec_len = core::read_le16_unchecked(db.data() + off + 4U);
            const uint8_t name_len = db[off + 6U];
            if (rec_len < 8U || (rec_len & 3U) != 0U || off + rec_len > m_block_size)
            {
                return core::error::corrupt_metadata;
            }
            if (entry_ino != 0U && name_len == name.size() && off + 8U + name_len <= m_block_size)
            {
                const std::string_view entry_name(
                    reinterpret_cast<const char*>(db.data() + off + 8U), name_len);
                if (entry_name == name)
                {
                    (void)core::store_le32(db, off, new_ino);
                    if (m_sb.has_filetype())
                    {
                        db[off + 7U] = new_ft;
                    }
                    if (m_sb.has_metadata_csum())
                    {
                        if (lb == 0U && (dir_ino.flags & inode_flags::dir_index) != 0U)
                        {
                            const uint8_t info_length = db[k_dx_root_info_offset + 5U];
                            const std::size_t entries_off =
                                k_dx_root_info_offset + static_cast<std::size_t>(info_length);
                            if (entries_off + k_dx_entry_size <= m_block_size)
                            {
                                const uint16_t limit =
                                    core::read_le16_unchecked(db.data() + entries_off);
                                const uint16_t count =
                                    core::read_le16_unchecked(db.data() + entries_off + 2U);
                                update_dx_block_checksum(m_csum_seed, dir_ino_num,
                                                         dir_ino.generation, db, entries_off, count,
                                                         limit);
                            }
                        }
                        else
                        {
                            update_dir_block_checksum(m_csum_seed, dir_ino_num, dir_ino.generation,
                                                      db);
                        }
                    }
                    return write_block(phys, db);
                }
            }
            off += rec_len;
        }
    }
    return core::error::not_found;
}

core::error ext_volume::is_dir_empty(const inode& dir_ino, bool& empty) noexcept
{
    empty = true;
    const uint32_t num_blocks = static_cast<uint32_t>(div_ceil_u64(dir_ino.size, m_block_size));
    for (uint32_t lb = 0U; lb < num_blocks; ++lb)
    {
        uint64_t phys = 0U;
        core::error err = map_block(dir_ino, lb, phys);
        if (err != core::error::ok)
        {
            return err;
        }
        if (phys == 0U)
        {
            continue;
        }
        err = read_block(phys, m_arena.dir_block);
        if (err != core::error::ok)
        {
            return err;
        }
        std::size_t off = 0U;
        while (off + 8U <= m_block_size)
        {
            const uint32_t entry_ino = core::read_le32_unchecked(m_arena.dir_block.data() + off);
            const uint16_t rec_len = core::read_le16_unchecked(m_arena.dir_block.data() + off + 4U);
            const uint8_t name_len = m_arena.dir_block[off + 6U];
            if (rec_len < 8U || (rec_len & 3U) != 0U || off + rec_len > m_block_size)
            {
                return core::error::corrupt_metadata;
            }
            if (entry_ino != 0U && off + 8U + name_len <= m_block_size)
            {
                const std::string_view entry_name(
                    reinterpret_cast<const char*>(m_arena.dir_block.data() + off + 8U), name_len);
                if (entry_name != "." && entry_name != "..")
                {
                    empty = false;
                    return core::error::ok;
                }
            }
            off += rec_len;
        }
    }
    return core::error::ok;
}

// ── Path resolution & symlinks ───────────────────────────────────────────────

core::error ext_volume::read_symlink_target(const inode& ino, std::span<char> out,
                                            std::size_t& out_len) noexcept
{
    if (!ino.is_symlink())
    {
        return core::error::invalid_argument;
    }
    const std::size_t target_len = static_cast<std::size_t>(ino.size);
    const std::size_t copy_len = (target_len < out.size()) ? target_len : out.size();

    if (ino.blocks_lo == 0U && target_len <= k_fast_symlink_max)
    {
        uint8_t inline_buf[k_fast_symlink_max]{};
        for (std::size_t i = 0U; i < k_n_blocks; ++i)
        {
            (void)core::store_le32(inline_buf, i * 4U, ino.block[i]);
        }
        if (copy_len > 0U)
        {
            std::memcpy(out.data(), inline_buf, copy_len);
        }
        out_len = copy_len;
        return core::error::ok;
    }

    std::size_t done = 0U;
    while (done < copy_len)
    {
        const uint32_t lb = static_cast<uint32_t>(done / m_block_size);
        const std::size_t in_blk = done % m_block_size;
        const std::size_t chunk = std::min<std::size_t>(copy_len - done, m_block_size - in_blk);
        uint64_t phys = 0U;
        core::error err = map_block(ino, lb, phys);
        if (err != core::error::ok)
        {
            return err;
        }
        if (phys == 0U)
        {
            std::memset(out.data() + done, 0, chunk);
        }
        else
        {
            err = read_block(phys, m_arena.data_block);
            if (err != core::error::ok)
            {
                return err;
            }
            std::memcpy(out.data() + done, m_arena.data_block.data() + in_blk, chunk);
        }
        done += chunk;
    }
    out_len = copy_len;
    return core::error::ok;
}

core::error ext_volume::resolve_path(std::string_view path, uint32_t& out_ino,
                                     bool follow_final_symlink, uint32_t symlink_depth) noexcept
{
    if (symlink_depth > k_max_symlink_depth)
    {
        return core::error::invalid_argument;
    }
    if (path.empty() || path[0] != '/')
    {
        return core::error::invalid_argument;
    }

    uint32_t cur_ino = k_root_inode;
    std::size_t pos = 0U;

    while (pos < path.size())
    {
        while (pos < path.size() && path[pos] == '/')
        {
            ++pos;
        }
        if (pos >= path.size())
        {
            break;
        }
        std::size_t end = pos;
        while (end < path.size() && path[end] != '/')
        {
            ++end;
        }
        const std::string_view comp = path.substr(pos, end - pos);
        if (comp.size() > fs::k_max_name_len)
        {
            return core::error::name_too_long;
        }

        // Check if there are further components after this one
        std::size_t next_pos = end;
        while (next_pos < path.size() && path[next_pos] == '/')
        {
            ++next_pos;
        }
        const bool is_final = (next_pos >= path.size());

        inode cur_node{};
        core::error err = read_inode(cur_ino, cur_node);
        if (err != core::error::ok)
        {
            return err;
        }
        if (!cur_node.is_dir())
        {
            return core::error::not_a_directory;
        }

        uint32_t child_ino = 0U;
        err = dir_lookup(cur_node, comp, child_ino);
        if (err != core::error::ok)
        {
            return err;
        }

        inode child_node{};
        err = read_inode(child_ino, child_node);
        if (err != core::error::ok)
        {
            return err;
        }

        if (child_node.is_symlink() && (!is_final || follow_final_symlink))
        {
            std::array<char, fs::k_max_path_len> link_buf{};
            std::size_t link_len = 0U;
            err = read_symlink_target(child_node, link_buf, link_len);
            if (err != core::error::ok)
            {
                return err;
            }
            const std::string_view target(link_buf.data(), link_len);
            if (target.empty())
            {
                return core::error::not_found;
            }
            if (target[0] == '/')
            {
                err = resolve_path(target, child_ino, true, symlink_depth + 1U);
                if (err != core::error::ok)
                {
                    return err;
                }
            }
            else
            {
                // Relative symlink resolved from cur_ino
                std::size_t lpos = 0U;
                uint32_t rel_ino = cur_ino;
                while (lpos < target.size())
                {
                    while (lpos < target.size() && target[lpos] == '/')
                    {
                        ++lpos;
                    }
                    if (lpos >= target.size())
                    {
                        break;
                    }
                    std::size_t lend = lpos;
                    while (lend < target.size() && target[lend] != '/')
                    {
                        ++lend;
                    }
                    const std::string_view lcomp = target.substr(lpos, lend - lpos);
                    inode rnode{};
                    err = read_inode(rel_ino, rnode);
                    if (err != core::error::ok)
                    {
                        return err;
                    }
                    err = dir_lookup(rnode, lcomp, rel_ino);
                    if (err != core::error::ok)
                    {
                        return err;
                    }
                    lpos = lend;
                }
                child_ino = rel_ino;
            }
        }

        cur_ino = child_ino;
        pos = end;
    }

    out_ino = cur_ino;
    return core::error::ok;
}

core::error ext_volume::resolve_parent(std::string_view path, uint32_t& out_parent_ino,
                                       std::string_view& out_leaf) noexcept
{
    if (path.empty() || path[0] != '/')
    {
        return core::error::invalid_argument;
    }
    while (path.size() > 1U && path.back() == '/')
    {
        path.remove_suffix(1U);
    }
    if (path == "/")
    {
        return core::error::invalid_argument;
    }
    const std::size_t slash = path.rfind('/');
    const std::string_view parent_path =
        (slash == 0U) ? std::string_view("/") : path.substr(0U, slash);
    const std::string_view leaf = path.substr(slash + 1U);
    if (leaf.empty() || leaf == "." || leaf == "..")
    {
        return core::error::invalid_argument;
    }
    if (leaf.size() > fs::k_max_name_len)
    {
        return core::error::name_too_long;
    }

    const core::error err = resolve_path(parent_path, out_parent_ino, true);
    if (err != core::error::ok)
    {
        return err;
    }
    inode parent_ino{};
    const core::error rerr = read_inode(out_parent_ino, parent_ino);
    if (rerr != core::error::ok)
    {
        return rerr;
    }
    if (!parent_ino.is_dir())
    {
        return core::error::not_a_directory;
    }
    out_leaf = leaf;
    return core::error::ok;
}

bool ext_volume::is_inode_open(uint32_t ino_num) const noexcept
{
    for (const auto& fh : m_files)
    {
        if (fh.in_use && fh.inode_num == ino_num)
        {
            return true;
        }
    }
    return false;
}

core::error ext_volume::destroy_inode_if_unlinked(uint32_t ino_num, inode& ino) noexcept
{
    if (ino.links_count != 0U || is_inode_open(ino_num))
    {
        return core::error::ok;
    }
    const bool is_dir = ino.is_dir();
    if (!(ino.is_symlink() && ino.blocks_lo == 0U && ino.size <= k_fast_symlink_max))
    {
        const core::error err = free_inode_blocks_from(ino_num, ino, 0U);
        if (err != core::error::ok)
        {
            return err;
        }
    }
    ino.mode = 0U;
    ino.size = 0U;
    ino.dtime = 1700000000U;
    ino.blocks_lo = 0U;
    ino.flags = 0U;
    ino.block = {};
    const core::error werr = write_inode(ino_num, ino);
    if (werr != core::error::ok)
    {
        return werr;
    }
    return free_inode(ino_num, is_dir);
}

core::error ext_volume::truncate_inode(uint32_t ino_num, inode& ino, uint64_t new_size) noexcept
{
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (!ino.is_reg())
    {
        return core::error::is_a_directory;
    }
    if (new_size < ino.size)
    {
        const uint32_t keep_blocks = static_cast<uint32_t>(div_ceil_u64(new_size, m_block_size));
        core::error err = free_inode_blocks_from(ino_num, ino, keep_blocks);
        if (err != core::error::ok)
        {
            return err;
        }
        // Zero trailing bytes in the last partial block if it is allocated
        const std::size_t tail = static_cast<std::size_t>(new_size % m_block_size);
        if (tail != 0U)
        {
            uint64_t phys = 0U;
            err = map_block(ino, keep_blocks - 1U, phys);
            if (err != core::error::ok)
            {
                return err;
            }
            if (phys != 0U)
            {
                err = read_block(phys, m_arena.data_block);
                if (err != core::error::ok)
                {
                    return err;
                }
                std::memset(m_arena.data_block.data() + tail, 0, m_block_size - tail);
                err = write_block(
                    phys, std::span<const uint8_t>(m_arena.data_block.data(), m_block_size));
                if (err != core::error::ok)
                {
                    return err;
                }
            }
        }
    }
    ino.size = new_size;
    return write_inode(ino_num, ino);
}

// ── Public filesystem_backend API ────────────────────────────────────────────

core::result<fs::space_info> ext_volume::statvfs() noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    const uint64_t bsz = m_block_size;
    const uint64_t avail_blocks = (m_sb.free_blocks_count > m_sb.r_blocks_count)
                                      ? (m_sb.free_blocks_count - m_sb.r_blocks_count)
                                      : 0U;
    return fs::space_info{
        .capacity_bytes = m_sb.blocks_count * bsz,
        .free_bytes = m_sb.free_blocks_count * bsz,
        .available_bytes = avail_blocks * bsz,
        .block_size = m_block_size,
    };
}

core::result<fs::file_status> ext_volume::stat(std::string_view path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    uint32_t ino_num = 0U;
    core::error err = resolve_path(path, ino_num, false);
    if (err != core::error::ok)
    {
        return err;
    }
    inode ino{};
    err = read_inode(ino_num, ino);
    if (err != core::error::ok)
    {
        return err;
    }
    return fs::file_status{
        .type = mode_to_file_type(ino.mode),
        .size = ino.size,
        .mtime_unix_s = ino.mtime,
        .permissions = static_cast<uint32_t>(ino.mode & inode_mode::perm_mask),
        .file_id = static_cast<uint64_t>(ino_num),
        .link_count = ino.links_count,
    };
}

core::result<fs::backend_handle> ext_volume::open(std::string_view path,
                                                  fs::open_flags flags) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    const bool want_write = fs::has_flag(flags, fs::open_flags::write) ||
                            fs::has_flag(flags, fs::open_flags::create) ||
                            fs::has_flag(flags, fs::open_flags::truncate) ||
                            fs::has_flag(flags, fs::open_flags::append);
    if (want_write && m_read_only)
    {
        return core::error::read_only;
    }

    uint32_t slot = UINT32_MAX;
    for (uint32_t i = 0U; i < m_files.size(); ++i)
    {
        if (!m_files[i].in_use)
        {
            slot = i;
            break;
        }
    }
    if (slot == UINT32_MAX)
    {
        return core::error::handle_exhausted;
    }

    uint32_t ino_num = 0U;
    core::error err = resolve_path(path, ino_num, true);
    if (err == core::error::ok)
    {
        if (fs::has_flag(flags, fs::open_flags::create) &&
            fs::has_flag(flags, fs::open_flags::exclusive))
        {
            return core::error::already_exists;
        }
        inode ino{};
        err = read_inode(ino_num, ino);
        if (err != core::error::ok)
        {
            return err;
        }
        if (ino.is_dir())
        {
            return core::error::is_a_directory;
        }
        if (fs::has_flag(flags, fs::open_flags::truncate))
        {
            jbd2_tx_guard tx(*this);
            err = tx.begin();
            if (err != core::error::ok)
            {
                return err;
            }
            err = truncate_inode(ino_num, ino, 0U);
            if (err != core::error::ok)
            {
                return err;
            }
            err = tx.commit();
            if (err != core::error::ok)
            {
                return err;
            }
        }
        m_files[slot] = file_handle{
            .in_use = true,
            .inode_num = ino_num,
            .flags = flags,
            .position = fs::has_flag(flags, fs::open_flags::append) ? ino.size : 0U,
        };
        return fs::backend_handle{slot};
    }

    if (err != core::error::not_found || !fs::has_flag(flags, fs::open_flags::create))
    {
        return err;
    }

    // Create new regular file
    uint32_t parent_ino_num = 0U;
    std::string_view leaf{};
    err = resolve_parent(path, parent_ino_num, leaf);
    if (err != core::error::ok)
    {
        return err;
    }
    inode parent_ino{};
    err = read_inode(parent_ino_num, parent_ino);
    if (err != core::error::ok)
    {
        return err;
    }

    jbd2_tx_guard tx(*this);
    err = tx.begin();
    if (err != core::error::ok)
    {
        return err;
    }

    const uint32_t pref_group = (parent_ino_num - 1U) / m_sb.inodes_per_group;
    err = alloc_inode(pref_group, false, ino_num);
    if (err != core::error::ok)
    {
        return err;
    }
    inode new_ino{};
    init_new_inode(new_ino, static_cast<uint16_t>(inode_mode::ifreg | 0644U), m_sb.has_extents());
    new_ino.links_count = 1U;
    err = write_inode(ino_num, new_ino, true);
    if (err != core::error::ok)
    {
        if (!tx.active)
        {
            (void)free_inode(ino_num, false);
        }
        return err;
    }
    err = dir_add_entry(parent_ino_num, parent_ino, leaf, ino_num, dir_ft::reg_file);
    if (err != core::error::ok)
    {
        if (!tx.active)
        {
            (void)free_inode(ino_num, false);
        }
        return err;
    }
    err = tx.commit();
    if (err != core::error::ok)
    {
        return err;
    }

    m_files[slot] = file_handle{
        .in_use = true,
        .inode_num = ino_num,
        .flags = flags,
        .position = 0U,
    };
    return fs::backend_handle{slot};
}

core::error ext_volume::close(fs::backend_handle h) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (!h.valid() || h.id >= m_files.size() || !m_files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    const uint32_t ino_num = m_files[h.id].inode_num;
    m_files[h.id] = file_handle{};

    if (!m_read_only && !is_inode_open(ino_num))
    {
        inode ino{};
        core::error err = read_inode(ino_num, ino);
        if (err == core::error::ok && ino.links_count == 0U)
        {
            jbd2_tx_guard tx(*this);
            err = tx.begin();
            if (err != core::error::ok)
            {
                return err;
            }
            err = destroy_inode_if_unlinked(ino_num, ino);
            if (err != core::error::ok)
            {
                return err;
            }
            return tx.commit();
        }
    }
    return core::error::ok;
}

core::result<std::size_t> ext_volume::read(fs::backend_handle h, std::span<uint8_t> out) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (!h.valid() || h.id >= m_files.size() || !m_files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    file_handle& fh = m_files[h.id];
    if (out.empty())
    {
        return std::size_t{0U};
    }

    inode ino{};
    core::error err = read_inode(fh.inode_num, ino);
    if (err != core::error::ok)
    {
        return err;
    }
    if (fh.position >= ino.size)
    {
        return std::size_t{0U};
    }

    const uint64_t avail = ino.size - fh.position;
    const std::size_t to_read =
        (static_cast<uint64_t>(out.size()) < avail) ? out.size() : static_cast<std::size_t>(avail);

    std::size_t done = 0U;
    while (done < to_read)
    {
        const uint64_t pos = fh.position + done;
        const uint32_t lb = static_cast<uint32_t>(pos / m_block_size);
        const std::size_t in_blk = static_cast<std::size_t>(pos % m_block_size);
        const std::size_t chunk = std::min<std::size_t>(to_read - done, m_block_size - in_blk);

        uint64_t phys = 0U;
        err = map_block(ino, lb, phys);
        if (err != core::error::ok)
        {
            return err;
        }
        if (phys == 0U)
        {
            // Sparse hole reads as zeros
            std::memset(out.data() + done, 0, chunk);
        }
        else
        {
            err = read_block(phys, m_arena.data_block);
            if (err != core::error::ok)
            {
                return err;
            }
            std::memcpy(out.data() + done, m_arena.data_block.data() + in_blk, chunk);
        }
        done += chunk;
    }
    fh.position += done;
    return done;
}

core::result<std::size_t> ext_volume::write(fs::backend_handle h,
                                            std::span<const uint8_t> data) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (!h.valid() || h.id >= m_files.size() || !m_files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    file_handle& fh = m_files[h.id];
    if (!fs::has_flag(fh.flags, fs::open_flags::write) &&
        !fs::has_flag(fh.flags, fs::open_flags::append))
    {
        return core::error::permission_denied;
    }
    if (data.empty())
    {
        return std::size_t{0U};
    }

    inode ino{};
    core::error err = read_inode(fh.inode_num, ino);
    if (err != core::error::ok)
    {
        return err;
    }
    if (fs::has_flag(fh.flags, fs::open_flags::append))
    {
        fh.position = ino.size;
    }

    jbd2_tx_guard tx(*this);
    err = tx.begin();
    if (err != core::error::ok)
    {
        return err;
    }

    std::size_t done = 0U;
    while (done < data.size())
    {
        // Flush batch before staging buffer approaches capacity or journal ring wraps
        if (tx.active && jbd2_needs_flush())
        {
            if (fh.position + done > ino.size)
            {
                ino.size = fh.position + done;
                err = write_inode(fh.inode_num, ino);
                if (err != core::error::ok)
                {
                    return err;
                }
            }
            err = tx.commit(true);
            if (err != core::error::ok)
            {
                return err;
            }
            err = tx.begin();
            if (err != core::error::ok)
            {
                return err;
            }
        }

        const uint64_t pos = fh.position + done;
        const uint32_t lb = static_cast<uint32_t>(pos / m_block_size);
        const std::size_t in_blk = static_cast<std::size_t>(pos % m_block_size);
        const std::size_t chunk = std::min<std::size_t>(data.size() - done, m_block_size - in_blk);

        uint32_t phys = 0U;
        err = get_or_alloc_block(fh.inode_num, ino, lb, phys);
        if (err != core::error::ok)
        {
            if (done > 0U)
            {
                fh.position += done;
                if (fh.position > ino.size)
                {
                    ino.size = fh.position;
                    (void)write_inode(fh.inode_num, ino);
                }
                (void)tx.commit();
                return done;
            }
            return err;
        }

        // data=ordered: write file payload directly to home block before metadata commit
        if (in_blk == 0U && chunk == m_block_size)
        {
            err = write_block_raw(phys, data.subspan(done, m_block_size));
        }
        else
        {
            err = read_block_raw(phys, m_arena.data_block);
            if (err == core::error::ok)
            {
                std::memcpy(m_arena.data_block.data() + in_blk, data.data() + done, chunk);
                err = write_block_raw(
                    phys, std::span<const uint8_t>(m_arena.data_block.data(), m_block_size));
            }
        }
        if (err != core::error::ok)
        {
            return err;
        }
        done += chunk;
    }

    fh.position += done;
    if (fh.position > ino.size)
    {
        ino.size = fh.position;
        err = write_inode(fh.inode_num, ino);
        if (err != core::error::ok)
        {
            return err;
        }
    }
    err = tx.commit();
    if (err != core::error::ok)
    {
        return err;
    }
    return done;
}

core::result<uint64_t> ext_volume::seek(fs::backend_handle h, int64_t offset,
                                        fs::seek_origin origin) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (!h.valid() || h.id >= m_files.size() || !m_files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    file_handle& fh = m_files[h.id];

    int64_t base = 0;
    if (origin == fs::seek_origin::set)
    {
        base = 0;
    }
    else if (origin == fs::seek_origin::cur)
    {
        base = static_cast<int64_t>(fh.position);
    }
    else if (origin == fs::seek_origin::end)
    {
        inode ino{};
        const core::error err = read_inode(fh.inode_num, ino);
        if (err != core::error::ok)
        {
            return err;
        }
        base = static_cast<int64_t>(ino.size);
    }
    else
    {
        return core::error::invalid_argument;
    }

    if ((offset < 0 && base < -offset) || (offset > 0 && base > INT64_MAX - offset))
    {
        return core::error::out_of_range;
    }
    fh.position = static_cast<uint64_t>(base + offset);
    return fh.position;
}

core::result<uint64_t> ext_volume::tell(fs::backend_handle h) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (!h.valid() || h.id >= m_files.size() || !m_files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    return m_files[h.id].position;
}

core::error ext_volume::truncate(fs::backend_handle h, uint64_t new_size) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (!h.valid() || h.id >= m_files.size() || !m_files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    file_handle& fh = m_files[h.id];
    if (!fs::has_flag(fh.flags, fs::open_flags::write))
    {
        return core::error::permission_denied;
    }
    inode ino{};
    core::error err = read_inode(fh.inode_num, ino);
    if (err != core::error::ok)
    {
        return err;
    }
    jbd2_tx_guard tx(*this);
    err = tx.begin();
    if (err != core::error::ok)
    {
        return err;
    }
    err = truncate_inode(fh.inode_num, ino, new_size);
    if (err != core::error::ok)
    {
        return err;
    }
    return tx.commit(true);
}

core::error ext_volume::sync_file(fs::backend_handle h) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (!h.valid() || h.id >= m_files.size() || !m_files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    if (m_tx_active)
    {
        const core::error err = jbd2_commit_and_checkpoint();
        if (err != core::error::ok)
        {
            return err;
        }
    }
    return m_dev.sync();
}

core::error ext_volume::sync_volume() noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_tx_active)
    {
        const core::error err = jbd2_commit_and_checkpoint();
        if (err != core::error::ok)
        {
            return err;
        }
    }
    else if (!m_read_only && !jbd2_journaling_active())
    {
        const core::error err = flush_superblock();
        if (err != core::error::ok)
        {
            return err;
        }
    }
    return m_dev.sync();
}

core::error ext_volume::mkdir(std::string_view path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }

    uint32_t parent_ino_num = 0U;
    std::string_view leaf{};
    core::error err = resolve_parent(path, parent_ino_num, leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    inode parent_ino{};
    err = read_inode(parent_ino_num, parent_ino);
    if (err != core::error::ok)
    {
        return err;
    }

    uint32_t existing = 0U;
    if (dir_lookup(parent_ino, leaf, existing) == core::error::ok)
    {
        return core::error::already_exists;
    }

    jbd2_tx_guard tx(*this);
    err = tx.begin();
    if (err != core::error::ok)
    {
        return err;
    }

    const uint32_t pref_group = (parent_ino_num - 1U) / m_sb.inodes_per_group;
    uint32_t new_ino_num = 0U;
    err = alloc_inode(pref_group, true, new_ino_num);
    if (err != core::error::ok)
    {
        return err;
    }

    uint32_t dir_blk = 0U;
    err = alloc_block(pref_group, dir_blk);
    if (err != core::error::ok)
    {
        if (!tx.active)
        {
            (void)free_inode(new_ino_num, true);
        }
        return err;
    }

    // Initialize "." and ".." in new directory block
    std::memset(m_arena.dir_block.data(), 0, m_block_size);
    const std::span<uint8_t> db(m_arena.dir_block.data(), m_block_size);
    const uint8_t ft_dir = m_sb.has_filetype() ? dir_ft::dir : dir_ft::unknown;
    const uint16_t dotdot_rec_len = static_cast<uint16_t>(
        m_block_size - 12U - (m_sb.has_metadata_csum() ? k_dir_entry_tail_size : 0U));
    (void)core::store_le32(db, 0U, new_ino_num);
    (void)core::store_le16(db, 4U, 12U);
    db[6U] = 1U;
    db[7U] = ft_dir;
    db[8U] = '.';
    (void)core::store_le32(db, 12U, parent_ino_num);
    (void)core::store_le16(db, 16U, dotdot_rec_len);
    db[18U] = 2U;
    db[19U] = ft_dir;
    db[20U] = '.';
    db[21U] = '.';
    if (m_sb.has_metadata_csum())
    {
        update_dir_block_checksum(m_csum_seed, new_ino_num, 0U, db);
    }
    err = write_block(dir_blk, db);
    if (err != core::error::ok)
    {
        if (!tx.active)
        {
            (void)free_block(dir_blk);
            (void)free_inode(new_ino_num, true);
        }
        return err;
    }

    inode new_dir{};
    init_new_inode(new_dir, static_cast<uint16_t>(inode_mode::ifdir | 0755U), m_sb.has_extents());
    new_dir.size = m_block_size;
    new_dir.links_count = 2U;
    new_dir.blocks_lo = m_block_size / 512U;
    if (m_sb.has_extents())
    {
        uint8_t root_ext[60]{};
        const extent_header eh{
            .magic = k_extent_magic,
            .entries = 1U,
            .max_entries = 4U,
            .depth = 0U,
            .generation = 0U,
        };
        const extent_leaf dir_leaf{
            .block = 0U,
            .len = 1U,
            .start = dir_blk,
        };
        serialize_extent_header(eh, std::span<uint8_t>(root_ext, 12U));
        serialize_extent_leaf(dir_leaf, std::span<uint8_t>(root_ext + 12U, 12U));
        for (std::size_t i = 0U; i < k_n_blocks; ++i)
        {
            new_dir.block[i] = core::read_le32_unchecked(root_ext + i * 4U);
        }
    }
    else
    {
        new_dir.block[0U] = dir_blk;
    }
    err = write_inode(new_ino_num, new_dir, true);
    if (err != core::error::ok)
    {
        if (!tx.active)
        {
            (void)free_block(dir_blk);
            (void)free_inode(new_ino_num, true);
        }
        return err;
    }

    err = dir_add_entry(parent_ino_num, parent_ino, leaf, new_ino_num, dir_ft::dir);
    if (err != core::error::ok)
    {
        if (!tx.active)
        {
            (void)free_block(dir_blk);
            (void)free_inode(new_ino_num, true);
        }
        return err;
    }

    ++parent_ino.links_count;
    err = write_inode(parent_ino_num, parent_ino);
    if (err != core::error::ok)
    {
        return err;
    }
    return tx.commit();
}

core::error ext_volume::rmdir(std::string_view path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }

    uint32_t parent_ino_num = 0U;
    std::string_view leaf{};
    core::error err = resolve_parent(path, parent_ino_num, leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    inode parent_ino{};
    err = read_inode(parent_ino_num, parent_ino);
    if (err != core::error::ok)
    {
        return err;
    }

    uint32_t target_ino_num = 0U;
    err = dir_lookup(parent_ino, leaf, target_ino_num);
    if (err != core::error::ok)
    {
        return err;
    }
    if (target_ino_num == k_root_inode)
    {
        return core::error::busy;
    }

    inode target_ino{};
    err = read_inode(target_ino_num, target_ino);
    if (err != core::error::ok)
    {
        return err;
    }
    if (!target_ino.is_dir())
    {
        return core::error::not_a_directory;
    }

    bool empty = false;
    err = is_dir_empty(target_ino, empty);
    if (err != core::error::ok)
    {
        return err;
    }
    if (!empty)
    {
        return core::error::directory_not_empty;
    }

    jbd2_tx_guard tx(*this);
    err = tx.begin();
    if (err != core::error::ok)
    {
        return err;
    }

    err = dir_remove_entry(parent_ino_num, parent_ino, leaf);
    if (err != core::error::ok)
    {
        return err;
    }
    if (parent_ino.links_count > 0U)
    {
        --parent_ino.links_count;
    }
    err = write_inode(parent_ino_num, parent_ino);
    if (err != core::error::ok)
    {
        return err;
    }

    target_ino.links_count = 0U;
    err = destroy_inode_if_unlinked(target_ino_num, target_ino);
    if (err != core::error::ok)
    {
        return err;
    }
    return tx.commit();
}

core::error ext_volume::unlink(std::string_view path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }

    uint32_t parent_ino_num = 0U;
    std::string_view leaf{};
    core::error err = resolve_parent(path, parent_ino_num, leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    inode parent_ino{};
    err = read_inode(parent_ino_num, parent_ino);
    if (err != core::error::ok)
    {
        return err;
    }

    uint32_t target_ino_num = 0U;
    err = dir_lookup(parent_ino, leaf, target_ino_num);
    if (err != core::error::ok)
    {
        return err;
    }

    inode target_ino{};
    err = read_inode(target_ino_num, target_ino);
    if (err != core::error::ok)
    {
        return err;
    }
    if (target_ino.is_dir())
    {
        return core::error::is_a_directory;
    }

    jbd2_tx_guard tx(*this);
    err = tx.begin();
    if (err != core::error::ok)
    {
        return err;
    }

    err = dir_remove_entry(parent_ino_num, parent_ino, leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    if (target_ino.links_count > 0U)
    {
        --target_ino.links_count;
    }
    err = write_inode(target_ino_num, target_ino);
    if (err != core::error::ok)
    {
        return err;
    }
    err = destroy_inode_if_unlinked(target_ino_num, target_ino);
    if (err != core::error::ok)
    {
        return err;
    }
    return tx.commit();
}

core::error ext_volume::rename(std::string_view old_path, std::string_view new_path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }

    uint32_t old_parent_num = 0U;
    std::string_view old_leaf{};
    core::error err = resolve_parent(old_path, old_parent_num, old_leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    uint32_t new_parent_num = 0U;
    std::string_view new_leaf{};
    err = resolve_parent(new_path, new_parent_num, new_leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    inode old_parent{};
    err = read_inode(old_parent_num, old_parent);
    if (err != core::error::ok)
    {
        return err;
    }

    uint32_t src_ino_num = 0U;
    err = dir_lookup(old_parent, old_leaf, src_ino_num);
    if (err != core::error::ok)
    {
        return err;
    }

    inode src_ino{};
    err = read_inode(src_ino_num, src_ino);
    if (err != core::error::ok)
    {
        return err;
    }

    if (old_parent_num == new_parent_num && old_leaf == new_leaf)
    {
        return core::error::ok;
    }

    // Prevent moving a directory into its own descendant
    if (src_ino.is_dir() && old_parent_num != new_parent_num)
    {
        uint32_t walk = new_parent_num;
        for (uint32_t depth = 0U; depth < 64U; ++depth)
        {
            if (walk == src_ino_num)
            {
                return core::error::invalid_argument;
            }
            if (walk == k_root_inode)
            {
                break;
            }
            inode wnode{};
            err = read_inode(walk, wnode);
            if (err != core::error::ok)
            {
                return err;
            }
            uint32_t up = 0U;
            err = dir_lookup(wnode, "..", up);
            if (err != core::error::ok)
            {
                return err;
            }
            if (up == walk)
            {
                break;
            }
            walk = up;
        }
    }

    inode new_parent{};
    err = read_inode(new_parent_num, new_parent);
    if (err != core::error::ok)
    {
        return err;
    }

    uint32_t dst_ino_num = 0U;
    const core::error dst_lookup = dir_lookup(new_parent, new_leaf, dst_ino_num);
    jbd2_tx_guard tx(*this);
    if (dst_lookup == core::error::ok)
    {
        if (dst_ino_num == src_ino_num)
        {
            return core::error::ok;
        }
        inode dst_ino{};
        err = read_inode(dst_ino_num, dst_ino);
        if (err != core::error::ok)
        {
            return err;
        }
        if (src_ino.is_dir() && !dst_ino.is_dir())
        {
            return core::error::not_a_directory;
        }
        if (!src_ino.is_dir() && dst_ino.is_dir())
        {
            return core::error::is_a_directory;
        }
        if (dst_ino.is_dir())
        {
            bool empty = false;
            err = is_dir_empty(dst_ino, empty);
            if (err != core::error::ok)
            {
                return err;
            }
            if (!empty)
            {
                return core::error::directory_not_empty;
            }
        }

        err = tx.begin();
        if (err != core::error::ok)
        {
            return err;
        }

        // Replace existing entry in-place to avoid allocating extra space
        err = dir_update_entry_inode(new_parent_num, new_parent, new_leaf, src_ino_num,
                                     mode_to_dir_ft(src_ino.mode));
        if (err != core::error::ok)
        {
            return err;
        }
        if (dst_ino.is_dir())
        {
            if (new_parent.links_count > 0U)
            {
                --new_parent.links_count;
            }
            dst_ino.links_count = 0U;
        }
        else
        {
            if (dst_ino.links_count > 0U)
            {
                --dst_ino.links_count;
            }
        }
        err = write_inode(dst_ino_num, dst_ino);
        if (err != core::error::ok)
        {
            return err;
        }
        err = destroy_inode_if_unlinked(dst_ino_num, dst_ino);
        if (err != core::error::ok)
        {
            return err;
        }
    }
    else if (dst_lookup == core::error::not_found)
    {
        err = tx.begin();
        if (err != core::error::ok)
        {
            return err;
        }
        err = dir_add_entry(new_parent_num, new_parent, new_leaf, src_ino_num,
                            mode_to_dir_ft(src_ino.mode));
        if (err != core::error::ok)
        {
            return err;
        }
    }
    else
    {
        return dst_lookup;
    }

    // Re-read old_parent in case old_parent_num == new_parent_num
    err = read_inode(old_parent_num, old_parent);
    if (err != core::error::ok)
    {
        return err;
    }
    err = dir_remove_entry(old_parent_num, old_parent, old_leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    if (src_ino.is_dir() && old_parent_num != new_parent_num)
    {
        err = dir_update_entry_inode(src_ino_num, src_ino, "..", new_parent_num, dir_ft::dir);
        if (err != core::error::ok)
        {
            return err;
        }
        err = read_inode(old_parent_num, old_parent);
        if (err != core::error::ok)
        {
            return err;
        }
        if (old_parent.links_count > 0U)
        {
            --old_parent.links_count;
        }
        err = write_inode(old_parent_num, old_parent);
        if (err != core::error::ok)
        {
            return err;
        }
        err = read_inode(new_parent_num, new_parent);
        if (err != core::error::ok)
        {
            return err;
        }
        ++new_parent.links_count;
        err = write_inode(new_parent_num, new_parent);
        if (err != core::error::ok)
        {
            return err;
        }
    }
    else if (dst_lookup == core::error::ok && src_ino.is_dir() && old_parent_num == new_parent_num)
    {
        // Replaced an empty subdir in the same parent -> parent lost one subdir link
        err = read_inode(new_parent_num, new_parent);
        if (err != core::error::ok)
        {
            return err;
        }
        if (new_parent.links_count > 0U)
        {
            --new_parent.links_count;
        }
        err = write_inode(new_parent_num, new_parent);
        if (err != core::error::ok)
        {
            return err;
        }
    }

    return tx.commit();
}

core::result<fs::backend_handle> ext_volume::opendir(std::string_view path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    uint32_t slot = UINT32_MAX;
    for (uint32_t i = 0U; i < m_dirs.size(); ++i)
    {
        if (!m_dirs[i].in_use)
        {
            slot = i;
            break;
        }
    }
    if (slot == UINT32_MAX)
    {
        return core::error::handle_exhausted;
    }

    uint32_t ino_num = 0U;
    core::error err = resolve_path(path, ino_num, true);
    if (err != core::error::ok)
    {
        return err;
    }
    inode ino{};
    err = read_inode(ino_num, ino);
    if (err != core::error::ok)
    {
        return err;
    }
    if (!ino.is_dir())
    {
        return core::error::not_a_directory;
    }

    m_dirs[slot] = dir_handle{
        .in_use = true,
        .inode_num = ino_num,
        .byte_offset = 0U,
    };
    return fs::backend_handle{slot};
}

core::result<bool> ext_volume::readdir(fs::backend_handle dir_h, fs::dir_entry& out) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (!dir_h.valid() || dir_h.id >= m_dirs.size() || !m_dirs[dir_h.id].in_use)
    {
        return core::error::invalid_argument;
    }

    dir_handle& dh = m_dirs[dir_h.id];
    inode dir_ino{};
    core::error err = read_inode(dh.inode_num, dir_ino);
    if (err != core::error::ok)
    {
        return err;
    }

    while (dh.byte_offset < dir_ino.size)
    {
        const uint32_t lb = static_cast<uint32_t>(dh.byte_offset / m_block_size);
        const std::size_t in_blk = static_cast<std::size_t>(dh.byte_offset % m_block_size);

        uint64_t phys = 0U;
        err = map_block(dir_ino, lb, phys);
        if (err != core::error::ok)
        {
            return err;
        }
        if (phys == 0U)
        {
            dh.byte_offset = static_cast<uint64_t>(lb + 1U) * m_block_size;
            continue;
        }
        err = read_block(phys, m_arena.dir_block);
        if (err != core::error::ok)
        {
            return err;
        }

        if (in_blk + 8U > m_block_size)
        {
            dh.byte_offset = static_cast<uint64_t>(lb + 1U) * m_block_size;
            continue;
        }

        const uint32_t entry_ino = core::read_le32_unchecked(m_arena.dir_block.data() + in_blk);
        const uint16_t rec_len = core::read_le16_unchecked(m_arena.dir_block.data() + in_blk + 4U);
        const uint8_t name_len = m_arena.dir_block[in_blk + 6U];
        const uint8_t ft = m_arena.dir_block[in_blk + 7U];
        if (rec_len < 8U || (rec_len & 3U) != 0U || in_blk + rec_len > m_block_size)
        {
            return core::error::corrupt_metadata;
        }

        dh.byte_offset += rec_len;
        if (entry_ino == 0U || name_len == 0U || in_blk + 8U + name_len > m_block_size)
        {
            continue;
        }

        const std::string_view name(
            reinterpret_cast<const char*>(m_arena.dir_block.data() + in_blk + 8U), name_len);
        if (name == "." || name == "..")
        {
            continue;
        }

        out = fs::dir_entry{};
        err = out.name.assign(name);
        if (err != core::error::ok)
        {
            return err;
        }

        inode child{};
        err = read_inode(entry_ino, child);
        if (err == core::error::ok)
        {
            out.type = mode_to_file_type(child.mode);
            out.size = child.size;
        }
        else
        {
            out.type = dir_ft_to_file_type(ft);
            out.size = 0U;
        }
        return true;
    }

    return false;
}

core::error ext_volume::closedir(fs::backend_handle dir_h) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (!dir_h.valid() || dir_h.id >= m_dirs.size() || !m_dirs[dir_h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    m_dirs[dir_h.id] = dir_handle{};
    return core::error::ok;
}

core::result<uint64_t> ext_volume::file_id(fs::backend_handle h) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (!h.valid() || h.id >= m_files.size() || !m_files[h.id].in_use)
    {
        return core::error::invalid_argument;
    }
    return static_cast<uint64_t>(m_files[h.id].inode_num);
}

core::error ext_volume::symlink(std::string_view target, std::string_view link_path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }
    if (target.empty())
    {
        return core::error::invalid_argument;
    }

    uint32_t parent_ino_num = 0U;
    std::string_view leaf{};
    core::error err = resolve_parent(link_path, parent_ino_num, leaf);
    if (err != core::error::ok)
    {
        return err;
    }

    inode parent_ino{};
    err = read_inode(parent_ino_num, parent_ino);
    if (err != core::error::ok)
    {
        return err;
    }

    uint32_t existing = 0U;
    if (dir_lookup(parent_ino, leaf, existing) == core::error::ok)
    {
        return core::error::already_exists;
    }

    jbd2_tx_guard tx(*this);
    err = tx.begin();
    if (err != core::error::ok)
    {
        return err;
    }

    const uint32_t pref_group = (parent_ino_num - 1U) / m_sb.inodes_per_group;
    uint32_t new_ino_num = 0U;
    err = alloc_inode(pref_group, false, new_ino_num);
    if (err != core::error::ok)
    {
        return err;
    }

    const bool is_fast = (target.size() <= k_fast_symlink_max);
    inode sym_ino{};
    init_new_inode(sym_ino, static_cast<uint16_t>(inode_mode::iflnk | 0777U),
                   !is_fast && m_sb.has_extents());
    sym_ino.size = target.size();
    sym_ino.links_count = 1U;

    if (is_fast)
    {
        // Fast symlink stored inline in i_block[0..14]
        uint8_t inline_buf[k_fast_symlink_max]{};
        std::memcpy(inline_buf, target.data(), target.size());
        for (std::size_t i = 0U; i < k_n_blocks; ++i)
        {
            sym_ino.block[i] = core::read_le32_unchecked(inline_buf + i * 4U);
        }
        sym_ino.blocks_lo = 0U;
        err = write_inode(new_ino_num, sym_ino, true);
        if (err != core::error::ok)
        {
            if (!tx.active)
            {
                (void)free_inode(new_ino_num, false);
            }
            return err;
        }
    }
    else
    {
        // Slow symlink stored in data blocks
        err = write_inode(new_ino_num, sym_ino, true);
        if (err != core::error::ok)
        {
            if (!tx.active)
            {
                (void)free_inode(new_ino_num, false);
            }
            return err;
        }
        std::size_t done = 0U;
        while (done < target.size())
        {
            const uint32_t lb = static_cast<uint32_t>(done / m_block_size);
            const std::size_t chunk = std::min<std::size_t>(target.size() - done, m_block_size);
            uint32_t phys = 0U;
            err = get_or_alloc_block(new_ino_num, sym_ino, lb, phys);
            if (err != core::error::ok)
            {
                if (!tx.active)
                {
                    (void)free_inode_blocks_from(new_ino_num, sym_ino, 0U);
                    (void)free_inode(new_ino_num, false);
                }
                return err;
            }
            std::memset(m_arena.data_block.data(), 0, m_block_size);
            std::memcpy(m_arena.data_block.data(), target.data() + done, chunk);
            err = write_block(phys,
                              std::span<const uint8_t>(m_arena.data_block.data(), m_block_size));
            if (err != core::error::ok)
            {
                if (!tx.active)
                {
                    (void)free_inode_blocks_from(new_ino_num, sym_ino, 0U);
                    (void)free_inode(new_ino_num, false);
                }
                return err;
            }
            done += chunk;
        }
        err = write_inode(new_ino_num, sym_ino);
        if (err != core::error::ok)
        {
            return err;
        }
    }

    err = dir_add_entry(parent_ino_num, parent_ino, leaf, new_ino_num, dir_ft::symlink);
    if (err != core::error::ok)
    {
        if (!tx.active)
        {
            if (sym_ino.blocks_lo > 0U)
            {
                (void)free_inode_blocks_from(new_ino_num, sym_ino, 0U);
            }
            (void)free_inode(new_ino_num, false);
        }
        return err;
    }
    return tx.commit();
}

core::result<std::size_t> ext_volume::readlink(std::string_view path, std::span<char> out) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    uint32_t ino_num = 0U;
    core::error err = resolve_path(path, ino_num, false);
    if (err != core::error::ok)
    {
        return err;
    }
    inode ino{};
    err = read_inode(ino_num, ino);
    if (err != core::error::ok)
    {
        return err;
    }
    std::size_t len = 0U;
    err = read_symlink_target(ino, out, len);
    if (err != core::error::ok)
    {
        return err;
    }
    return len;
}

core::error ext_volume::link(std::string_view existing_path, std::string_view new_path) noexcept
{
    if (!m_mounted)
    {
        return core::error::not_mounted;
    }
    if (m_read_only)
    {
        return core::error::read_only;
    }

    uint32_t target_ino_num = 0U;
    core::error err = resolve_path(existing_path, target_ino_num, false);
    if (err != core::error::ok)
    {
        return err;
    }
    inode target_ino{};
    err = read_inode(target_ino_num, target_ino);
    if (err != core::error::ok)
    {
        return err;
    }
    if (target_ino.is_dir())
    {
        return core::error::is_a_directory;
    }

    uint32_t parent_ino_num = 0U;
    std::string_view leaf{};
    err = resolve_parent(new_path, parent_ino_num, leaf);
    if (err != core::error::ok)
    {
        return err;
    }
    inode parent_ino{};
    err = read_inode(parent_ino_num, parent_ino);
    if (err != core::error::ok)
    {
        return err;
    }

    uint32_t existing = 0U;
    if (dir_lookup(parent_ino, leaf, existing) == core::error::ok)
    {
        return core::error::already_exists;
    }

    jbd2_tx_guard tx(*this);
    err = tx.begin();
    if (err != core::error::ok)
    {
        return err;
    }

    err = dir_add_entry(parent_ino_num, parent_ino, leaf, target_ino_num,
                        mode_to_dir_ft(target_ino.mode));
    if (err != core::error::ok)
    {
        return err;
    }

    ++target_ino.links_count;
    err = write_inode(target_ino_num, target_ino);
    if (err != core::error::ok)
    {
        return err;
    }
    return tx.commit();
}

} // namespace atlas::ext
