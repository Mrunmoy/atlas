// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/extents.hpp"

#include "atlas/hfsplus/b_tree.hpp"
#include "atlas/hfsplus/endian.hpp"
#include "atlas/hfsplus/fs_ccm_scratch.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace atlas::hfsplus
{
namespace
{
std::uint32_t inline_coverage(const fork_data& fork)
{
    std::uint32_t n = 0;
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        n += fork.extents[i].block_count;
    }
    return n;
}

void encode_extent_descriptor(std::uint8_t* out, const extent& e)
{
    store_be32(out + 0, e.start_block);
    store_be32(out + 4, e.block_count);
}

extent decode_extent_descriptor(const std::uint8_t* p)
{
    extent e{};
    e.start_block = load_be32(p + 0);
    e.block_count = load_be32(p + 4);
    return e;
}
} // namespace

// ── resolve ──────────────────────────────────────────────────
std::int32_t extent_map::resolve(const fork_data& fork, std::uint32_t logical_block,
                                 std::uint32_t& physical_abn)
{
    std::uint32_t remaining = logical_block;
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        if (fork.extents[i].block_count == 0)
        {
            break;
        }

        if (remaining < fork.extents[i].block_count)
        {
            // Hostile start_block near UINT32_MAX + remaining wraps to a
            // low in-volume ABN (e.g. the volume header). Reject before
            // block_io sees an apparently-valid offset.
            if (fork.extents[i].start_block > UINT32_MAX - remaining)
            {
                return k_fs_err_corrupt;
            }
            physical_abn = fork.extents[i].start_block + remaining;
            return k_fs_ok;
        }
        remaining -= fork.extents[i].block_count;
    }
    return k_fs_err_invalid;
}

std::int32_t extent_map::resolve_fork(const fork_data& fork, std::uint32_t file_id,
                                      std::uint8_t fork_type, std::uint32_t logical_block,
                                      std::uint32_t& physical_abn)
{
    const std::int32_t inline_rc = resolve(fork, logical_block, physical_abn);
    if (inline_rc == k_fs_ok)
    {
        return k_fs_ok;
    }

    if (m_overflow_tree == nullptr || logical_block < inline_coverage(fork))
    {
        return inline_rc;
    }

    std::uint32_t node_num = 0;
    std::uint16_t rec_index = 0;
    bool found = false;
    std::uint32_t rec_start = 0;
    const std::int32_t lk = lookup_overflow_record(file_id, fork_type, logical_block, node_num,
                                                   rec_index, found, rec_start);
    if (lk != k_fs_ok || !found)
    {
        return k_fs_err_invalid;
    }

    const std::int32_t rn = m_overflow_tree->read_node(node_num);
    if (rn != k_fs_ok)
    {
        return rn;
    }

    std::uint16_t data_len = 0;
    const std::uint8_t* data = m_overflow_tree->record_data(rec_index, data_len);
    if (data == nullptr || data_len < k_extent_overflow_record_size)
    {
        return k_fs_err_corrupt;
    }

    std::uint32_t remaining = logical_block - rec_start;
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        const extent e = decode_extent_descriptor(data + i * 8);
        if (e.block_count == 0)
        {
            break;
        }
        if (remaining < e.block_count)
        {
            if (e.start_block > UINT32_MAX - remaining)
            {
                return k_fs_err_corrupt;
            }
            physical_abn = e.start_block + remaining;
            return k_fs_ok;
        }
        remaining -= e.block_count;
    }
    return k_fs_err_invalid;
}

// ── transfer ─────────────────────────────────────────────────
std::int32_t extent_map::read_fork(block_io& io, const fork_data& fork, std::uint64_t byte_offset,
                                   std::uint8_t* buf, std::uint32_t len)
{
    if (buf == nullptr)
    {
        return k_fs_err_invalid;
    }

    if (len == 0)
    {
        return k_fs_ok;
    }

    const std::uint32_t block_size = io.block_size();
    std::uint32_t done = 0;
    while (done < len)
    {
        const std::uint64_t abs = byte_offset + done;
        const std::uint32_t logical_block = static_cast<std::uint32_t>(abs / block_size);
        const std::uint32_t offset_in_block = static_cast<std::uint32_t>(abs % block_size);
        const std::uint32_t chunk = std::min(block_size - offset_in_block, len - done);

        std::uint32_t abn = 0;
        const std::int32_t rc = resolve(fork, logical_block, abn);
        if (rc != k_fs_ok)
        {
            return rc;
        }

        if (offset_in_block == 0 && chunk == block_size)
        {
            const std::int32_t br = io.read_block(abn, buf + done, block_size);
            if (br != k_fs_ok)
            {
                return br;
            }
        }
        else
        {
            // Not m_io->arena()->io_scratch(): this is B-tree node I/O (b_tree.cpp's
            // read_node_internal), which can run while a split has that
            // shared arena's first k_max_node_size bytes checked out as
            // g_split_source. See fs_ccm_scratch.hpp.
            std::array<std::uint8_t, k_max_allocation_block_size> scratch{};
            const std::int32_t br = io.read_block(abn, scratch.data(), block_size);
            if (br != k_fs_ok)
            {
                return br;
            }
            std::memcpy(buf + done, scratch.data() + offset_in_block, chunk);
        }
        done += chunk;
    }
    return k_fs_ok;
}

std::int32_t extent_map::write_fork(block_io& io, fork_data& fork, std::uint64_t byte_offset,
                                    const std::uint8_t* buf, std::uint32_t len)
{
    if (buf == nullptr)
    {
        return k_fs_err_invalid;
    }

    if (len == 0)
    {
        return k_fs_ok;
    }

    const std::uint32_t block_size = io.block_size();
    std::uint32_t done = 0;
    while (done < len)
    {
        const std::uint64_t abs = byte_offset + done;
        const std::uint32_t logical_block = static_cast<std::uint32_t>(abs / block_size);
        const std::uint32_t offset_in_block = static_cast<std::uint32_t>(abs % block_size);
        const std::uint32_t chunk = std::min(block_size - offset_in_block, len - done);

        std::uint32_t abn = 0;
        const std::int32_t rc = resolve(fork, logical_block, abn);
        if (rc != k_fs_ok)
        {
            return rc;
        }

        if (offset_in_block == 0 && chunk == block_size)
        {
            const std::int32_t bw = io.write_block(abn, buf + done, block_size);
            if (bw != k_fs_ok)
            {
                return bw;
            }
        }
        else
        {
            // Not m_io->arena()->io_scratch(): see the identical note in read_fork() above --
            // this is the B-tree node I/O write path.
            std::array<std::uint8_t, k_max_allocation_block_size> scratch{};
            const std::int32_t br = io.read_block(abn, scratch.data(), block_size);
            if (br != k_fs_ok)
            {
                return br;
            }
            std::memcpy(scratch.data() + offset_in_block, buf + done, chunk);
            const std::int32_t bw = io.write_block(abn, scratch.data(), block_size);
            if (bw != k_fs_ok)
            {
                return bw;
            }
        }
        done += chunk;
    }

    const std::uint64_t end = byte_offset + len;
    if (end > fork.logical_size)
    {
        fork.logical_size = end;
    }
    return k_fs_ok;
}

std::int32_t extent_map::read_fork_data(block_io& io, const fork_data& fork, std::uint32_t file_id,
                                        std::uint8_t fork_type, std::uint64_t byte_offset,
                                        std::uint8_t* buf, std::uint32_t len)
{
    if (buf == nullptr)
    {
        return k_fs_err_invalid;
    }
    if (len == 0)
    {
        return k_fs_ok;
    }

    const std::uint32_t block_size = io.block_size();
    std::uint32_t done = 0;
    while (done < len)
    {
        const std::uint64_t abs = byte_offset + done;
        const std::uint32_t logical_block = static_cast<std::uint32_t>(abs / block_size);
        const std::uint32_t offset_in_block = static_cast<std::uint32_t>(abs % block_size);
        const std::uint32_t chunk = std::min(block_size - offset_in_block, len - done);

        std::uint32_t abn = 0;
        const std::int32_t rc = resolve_fork(fork, file_id, fork_type, logical_block, abn);
        if (rc != k_fs_ok)
        {
            return rc;
        }

        if (offset_in_block == 0 && chunk == block_size)
        {
            const std::int32_t br = io.read_block(abn, buf + done, block_size);
            if (br != k_fs_ok)
            {
                return br;
            }
        }
        else
        {
            std::array<std::uint8_t, k_max_allocation_block_size>& scratch =
                io.arena()->io_scratch();
            const std::int32_t br = io.read_block(abn, scratch.data(), block_size);
            if (br != k_fs_ok)
            {
                return br;
            }
            std::memcpy(buf + done, scratch.data() + offset_in_block, chunk);
        }
        done += chunk;
    }
    return k_fs_ok;
}

std::int32_t extent_map::write_fork_data(block_io& io, fork_data& fork, std::uint32_t file_id,
                                         std::uint8_t fork_type, std::uint64_t byte_offset,
                                         const std::uint8_t* buf, std::uint32_t len)
{
    if (buf == nullptr)
    {
        return k_fs_err_invalid;
    }
    if (len == 0)
    {
        return k_fs_ok;
    }

    const std::uint32_t block_size = io.block_size();
    std::uint32_t done = 0;
    while (done < len)
    {
        const std::uint64_t abs = byte_offset + done;
        const std::uint32_t logical_block = static_cast<std::uint32_t>(abs / block_size);
        const std::uint32_t offset_in_block = static_cast<std::uint32_t>(abs % block_size);
        const std::uint32_t chunk = std::min(block_size - offset_in_block, len - done);

        std::uint32_t abn = 0;
        const std::int32_t rc = resolve_fork(fork, file_id, fork_type, logical_block, abn);
        if (rc != k_fs_ok)
        {
            return rc;
        }

        if (offset_in_block == 0 && chunk == block_size)
        {
            const std::int32_t bw = io.write_block(abn, buf + done, block_size);
            if (bw != k_fs_ok)
            {
                return bw;
            }
        }
        else
        {
            std::array<std::uint8_t, k_max_allocation_block_size>& scratch =
                io.arena()->io_scratch();
            const std::int32_t br = io.read_block(abn, scratch.data(), block_size);
            if (br != k_fs_ok)
            {
                return br;
            }
            std::memcpy(scratch.data() + offset_in_block, buf + done, chunk);
            const std::int32_t bw = io.write_block(abn, scratch.data(), block_size);
            if (bw != k_fs_ok)
            {
                return bw;
            }
        }
        done += chunk;
    }

    const std::uint64_t end = byte_offset + len;
    if (end > fork.logical_size)
    {
        fork.logical_size = end;
    }
    return k_fs_ok;
}

// ── overflow ─────────────────────────────────────────────────
std::int32_t extent_map::append_extent(fork_data& fork, std::uint32_t start_abn,
                                       std::uint32_t block_count)
{
    if (block_count == 0)
    {
        return k_fs_ok;
    }

    std::int32_t last = -1;
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        if (fork.extents[i].block_count == 0)
        {
            break;
        }
        last = static_cast<std::int32_t>(i);
    }

    if (last >= 0)
    {
        extent& prev = fork.extents[static_cast<std::uint32_t>(last)];
        if (prev.start_block + prev.block_count == start_abn)
        {
            prev.block_count += block_count;
            fork.total_blocks += block_count;
            return k_fs_ok;
        }
    }

    if (last + 1 < 8)
    {
        const std::uint32_t slot = static_cast<std::uint32_t>(last + 1);
        fork.extents[slot].start_block = start_abn;
        fork.extents[slot].block_count = block_count;
        fork.total_blocks += block_count;
        return k_fs_ok;
    }

    return k_fs_err_no_space;
}

std::int32_t extent_map::append_extent_for_file(fork_data& fork, std::uint32_t file_id,
                                                std::uint8_t fork_type, std::uint32_t start_abn,
                                                std::uint32_t block_count)
{
    const std::int32_t inline_rc = append_extent(fork, start_abn, block_count);
    if (inline_rc == k_fs_ok)
    {
        return k_fs_ok;
    }
    if (inline_rc != k_fs_err_no_space)
    {
        return inline_rc;
    }
    return append_overflow(fork, file_id, fork_type, start_abn, block_count);
}

std::int32_t extent_map::for_each_overflow_extent(
    std::uint32_t file_id, std::uint8_t fork_type,
    bool (*visit)(std::uint32_t start_abn, std::uint32_t block_count, void* ctx), void* ctx)
{
    if (m_overflow_tree == nullptr || visit == nullptr)
    {
        return k_fs_ok;
    }

    // Walk by repeatedly searching for the next record of this file.
    std::uint32_t start_hint = 0;
    for (;;)
    {
        std::array<std::uint8_t, k_extent_key_max_length> key{};
        encode_extent_key(fork_type, file_id, start_hint, key.data(),
                          static_cast<std::uint16_t>(key.size()));

        std::uint32_t node_num = 0;
        std::uint16_t rec_index = 0;
        bool found = false;
        const std::int32_t sr =
            m_overflow_tree->search(key.data(), k_extent_key_max_length, extent_key_compare,
                                    nullptr, node_num, rec_index, found);
        if (sr != k_fs_ok)
        {
            return sr;
        }

        const std::int32_t rn = m_overflow_tree->read_node(node_num);
        if (rn != k_fs_ok)
        {
            return rn;
        }

        // If exact miss, rec_index is the first greater key — use it if same file.
        std::uint16_t idx = found ? rec_index : rec_index;
        std::uint16_t key_len = 0;
        const std::uint8_t* rk = m_overflow_tree->record_key(idx, key_len);
        if (rk == nullptr || key_len < k_extent_key_max_length || rk[0] != fork_type ||
            load_be32(rk + 2) != file_id)
        {
            // Try previous if we landed past the file's records.
            if (!found && idx > 0)
            {
                idx = static_cast<std::uint16_t>(idx - 1);
                rk = m_overflow_tree->record_key(idx, key_len);
            }
            if (rk == nullptr || key_len < k_extent_key_max_length || rk[0] != fork_type ||
                load_be32(rk + 2) != file_id)
            {
                return k_fs_ok;
            }
            if (load_be32(rk + 6) < start_hint)
            {
                return k_fs_ok;
            }
        }

        const std::uint32_t rec_start = load_be32(rk + 6);
        if (rec_start < start_hint && !found)
        {
            // Need the next record after this one — bump hint past this record.
            std::uint16_t data_len = 0;
            const std::uint8_t* data = m_overflow_tree->record_data(idx, data_len);
            std::uint32_t covered = 0;
            if (data != nullptr && data_len >= k_extent_overflow_record_size)
            {
                for (std::uint32_t i = 0; i < 8; ++i)
                {
                    covered += decode_extent_descriptor(data + i * 8).block_count;
                }
            }
            start_hint = rec_start + (covered > 0 ? covered : 1);
            continue;
        }

        std::uint16_t data_len = 0;
        const std::uint8_t* data = m_overflow_tree->record_data(idx, data_len);
        if (data == nullptr || data_len < k_extent_overflow_record_size)
        {
            return k_fs_err_corrupt;
        }

        std::uint32_t covered = 0;
        for (std::uint32_t i = 0; i < 8; ++i)
        {
            const extent e = decode_extent_descriptor(data + i * 8);
            if (e.block_count == 0)
            {
                break;
            }
            if (!visit(e.start_block, e.block_count, ctx))
            {
                return k_fs_ok;
            }
            covered += e.block_count;
        }

        start_hint = rec_start + (covered > 0 ? covered : 1);
    }
}

std::int32_t extent_map::remove_overflow_for_file(std::uint32_t file_id, std::uint8_t fork_type)
{
    if (m_overflow_tree == nullptr)
    {
        return k_fs_ok;
    }

    for (;;)
    {
        std::array<std::uint8_t, k_extent_key_max_length> probe{};
        encode_extent_key(fork_type, file_id, 0, probe.data(),
                          static_cast<std::uint16_t>(probe.size()));

        std::uint32_t node_num = 0;
        std::uint16_t rec_index = 0;
        bool found = false;
        const std::int32_t sr =
            m_overflow_tree->search(probe.data(), k_extent_key_max_length, extent_key_compare,
                                    nullptr, node_num, rec_index, found);
        if (sr != k_fs_ok)
        {
            return sr;
        }

        // Empty tree (no root / no leaf records).
        if (node_num == 0)
        {
            return k_fs_ok;
        }

        const std::int32_t rn = m_overflow_tree->read_node(node_num);
        if (rn != k_fs_ok)
        {
            return rn;
        }

        // search() insertion point is the first key > probe. For probe
        // start_block=0 that is the first overflow record for this file,
        // if any exist.
        std::uint16_t idx = rec_index;
        std::uint16_t key_len = 0;
        const std::uint8_t* rk = nullptr;
        if (found)
        {
            rk = m_overflow_tree->record_key(idx, key_len);
        }
        else
        {
            // Prefer the key at the insertion point; if it is past this
            // file's range, the predecessor may still belong to us.
            rk = m_overflow_tree->record_key(idx, key_len);
            if (rk == nullptr || key_len < k_extent_key_max_length || rk[0] != fork_type ||
                load_be32(rk + 2) != file_id)
            {
                if (idx == 0)
                {
                    return k_fs_ok;
                }
                idx = static_cast<std::uint16_t>(idx - 1);
                rk = m_overflow_tree->record_key(idx, key_len);
            }
        }

        if (rk == nullptr || key_len < k_extent_key_max_length || rk[0] != fork_type ||
            load_be32(rk + 2) != file_id)
        {
            return k_fs_ok;
        }

        std::array<std::uint8_t, k_extent_key_max_length> del_key{};
        std::memcpy(del_key.data(), rk, k_extent_key_max_length);
        const std::int32_t rr = m_overflow_tree->remove(del_key.data(), k_extent_key_max_length,
                                                        extent_key_compare, nullptr);
        if (rr == k_fs_err_not_found)
        {
            return k_fs_ok;
        }
        if (rr != k_fs_ok)
        {
            return rr;
        }
    }
}

std::int32_t extent_map::truncate_overflow(
    std::uint32_t file_id, std::uint8_t fork_type, std::uint32_t keep_blocks,
    bool (*on_free)(std::uint32_t start_abn, std::uint32_t block_count, void* ctx), void* ctx)
{
    if (m_overflow_tree == nullptr)
    {
        return k_fs_ok;
    }

    // Phase 1: if an overflow record starts strictly before keep_blocks and extends past
    // keep_blocks, trim its tail extents and update the record in place.
    {
        std::uint32_t node_num = 0;
        std::uint16_t rec_index = 0;
        bool found = false;
        std::uint32_t rec_start = 0;
        const std::int32_t lr = lookup_overflow_record(file_id, fork_type, keep_blocks, node_num,
                                                       rec_index, found, rec_start);
        if (lr != k_fs_ok && lr != k_fs_err_not_found)
        {
            return lr;
        }
        if (lr == k_fs_ok && found && rec_start < keep_blocks)
        {
            const std::int32_t rn = m_overflow_tree->read_node(node_num);
            if (rn != k_fs_ok)
            {
                return rn;
            }
            std::uint16_t data_len = 0;
            const std::uint8_t* data = m_overflow_tree->record_data(rec_index, data_len);
            if (data == nullptr || data_len < k_extent_overflow_record_size)
            {
                return k_fs_err_corrupt;
            }

            std::array<extent, 8> exts{};
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                exts[i] = decode_extent_descriptor(data + i * 8);
            }

            std::uint32_t logical = rec_start;
            bool modified = false;
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                if (exts[i].block_count == 0)
                {
                    break;
                }
                if (logical >= keep_blocks)
                {
                    if (on_free != nullptr &&
                        !on_free(exts[i].start_block, exts[i].block_count, ctx))
                    {
                        return k_fs_err_io;
                    }
                    exts[i] = {};
                    modified = true;
                }
                else if (logical + exts[i].block_count > keep_blocks)
                {
                    const std::uint32_t keep = keep_blocks - logical;
                    const std::uint32_t drop = exts[i].block_count - keep;
                    if (on_free != nullptr && !on_free(exts[i].start_block + keep, drop, ctx))
                    {
                        return k_fs_err_io;
                    }
                    exts[i].block_count = keep;
                    logical = keep_blocks;
                    modified = true;
                }
                else
                {
                    logical += exts[i].block_count;
                }
            }

            if (modified)
            {
                std::array<std::uint8_t, k_extent_overflow_record_size> rec_buf{};
                for (std::uint32_t i = 0; i < 8; ++i)
                {
                    encode_extent_descriptor(rec_buf.data() + i * 8, exts[i]);
                }
                std::array<std::uint8_t, k_extent_key_max_length> rec_key{};
                encode_extent_key(fork_type, file_id, rec_start, rec_key.data(),
                                  static_cast<std::uint16_t>(rec_key.size()));
                const std::int32_t rep = m_overflow_tree->replace_record_data(
                    rec_key.data(), k_extent_key_max_length, rec_buf.data(),
                    k_extent_overflow_record_size, extent_key_compare, nullptr);
                if (rep != k_fs_ok)
                {
                    return rep;
                }
            }
        }
    }

    // Phase 2: reclaim and delete all overflow records for (file_id, fork_type) with
    // start_block >= keep_blocks.
    for (;;)
    {
        std::array<std::uint8_t, k_extent_key_max_length> probe{};
        encode_extent_key(fork_type, file_id, keep_blocks, probe.data(),
                          static_cast<std::uint16_t>(probe.size()));

        std::uint32_t node_num = 0;
        std::uint16_t rec_index = 0;
        bool found = false;
        const std::int32_t sr =
            m_overflow_tree->search(probe.data(), k_extent_key_max_length, extent_key_compare,
                                    nullptr, node_num, rec_index, found);
        if (sr != k_fs_ok)
        {
            return sr;
        }
        if (node_num == 0)
        {
            return k_fs_ok;
        }

        const std::int32_t rn = m_overflow_tree->read_node(node_num);
        if (rn != k_fs_ok)
        {
            return rn;
        }

        const std::uint16_t nrecs = m_overflow_tree->current_node_record_count();
        if (!found && rec_index >= nrecs)
        {
            if (nrecs == 0)
            {
                return k_fs_ok;
            }
            rec_index = static_cast<std::uint16_t>(nrecs - 1);
            const std::int32_t nx = m_overflow_tree->next_record(node_num, rec_index);
            if (nx == k_fs_err_not_found)
            {
                return k_fs_ok;
            }
            if (nx != k_fs_ok)
            {
                return nx;
            }
        }

        std::uint16_t key_len = 0;
        const std::uint8_t* rk = m_overflow_tree->record_key(rec_index, key_len);
        if (rk == nullptr || key_len < k_extent_key_max_length || rk[0] != fork_type ||
            load_be32(rk + 2) != file_id || load_be32(rk + 6) < keep_blocks)
        {
            return k_fs_ok;
        }

        std::array<std::uint8_t, k_extent_key_max_length> del_key{};
        std::memcpy(del_key.data(), rk, k_extent_key_max_length);

        std::uint16_t data_len = 0;
        const std::uint8_t* data = m_overflow_tree->record_data(rec_index, data_len);
        if (data == nullptr || data_len < k_extent_overflow_record_size)
        {
            return k_fs_err_corrupt;
        }
        std::array<extent, 8> exts{};
        for (std::uint32_t i = 0; i < 8; ++i)
        {
            exts[i] = decode_extent_descriptor(data + i * 8);
        }
        for (std::uint32_t i = 0; i < 8; ++i)
        {
            if (exts[i].block_count == 0)
            {
                break;
            }
            if (on_free != nullptr && !on_free(exts[i].start_block, exts[i].block_count, ctx))
            {
                return k_fs_err_io;
            }
        }

        const std::int32_t rr = m_overflow_tree->remove(del_key.data(), k_extent_key_max_length,
                                                        extent_key_compare, nullptr);
        if (rr == k_fs_err_not_found)
        {
            return k_fs_ok;
        }
        if (rr != k_fs_ok)
        {
            return rr;
        }
    }
}

std::int32_t extent_map::add_bad_block_extent(std::uint32_t start_abn, std::uint32_t block_count)
{
    if (m_overflow_tree == nullptr || block_count == 0)
    {
        return k_fs_err_invalid;
    }

    // Sparse identity: key.start_block matches physical start (TN1150 bad-block file).
    std::array<std::uint8_t, k_extent_overflow_record_size> rec{};
    std::memset(rec.data(), 0, rec.size());
    extent neu{};
    neu.start_block = start_abn;
    neu.block_count = block_count;
    encode_extent_descriptor(rec.data(), neu);

    std::array<std::uint8_t, k_extent_key_max_length> key{};
    encode_extent_key(k_fork_type_data, k_cn_bad_block_file, start_abn, key.data(),
                      static_cast<std::uint16_t>(key.size()));

    // Replace if the same physical range was already spared.
    std::uint32_t node_num = 0;
    std::uint16_t rec_index = 0;
    bool found = false;
    const std::int32_t sr =
        m_overflow_tree->search(key.data(), k_extent_key_max_length, extent_key_compare, nullptr,
                                node_num, rec_index, found);
    if (sr != k_fs_ok)
    {
        return sr;
    }
    if (found)
    {
        return m_overflow_tree->replace_record_data(key.data(), k_extent_key_max_length, rec.data(),
                                                    k_extent_overflow_record_size,
                                                    extent_key_compare, nullptr);
    }
    return m_overflow_tree->insert(key.data(), k_extent_key_max_length, rec.data(),
                                   k_extent_overflow_record_size, extent_key_compare, nullptr);
}

std::uint16_t extent_map::encode_extent_key(std::uint8_t fork_type, std::uint32_t file_id,
                                            std::uint32_t start_block, std::uint8_t* out,
                                            std::uint16_t out_max)
{
    if (out == nullptr || out_max < k_extent_key_max_length)
    {
        return 0;
    }
    out[0] = fork_type;
    out[1] = 0;
    store_be32(out + 2, file_id);
    store_be32(out + 6, start_block);
    return k_extent_key_max_length;
}

int extent_map::extent_key_compare(const std::uint8_t* a, std::uint16_t a_len,
                                   const std::uint8_t* b, std::uint16_t b_len, void* /*ctx*/)
{
    if (a == nullptr || b == nullptr || a_len < k_extent_key_max_length ||
        b_len < k_extent_key_max_length)
    {
        if (a_len < b_len)
        {
            return -1;
        }
        if (a_len > b_len)
        {
            return 1;
        }
        return 0;
    }

    if (a[0] != b[0])
    {
        return (a[0] < b[0]) ? -1 : 1;
    }
    const std::uint32_t a_id = load_be32(a + 2);
    const std::uint32_t b_id = load_be32(b + 2);
    if (a_id != b_id)
    {
        return (a_id < b_id) ? -1 : 1;
    }
    const std::uint32_t a_start = load_be32(a + 6);
    const std::uint32_t b_start = load_be32(b + 6);
    if (a_start != b_start)
    {
        return (a_start < b_start) ? -1 : 1;
    }
    return 0;
}

std::int32_t extent_map::lookup_overflow_record(std::uint32_t file_id, std::uint8_t fork_type,
                                                std::uint32_t logical_block,
                                                std::uint32_t& node_num, std::uint16_t& rec_index,
                                                bool& found, std::uint32_t& rec_start_block)
{
    found = false;
    rec_start_block = 0;
    if (m_overflow_tree == nullptr)
    {
        return k_fs_err_invalid;
    }

    std::array<std::uint8_t, k_extent_key_max_length> key{};
    encode_extent_key(fork_type, file_id, logical_block, key.data(),
                      static_cast<std::uint16_t>(key.size()));

    const std::int32_t sr =
        m_overflow_tree->search(key.data(), k_extent_key_max_length, extent_key_compare, nullptr,
                                node_num, rec_index, found);
    if (sr != k_fs_ok)
    {
        return sr;
    }

    if (found)
    {
        rec_start_block = logical_block;
        return k_fs_ok;
    }

    // Insertion point: predecessor must cover this logical block. If the
    // search landed at record 0 of this leaf, the predecessor (if any) is
    // the last record of the PREVIOUS leaf in the f_link/b_link chain, not
    // "no predecessor" -- a tree with more than one leaf node makes this
    // reachable for any file whose overflow record isn't the very first
    // key in the whole tree.
    std::int32_t rn = m_overflow_tree->read_node(node_num);
    if (rn != k_fs_ok)
    {
        return rn;
    }

    std::uint16_t pred = 0;
    if (rec_index == 0)
    {
        const std::uint32_t prev_node = m_overflow_tree->current_node_b_link();
        if (prev_node == 0)
        {
            return k_fs_err_not_found;
        }
        rn = m_overflow_tree->read_node(prev_node);
        if (rn != k_fs_ok)
        {
            return rn;
        }
        const std::uint16_t prev_count = m_overflow_tree->current_node_record_count();
        if (prev_count == 0)
        {
            return k_fs_err_not_found;
        }
        node_num = prev_node;
        pred = static_cast<std::uint16_t>(prev_count - 1);
    }
    else
    {
        pred = static_cast<std::uint16_t>(rec_index - 1);
    }

    std::uint16_t key_len = 0;
    const std::uint8_t* pred_key = m_overflow_tree->record_key(pred, key_len);
    if (pred_key == nullptr || key_len < k_extent_key_max_length)
    {
        return k_fs_err_corrupt;
    }
    if (pred_key[0] != fork_type || load_be32(pred_key + 2) != file_id)
    {
        return k_fs_err_not_found;
    }

    rec_start_block = load_be32(pred_key + 6);
    if (rec_start_block > logical_block)
    {
        return k_fs_err_not_found;
    }

    rec_index = pred;
    found = true;
    return k_fs_ok;
}

std::int32_t extent_map::append_overflow(fork_data& fork, std::uint32_t file_id,
                                         std::uint8_t fork_type, std::uint32_t start_abn,
                                         std::uint32_t block_count)
{
    if (m_overflow_tree == nullptr)
    {
        return k_fs_err_no_space;
    }

    const std::uint32_t logical_start = fork.total_blocks;

    // Prefer extending the last overflow record for this file.
    std::uint32_t node_num = 0;
    std::uint16_t rec_index = 0;
    bool found = false;
    std::uint32_t rec_start = 0;
    const std::int32_t lk =
        lookup_overflow_record(file_id, fork_type, logical_start > 0 ? logical_start - 1 : 0,
                               node_num, rec_index, found, rec_start);

    std::array<std::uint8_t, k_extent_overflow_record_size> rec{};
    if (lk == k_fs_ok && found && logical_start >= rec_start)
    {
        const std::int32_t rn = m_overflow_tree->read_node(node_num);
        if (rn != k_fs_ok)
        {
            return rn;
        }
        std::uint16_t data_len = 0;
        const std::uint8_t* data = m_overflow_tree->record_data(rec_index, data_len);
        if (data == nullptr || data_len < k_extent_overflow_record_size)
        {
            return k_fs_err_corrupt;
        }
        std::memcpy(rec.data(), data, k_extent_overflow_record_size);

        std::int32_t last = -1;
        std::uint32_t covered = 0;
        for (std::uint32_t i = 0; i < 8; ++i)
        {
            const extent e = decode_extent_descriptor(rec.data() + i * 8);
            if (e.block_count == 0)
            {
                break;
            }
            covered += e.block_count;
            last = static_cast<std::int32_t>(i);
        }

        if (rec_start + covered == logical_start)
        {
            if (last >= 0)
            {
                extent prev = decode_extent_descriptor(rec.data() + last * 8);
                if (prev.start_block + prev.block_count == start_abn)
                {
                    prev.block_count += block_count;
                    encode_extent_descriptor(rec.data() + last * 8, prev);
                    std::array<std::uint8_t, k_extent_key_max_length> key{};
                    encode_extent_key(fork_type, file_id, rec_start, key.data(),
                                      static_cast<std::uint16_t>(key.size()));
                    const std::int32_t rr = m_overflow_tree->replace_record_data(
                        key.data(), k_extent_key_max_length, rec.data(),
                        k_extent_overflow_record_size, extent_key_compare, nullptr);
                    if (rr != k_fs_ok)
                    {
                        return rr;
                    }
                    fork.total_blocks += block_count;
                    return k_fs_ok;
                }
            }
            if (last + 1 < 8)
            {
                const std::uint32_t slot = static_cast<std::uint32_t>(last + 1);
                extent neu{};
                neu.start_block = start_abn;
                neu.block_count = block_count;
                encode_extent_descriptor(rec.data() + slot * 8, neu);
                std::array<std::uint8_t, k_extent_key_max_length> key{};
                encode_extent_key(fork_type, file_id, rec_start, key.data(),
                                  static_cast<std::uint16_t>(key.size()));
                const std::int32_t rr = m_overflow_tree->replace_record_data(
                    key.data(), k_extent_key_max_length, rec.data(), k_extent_overflow_record_size,
                    extent_key_compare, nullptr);
                if (rr != k_fs_ok)
                {
                    return rr;
                }
                fork.total_blocks += block_count;
                return k_fs_ok;
            }
        }
    }

    // New overflow record keyed at the first logical block it describes.
    std::memset(rec.data(), 0, rec.size());
    extent neu{};
    neu.start_block = start_abn;
    neu.block_count = block_count;
    encode_extent_descriptor(rec.data(), neu);

    std::array<std::uint8_t, k_extent_key_max_length> key{};
    encode_extent_key(fork_type, file_id, logical_start, key.data(),
                      static_cast<std::uint16_t>(key.size()));
    const std::int32_t ir =
        m_overflow_tree->insert(key.data(), k_extent_key_max_length, rec.data(),
                                k_extent_overflow_record_size, extent_key_compare, nullptr);
    if (ir != k_fs_ok)
    {
        return ir;
    }
    fork.total_blocks += block_count;
    return k_fs_ok;
}

} // namespace atlas::hfsplus
