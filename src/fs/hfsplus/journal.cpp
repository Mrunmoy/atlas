// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/journal.hpp"

#include "atlas/hfsplus/endian.hpp"
#include "atlas/hfsplus/fs_ccm_scratch.hpp"

#include <algorithm>
#include <cstring>

namespace atlas::hfsplus
{
namespace
{
// block_list_header field offsets (TN1150).
constexpr std::uint32_t k_blhdr_max_blocks_offset = 0;
constexpr std::uint32_t k_blhdr_num_blocks_offset = 2;
constexpr std::uint32_t k_blhdr_bytes_used_offset = 4;
constexpr std::uint32_t k_blhdr_checksum_offset = 8;
constexpr std::uint32_t k_blhdr_pad_offset = 12;
constexpr std::uint32_t k_blhdr_binfo_offset = 16;
constexpr std::uint32_t k_block_info_size = 16;

std::uint16_t load_native16(const std::uint8_t* p, bool le)
{
    if (le)
    {
        return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) |
                                          (static_cast<std::uint16_t>(p[1]) << 8));
    }
    return load_be16(p);
}

std::uint32_t load_native32(const std::uint8_t* p, bool le)
{
    return le ? load_le32(p) : load_be32(p);
}

std::uint64_t load_native64(const std::uint8_t* p, bool le)
{
    return le ? load_le64(p) : load_be64(p);
}
} // namespace

// ── lifetime ─────────────────────────────────────────────────
void journal::bind(block_io* io, std::uint32_t info_block_abn, std::uint8_t* staging,
                   std::uint32_t journal_start_abn, std::uint32_t journal_block_count)
{
    m_io = io;
    m_info_block_abn = info_block_abn;
    m_staging = staging;
    m_journal_start_abn = journal_start_abn;
    m_journal_block_count = journal_block_count;
    m_apple_offset = 0;
    m_apple_size = 0;
    // ABN 0 holds the volume header, so it can never be a journal info block.
    m_mode = (io != nullptr && staging != nullptr && info_block_abn != 0 &&
              journal_start_abn != 0 && journal_block_count >= 2)
                 ? journal_mode::jnl2
                 : journal_mode::disabled;
    m_dirty = false;
    m_in_transaction = false;
    m_entry_count = 0;
    m_sequence = 0;
}

void journal::bind_apple(block_io* io, std::uint32_t info_block_abn, std::uint8_t* staging,
                         std::uint64_t journal_byte_offset, std::uint64_t journal_byte_size)
{
    m_io = io;
    m_info_block_abn = info_block_abn;
    m_staging = staging;
    m_journal_start_abn = 0;
    m_journal_block_count = 0;
    m_apple_offset = journal_byte_offset;
    m_apple_size = journal_byte_size;
    bool ok = (io != nullptr && staging != nullptr && info_block_abn != 0 &&
               journal_byte_size >= (k_apple_jnl_hdr_size + k_apple_blhdr_size + k_sector_size));
    // When the volume size is known, refuse a JIB that places the journal
    // area outside the volume (or wraps uint64). Otherwise journal I/O
    // can alias the volume header after an offset wrap.
    if (ok && io->total_blocks() != 0 && io->block_size() != 0)
    {
        const std::uint64_t vol_bytes =
            static_cast<std::uint64_t>(io->total_blocks()) * io->block_size();
        if (journal_byte_offset > vol_bytes || journal_byte_size > vol_bytes - journal_byte_offset)
        {
            ok = false;
        }
    }
    m_mode = ok ? journal_mode::apple : journal_mode::disabled;
    m_dirty = false;
    m_in_transaction = false;
    m_entry_count = 0;
    m_sequence = 0;
}

std::int32_t journal::replay()
{
    if (m_mode == journal_mode::disabled)
    {
        return k_fs_ok;
    }
    if (m_mode == journal_mode::apple)
    {
        return replay_apple();
    }
    return replay_jnl2();
}

std::int32_t journal::create_empty()
{
    m_dirty = false;
    m_in_transaction = false;
    m_entry_count = 0;
    m_sequence = 0;
    if (m_mode == journal_mode::disabled)
    {
        return k_fs_ok;
    }
    if (m_mode == journal_mode::apple)
    {
        return create_empty_apple();
    }
    return write_info_block(false);
}

// ── transaction ──────────────────────────────────────────────
std::int32_t journal::begin()
{
    m_in_transaction = true;
    m_entry_count = 0;
    return k_fs_ok;
}

std::int32_t journal::log_block(std::uint32_t abn, const std::uint8_t* data, std::uint32_t len)
{
    if (!m_in_transaction || data == nullptr || m_mode == journal_mode::disabled)
    {
        return k_fs_err_invalid;
    }

    if (len == 0 || len > m_io->block_size())
    {
        return k_fs_err_invalid;
    }

    if (m_entry_count >= k_max_journal_entries)
    {
        return k_fs_err_no_space;
    }

    if (m_mode == journal_mode::jnl2)
    {
        if (m_entry_count + 1 >= m_journal_block_count)
        {
            return k_fs_err_no_space;
        }

        // Stage payload into the journal data area immediately (not in RAM).
        std::memset(m_staging, 0, m_io->block_size());
        std::memcpy(m_staging, data, len);
        const std::int32_t wr = m_io->write_block(m_journal_start_abn + 1 + m_entry_count,
                                                  m_staging, m_io->block_size());
        if (wr != k_fs_ok)
        {
            return wr;
        }
    }
    else
    {
        // Apple: stage into journal buffer after reserved blhdr region.
        // Layout while building: [jhdr][blhdr][block0][block1]...
        const std::uint64_t data_off =
            k_apple_jnl_hdr_size + k_apple_blhdr_size +
            static_cast<std::uint64_t>(m_entry_count) * m_io->block_size();
        if (data_off + m_io->block_size() > m_apple_size)
        {
            return k_fs_err_no_space;
        }

        std::memset(m_staging, 0, m_io->block_size());
        std::memcpy(m_staging, data, len);
        const std::int32_t wr =
            m_io->write_bytes(m_apple_offset + data_off, m_staging, m_io->block_size());
        if (wr != k_fs_ok)
        {
            return wr;
        }
    }

    m_entry_abns[m_entry_count++] = abn;
    return k_fs_ok;
}

std::int32_t journal::read_logged_block(std::uint32_t abn, std::uint8_t* out, bool& found)
{
    found = false;
    if (!m_in_transaction || out == nullptr || m_io == nullptr ||
        m_mode == journal_mode::disabled || m_entry_count == 0)
    {
        return k_fs_ok;
    }

    std::int32_t idx = -1;
    for (std::uint32_t i = 0; i < m_entry_count; ++i)
    {
        if (m_entry_abns[i] == abn)
        {
            idx = static_cast<std::int32_t>(i);
        }
    }
    if (idx < 0)
    {
        return k_fs_ok;
    }

    found = true;
    if (m_mode == journal_mode::jnl2)
    {
        return m_io->read_block(m_journal_start_abn + 1 + static_cast<std::uint32_t>(idx), out,
                                m_io->block_size());
    }

    const std::uint64_t data_off = k_apple_jnl_hdr_size + k_apple_blhdr_size +
                                   static_cast<std::uint64_t>(idx) * m_io->block_size();
    return m_io->read_bytes(m_apple_offset + data_off, out, m_io->block_size());
}

std::int32_t journal::commit()
{
    if (!m_in_transaction)
    {
        return k_fs_err_invalid;
    }

    if (m_mode == journal_mode::disabled || m_entry_count == 0)
    {
        m_in_transaction = false;
        m_entry_count = 0;
        return k_fs_ok;
    }

    if (m_mode == journal_mode::apple)
    {
        return commit_apple();
    }

    // Persist journal header/payload index first, then the dirty marker.
    // Marking dirty before the header can leave a dirty volume with no
    // replayable transaction after power loss.
    const std::int32_t wj = write_journal_area();
    if (wj != k_fs_ok)
    {
        return wj;
    }

    const std::int32_t wi = write_info_block(true);
    if (wi != k_fs_ok)
    {
        return wi;
    }

    const std::int32_t s1 = m_io->sync();
    if (s1 != k_fs_ok)
    {
        return s1;
    }

    if (m_inject_fail)
    {
        m_in_transaction = false;
        return k_fs_err_io;
    }

    std::array<std::uint8_t, k_max_allocation_block_size>& data = m_io->arena()->io_scratch();
    for (std::uint32_t i = 0; i < m_entry_count; ++i)
    {
        const std::int32_t rr =
            m_io->read_block(m_journal_start_abn + 1 + i, data.data(), m_io->block_size());
        if (rr != k_fs_ok)
        {
            return rr;
        }

        const std::int32_t wr = m_io->write_block(m_entry_abns[i], data.data(), m_io->block_size());
        if (wr != k_fs_ok)
        {
            return wr;
        }
    }

    const std::int32_t s2 = m_io->sync();
    if (s2 != k_fs_ok)
    {
        return s2;
    }

    m_in_transaction = false;
    m_entry_count = 0;
    return write_info_block(false);
}

std::int32_t journal::abort()
{
    m_in_transaction = false;
    m_entry_count = 0;
    return k_fs_ok;
}

// ── probe ────────────────────────────────────────────────────
std::int32_t journal::probe_apple_journal(block_io& io, std::uint32_t info_block_abn,
                                          std::uint8_t* scratch, bool& clean)
{
    clean = false;
    if (scratch == nullptr || info_block_abn == 0)
    {
        return k_fs_err_invalid;
    }

    const std::int32_t ri = io.read_block(info_block_abn, scratch, io.block_size());
    if (ri != k_fs_ok)
    {
        return ri;
    }

    const std::uint32_t flags = load_be32(scratch + k_jib_flags_offset);
    if ((flags & k_ji_journal_in_fs_mask) == 0)
    {
        // External journal device; ms-os cannot see it.
        return k_fs_ok;
    }

    if ((flags & k_ji_journal_need_init_mask) != 0)
    {
        // Apple asked for re-init, so the journal contents are meaningless.
        clean = true;
        return k_fs_ok;
    }

    const std::uint64_t offset = load_be64(scratch + k_jib_offset_offset);
    const std::uint64_t size = load_be64(scratch + k_jib_size_offset);
    if (size < k_sector_size)
    {
        return k_fs_err_corrupt;
    }
    if (io.total_blocks() != 0 && io.block_size() != 0)
    {
        const std::uint64_t vol_bytes =
            static_cast<std::uint64_t>(io.total_blocks()) * io.block_size();
        if (offset > vol_bytes || size > vol_bytes - offset)
        {
            return k_fs_err_corrupt;
        }
    }

    const std::int32_t rh = io.read_bytes(offset, scratch, k_sector_size);
    if (rh != k_fs_ok)
    {
        return rh;
    }

    // journal_header is written in the byte order of the machine that created
    // it, so accept either. start == end means there is nothing to replay.
    const std::uint32_t be_magic = load_be32(scratch);
    const std::uint32_t le_magic = load_le32(scratch);
    if (be_magic == k_apple_journal_magic)
    {
        clean = load_be64(scratch + k_apple_jnl_start_offset) ==
                load_be64(scratch + k_apple_jnl_end_offset);
        return k_fs_ok;
    }

    if (le_magic == k_apple_journal_magic)
    {
        clean = load_le64(scratch + k_apple_jnl_start_offset) ==
                load_le64(scratch + k_apple_jnl_end_offset);
        return k_fs_ok;
    }

    return k_fs_err_corrupt;
}

std::uint32_t journal::apple_checksum(const std::uint8_t* data, std::uint32_t len)
{
    std::uint32_t cksum = 0;
    for (std::uint32_t i = 0; i < len; ++i)
    {
        cksum = (cksum << 8) ^ (cksum + data[i]);
    }
    return cksum;
}

// ── helpers ──────────────────────────────────────────────────
std::int32_t journal::read_info_block()
{
    if (m_io == nullptr || m_mode != journal_mode::jnl2)
    {
        return k_fs_err_invalid;
    }

    std::array<std::uint8_t, k_max_allocation_block_size>& block = m_io->arena()->io_scratch();
    const std::int32_t rc = m_io->read_block(m_info_block_abn, block.data(), m_io->block_size());
    if (rc != k_fs_ok)
    {
        return rc;
    }

    if (load_be32(block.data() + k_journal_info_magic_offset) != k_journal_magic)
    {
        // Not an ms-os journal info block. Disable rather than interpret
        // arbitrary bytes as a dirty flag and replay over live metadata.
        m_mode = journal_mode::disabled;
        m_dirty = false;
        return k_fs_ok;
    }

    const std::uint32_t flags = load_be32(block.data() + k_journal_info_flags_offset);
    m_dirty = (flags & k_journal_info_dirty) != 0;
    return k_fs_ok;
}

std::int32_t journal::write_info_block(bool dirty)
{
    if (m_io == nullptr || m_mode != journal_mode::jnl2)
    {
        return k_fs_err_invalid;
    }

    std::array<std::uint8_t, k_max_allocation_block_size>& block = m_io->arena()->io_scratch();
    std::memset(block.data(), 0, block.size());
    store_be32(block.data() + k_journal_info_magic_offset, k_journal_magic);
    store_be32(block.data() + k_journal_info_flags_offset, dirty ? k_journal_info_dirty : 0);
    store_be64(block.data() + k_journal_info_start_offset,
               static_cast<std::uint64_t>(m_journal_start_abn) * m_io->block_size());
    store_be64(block.data() + k_journal_info_size_offset,
               static_cast<std::uint64_t>(m_journal_block_count) * m_io->block_size());
    m_dirty = dirty;
    return m_io->write_block(m_info_block_abn, block.data(), m_io->block_size());
}

std::int32_t journal::write_journal_area()
{
    if (m_staging == nullptr || m_io == nullptr || m_mode != journal_mode::jnl2)
    {
        return k_fs_err_invalid;
    }

    std::memset(m_staging, 0, m_io->block_size());
    store_be32(m_staging, k_journal_magic);
    store_be32(m_staging + 4, m_sequence++);
    store_be32(m_staging + 8, m_entry_count);

    for (std::uint32_t i = 0; i < m_entry_count; ++i)
    {
        store_be32(m_staging + 16 + i * 4, m_entry_abns[i]);
    }

    return m_io->write_block(m_journal_start_abn, m_staging, m_io->block_size());
}

std::int32_t journal::replay_jnl2()
{
    const std::int32_t ri = read_info_block();
    if (ri != k_fs_ok)
    {
        return ri;
    }

    if (m_mode != journal_mode::jnl2 || !m_dirty)
    {
        return k_fs_ok;
    }

    if (m_journal_block_count < 2 || m_staging == nullptr)
    {
        return k_fs_err_corrupt;
    }

    const std::int32_t hr = m_io->read_block(m_journal_start_abn, m_staging, m_io->block_size());
    if (hr != k_fs_ok)
    {
        return hr;
    }

    const std::uint32_t magic = load_be32(m_staging);
    const std::uint32_t count = load_be32(m_staging + 8);
    const std::uint32_t max_data_blocks = m_journal_block_count - 1;
    // Dirty bit is set before the journal header is written. A power loss (or a
    // stale dirty flag on recycled media) can leave dirty=1 with no valid JNL2
    // header. Drop the incomplete transaction rather than failing mount.
    if (magic != k_journal_magic || count > max_data_blocks || count > k_max_journal_entries)
    {
        return write_info_block(false);
    }

    std::array<std::uint8_t, k_max_allocation_block_size>& data = m_io->arena()->io_scratch();
    for (std::uint32_t i = 0; i < count; ++i)
    {
        const std::uint32_t abn = load_be32(m_staging + 16 + i * 4);
        const std::int32_t rr =
            m_io->read_block(m_journal_start_abn + 1 + i, data.data(), m_io->block_size());
        if (rr != k_fs_ok)
        {
            return rr;
        }

        const std::int32_t wr = m_io->write_block(abn, data.data(), m_io->block_size());
        if (wr != k_fs_ok)
        {
            return wr;
        }
    }

    return write_info_block(false);
}

std::int32_t journal::replay_apple()
{
    std::uint64_t start = 0;
    std::uint64_t end = 0;
    std::uint32_t blhdr_size = 0;
    std::uint32_t jhdr_size = 0;
    bool little_endian = false;
    const std::int32_t rh = read_apple_header(start, end, blhdr_size, jhdr_size, little_endian);
    if (rh != k_fs_ok)
    {
        return rh;
    }

    m_dirty = (start != end);
    if (!m_dirty)
    {
        return k_fs_ok;
    }

    if (start < jhdr_size || end < jhdr_size)
    {
        return k_fs_err_corrupt;
    }

    const std::int32_t ar =
        apply_apple_transaction(start, end, blhdr_size, jhdr_size, little_endian);
    if (ar != k_fs_ok)
    {
        return ar;
    }

    // Marking clean after replaying an already-pending transaction
    // changes nothing about the journal's declared geometry -- preserve
    // whatever blhdr_size/jhdr_size this volume actually had (which may
    // be a foreign/macOS-authored volume's own values) instead of
    // silently overwriting them with ms-os's own constants.
    return write_apple_header(jhdr_size, jhdr_size, blhdr_size, jhdr_size);
}

std::int32_t journal::create_empty_apple()
{
    // journal_info_block: in-FS journal at m_appleOffset / m_appleSize.
    std::array<std::uint8_t, k_max_allocation_block_size>& jib = m_io->arena()->io_scratch();
    std::memset(jib.data(), 0, jib.size());
    store_be32(jib.data() + k_jib_flags_offset, k_ji_journal_in_fs_mask);
    store_be64(jib.data() + k_jib_offset_offset, m_apple_offset);
    store_be64(jib.data() + k_jib_size_offset, m_apple_size);
    const std::int32_t wj = m_io->write_block(m_info_block_abn, jib.data(), m_io->block_size());
    if (wj != k_fs_ok)
    {
        return wj;
    }

    // Clean JNLx: start == end == jhdr_size (empty circular buffer).
    // A freshly-created journal has no prior geometry to preserve.
    return write_apple_header(k_apple_jnl_hdr_size, k_apple_jnl_hdr_size, k_apple_blhdr_size,
                              k_apple_jnl_hdr_size);
}

std::int32_t journal::commit_apple()
{
    const std::int32_t wt = write_apple_transaction();
    if (wt != k_fs_ok)
    {
        return wt;
    }

    const std::int32_t s1 = m_io->sync();
    if (s1 != k_fs_ok)
    {
        return s1;
    }

    if (m_inject_fail)
    {
        m_in_transaction = false;
        return k_fs_err_io;
    }

    std::uint64_t start = 0;
    std::uint64_t end = 0;
    std::uint32_t blhdr_size = 0;
    std::uint32_t jhdr_size = 0;
    bool little_endian = false;
    const std::int32_t rh = read_apple_header(start, end, blhdr_size, jhdr_size, little_endian);
    if (rh != k_fs_ok)
    {
        return rh;
    }

    const std::int32_t ar =
        apply_apple_transaction(start, end, blhdr_size, jhdr_size, little_endian);
    if (ar != k_fs_ok)
    {
        return ar;
    }

    const std::int32_t s2 = m_io->sync();
    if (s2 != k_fs_ok)
    {
        return s2;
    }

    m_in_transaction = false;
    m_entry_count = 0;
    // Marking clean after applying the transaction write_apple_transaction()
    // just published -- preserve the geometry read_apple_header() read
    // back above (which, for this call path, is ms-os's own constants
    // since write_apple_transaction() just wrote them).
    return write_apple_header(jhdr_size, jhdr_size, blhdr_size, jhdr_size);
}

std::int32_t journal::write_apple_header(std::uint64_t start, std::uint64_t end,
                                         std::uint32_t blhdr_size, std::uint32_t jhdr_size)
{
    if (m_io == nullptr || m_staging == nullptr || m_mode != journal_mode::apple)
    {
        return k_fs_err_invalid;
    }

    std::memset(m_staging, 0, k_apple_jnl_hdr_size);
    store_be32(m_staging, k_apple_journal_magic);
    store_be32(m_staging + 4, k_apple_journal_endian);
    store_be64(m_staging + k_apple_jnl_start_offset, start);
    store_be64(m_staging + k_apple_jnl_end_offset, end);
    store_be64(m_staging + k_apple_jnl_size_offset, m_apple_size);
    store_be32(m_staging + k_apple_jnl_blhdr_size_offset, blhdr_size);
    store_be32(m_staging + k_apple_jnl_checksum_offset, 0);
    store_be32(m_staging + k_apple_jnl_jhdr_size_offset, jhdr_size);
    const std::uint32_t ck = apple_checksum(m_staging, k_apple_jnl_jhdr_size_offset + 4);
    store_be32(m_staging + k_apple_jnl_checksum_offset, ck);

    m_dirty = (start != end);
    return m_io->write_bytes(m_apple_offset, m_staging, k_apple_jnl_hdr_size);
}

std::int32_t journal::read_apple_header(std::uint64_t& start, std::uint64_t& end,
                                        std::uint32_t& blhdr_size, std::uint32_t& jhdr_size,
                                        bool& little_endian)
{
    start = 0;
    end = 0;
    blhdr_size = 0;
    jhdr_size = 0;
    little_endian = false;
    if (m_io == nullptr || m_staging == nullptr)
    {
        return k_fs_err_invalid;
    }

    const std::int32_t rh = m_io->read_bytes(m_apple_offset, m_staging, k_apple_jnl_hdr_size);
    if (rh != k_fs_ok)
    {
        return rh;
    }

    const std::uint32_t be_magic = load_be32(m_staging);
    const std::uint32_t le_magic = load_le32(m_staging);
    if (be_magic == k_apple_journal_magic)
    {
        little_endian = false;
    }
    else if (le_magic == k_apple_journal_magic)
    {
        little_endian = true;
    }
    else
    {
        return k_fs_err_corrupt;
    }

    start = load_native64(m_staging + k_apple_jnl_start_offset, little_endian);
    end = load_native64(m_staging + k_apple_jnl_end_offset, little_endian);
    blhdr_size = load_native32(m_staging + k_apple_jnl_blhdr_size_offset, little_endian);
    jhdr_size = load_native32(m_staging + k_apple_jnl_jhdr_size_offset, little_endian);
    if (jhdr_size < k_sector_size || blhdr_size < k_blhdr_binfo_offset + k_block_info_size ||
        blhdr_size > m_apple_size)
    {
        return k_fs_err_corrupt;
    }

    // Verify jhdr checksum (TN1150 / Apple journal_header.checksum).
    {
        std::uint8_t hdr_copy[k_apple_jnl_hdr_size]{};
        std::memcpy(hdr_copy, m_staging, k_apple_jnl_hdr_size);
        const std::uint32_t stored =
            load_native32(hdr_copy + k_apple_jnl_checksum_offset, little_endian);
        std::memset(hdr_copy + k_apple_jnl_checksum_offset, 0, 4);
        const std::uint32_t calc = apple_checksum(hdr_copy, k_apple_jnl_jhdr_size_offset + 4);
        // A stored checksum of exactly 0 is not "not present" -- real
        // macOS always computes and stores a real checksum, so a zero
        // value here is corruption (or a crafted header trying to
        // bypass validation), not a legitimate legacy convention.
        if (stored != calc)
        {
            return k_fs_err_corrupt;
        }
    }
    return k_fs_ok;
}

std::int32_t journal::write_apple_transaction()
{
    // Single block_list_header + data already staged by log_block.
    const std::uint32_t num_blocks = m_entry_count + 1; // + dummy slot
    const std::uint32_t data_bytes = m_entry_count * m_io->block_size();
    const std::uint32_t bytes_used = k_apple_blhdr_size + data_bytes;
    const std::uint64_t start = k_apple_jnl_hdr_size;
    const std::uint64_t end = start + bytes_used;
    if (end > m_apple_size)
    {
        return k_fs_err_no_space;
    }

    std::memset(m_staging, 0, k_apple_blhdr_size);
    const std::uint16_t max_blocks =
        static_cast<std::uint16_t>((k_apple_blhdr_size - k_blhdr_binfo_offset) / k_block_info_size);
    store_be16(m_staging + k_blhdr_max_blocks_offset, max_blocks);
    store_be16(m_staging + k_blhdr_num_blocks_offset, static_cast<std::uint16_t>(num_blocks));
    store_be32(m_staging + k_blhdr_bytes_used_offset, bytes_used);
    store_be32(m_staging + k_blhdr_checksum_offset, 0);
    store_be32(m_staging + k_blhdr_pad_offset, 0);

    // binfo[0]: chain next = 0 (no additional block lists).
    store_be64(m_staging + k_blhdr_binfo_offset, 0);
    store_be32(m_staging + k_blhdr_binfo_offset + 8, 0);

    for (std::uint32_t i = 0; i < m_entry_count; ++i)
    {
        std::uint8_t* bi = m_staging + k_blhdr_binfo_offset + (i + 1) * k_block_info_size;
        const std::uint64_t sector =
            static_cast<std::uint64_t>(m_entry_abns[i]) * (m_io->block_size() / k_sector_size);
        store_be64(bi, sector);
        store_be32(bi + 8, m_io->block_size());
    }

    store_be32(m_staging + k_blhdr_checksum_offset, 0);
    const std::uint32_t ck = apple_checksum(m_staging, k_apple_blhdr_size);
    store_be32(m_staging + k_blhdr_checksum_offset, ck);

    const std::int32_t wb =
        m_io->write_bytes(m_apple_offset + start, m_staging, k_apple_blhdr_size);
    if (wb != k_fs_ok)
    {
        return wb;
    }

    // Publish dirty range: start != end. This transaction was just
    // written in ms-os's own shape (the blhdr above is always
    // k_apple_blhdr_size), so the header's declared geometry legitimately
    // becomes ms-os's own constants here, regardless of what a prior
    // foreign transaction's geometry might have been.
    return write_apple_header(start, end, k_apple_blhdr_size, k_apple_jnl_hdr_size);
}

std::int32_t journal::apply_apple_transaction(std::uint64_t start, std::uint64_t end,
                                              std::uint32_t blhdr_size, std::uint32_t jhdr_size,
                                              bool little_endian)
{
    const std::uint64_t txn_len = journal_txn_length(start, end, m_apple_size, jhdr_size);
    if (txn_len == 0 || blhdr_size > k_journal_staging_size || blhdr_size > txn_len)
    {
        return k_fs_err_corrupt;
    }

    std::uint64_t list_off = start;
    std::uint64_t consumed = 0;
    // Walk the block_list_header chain (binfo[0].next); single-list has next==0.
    for (std::uint32_t list_guard = 0; list_guard < 16; ++list_guard)
    {
        const std::int32_t rb = read_journal_bytes(list_off, m_staging, blhdr_size, jhdr_size);
        if (rb != k_fs_ok)
        {
            return rb;
        }

        const std::uint16_t num_blocks =
            load_native16(m_staging + k_blhdr_num_blocks_offset, little_endian);
        const std::uint32_t bytes_used =
            load_native32(m_staging + k_blhdr_bytes_used_offset, little_endian);
        {
            const std::uint32_t stored_ck =
                load_native32(m_staging + k_blhdr_checksum_offset, little_endian);
            std::uint8_t bl_copy[k_journal_staging_size]{};
            if (blhdr_size <= sizeof(bl_copy))
            {
                std::memcpy(bl_copy, m_staging, blhdr_size);
                std::memset(bl_copy + k_blhdr_checksum_offset, 0, 4);
                const std::uint32_t calc = apple_checksum(bl_copy, blhdr_size);
                // See read_apple_header(): a stored checksum of exactly 0
                // is corruption, not "not present" -- accepting it here
                // let a corrupted block_list_header with bogus
                // num_blocks/binfo/sector/bsize fields through unverified.
                if (stored_ck != calc)
                {
                    return k_fs_err_corrupt;
                }
            }
        }
        if (num_blocks < 2 || num_blocks > k_max_journal_entries + 1)
        {
            return k_fs_err_corrupt;
        }
        if (bytes_used < blhdr_size || consumed + bytes_used > txn_len)
        {
            return k_fs_err_corrupt;
        }

        const std::uint32_t binfo_bytes = blhdr_size - k_blhdr_binfo_offset;
        if (static_cast<std::uint32_t>(num_blocks) * k_block_info_size > binfo_bytes)
        {
            return k_fs_err_corrupt;
        }

        // binfo[0].next chains to the next blhdr offset within the journal area
        // (0 = end of chain). Data payload starts immediately after this blhdr.
        const std::uint8_t* b0 = m_staging + k_blhdr_binfo_offset;
        const std::uint32_t next_off = load_native32(b0 + 8, little_endian);

        std::uint64_t data_off = journal_advance(list_off, blhdr_size, m_apple_size, jhdr_size);
        std::array<std::uint8_t, k_max_allocation_block_size>& data = m_io->arena()->io_scratch();
        for (std::uint16_t i = 1; i < num_blocks; ++i)
        {
            const std::uint8_t* bi = m_staging + k_blhdr_binfo_offset + i * k_block_info_size;
            const std::uint64_t sector = load_native64(bi, little_endian);
            const std::uint32_t bsize = load_native32(bi + 8, little_endian);
            if (bsize == 0 || bsize > m_io->block_size() || (bsize % k_sector_size) != 0)
            {
                return k_fs_err_corrupt;
            }
            // sector * 512 must not wrap: a hostile binfo can otherwise
            // write the replay payload onto the volume header.
            if (sector > (UINT64_MAX / k_sector_size))
            {
                return k_fs_err_corrupt;
            }
            const std::uint64_t disk_off = sector * k_sector_size;
            if (m_io->total_blocks() != 0)
            {
                const std::uint64_t volume_bytes =
                    static_cast<std::uint64_t>(m_io->total_blocks()) * m_io->block_size();
                if (disk_off > volume_bytes || bsize > volume_bytes - disk_off)
                {
                    return k_fs_err_corrupt;
                }
            }

            const std::int32_t rd = read_journal_bytes(data_off, data.data(), bsize, jhdr_size);
            if (rd != k_fs_ok)
            {
                return rd;
            }

            const std::int32_t wr = m_io->write_bytes(disk_off, data.data(), bsize);
            if (wr != k_fs_ok)
            {
                return wr;
            }
            data_off = journal_advance(data_off, bsize, m_apple_size, jhdr_size);
        }

        consumed += bytes_used;
        if (next_off == 0)
        {
            break;
        }
        if (next_off < jhdr_size || next_off >= m_apple_size)
        {
            return k_fs_err_corrupt;
        }
        list_off = next_off;
    }

    if (consumed != txn_len)
    {
        return k_fs_err_corrupt;
    }
    return k_fs_ok;
}

std::int32_t journal::read_journal_bytes(std::uint64_t off, std::uint8_t* buf, std::uint32_t len,
                                         std::uint32_t jhdr_size)
{
    if (m_io == nullptr || buf == nullptr || len == 0 || off < jhdr_size || off >= m_apple_size)
    {
        return k_fs_err_invalid;
    }

    std::uint32_t done = 0;
    while (done < len)
    {
        const std::uint32_t chunk = static_cast<std::uint32_t>(
            std::min(static_cast<std::uint64_t>(len - done), m_apple_size - off));
        const std::int32_t rd = m_io->read_bytes(m_apple_offset + off, buf + done, chunk);
        if (rd != k_fs_ok)
        {
            return rd;
        }
        done += chunk;
        off = jhdr_size; // wrap past journal_header
    }
    return k_fs_ok;
}

std::uint64_t journal::journal_txn_length(std::uint64_t start, std::uint64_t end,
                                          std::uint64_t apple_size, std::uint32_t jhdr_size)
{
    if (start < jhdr_size || end < jhdr_size || start >= apple_size || end > apple_size)
    {
        return 0;
    }
    if (end >= start)
    {
        return end - start;
    }
    return (apple_size - start) + (end - jhdr_size);
}

std::uint64_t journal::journal_advance(std::uint64_t off, std::uint64_t add,
                                       std::uint64_t apple_size, std::uint32_t jhdr_size)
{
    if (off < jhdr_size || off >= apple_size || apple_size <= jhdr_size)
    {
        return off;
    }
    const std::uint64_t payload = apple_size - jhdr_size;
    const std::uint64_t rel = (off - jhdr_size + add) % payload;
    return jhdr_size + rel;
}

} // namespace atlas::hfsplus
