// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/block_io.hpp"
#include "atlas/hfsplus/extents.hpp"
#include "atlas/hfsplus/hfs_plus_volume.hpp"
#include "atlas/hfsplus/on_disk.hpp"
#include "hfsplus_test_disk.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

// ── file-local ───────────────────────────────────────────────
namespace
{
// ── fixture ──────────────────────────────────────────────────
class extents_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        atlas::hfsplus::test_support::init_test_disk(2048);
        m_io.bind(&atlas::hfsplus::test_support::g_test_disk, atlas::hfsplus::k_default_block_size,
                  0, &atlas::hfsplus::test_support::g_test_arena);
    }

    atlas::hfsplus::block_io m_io;
};

atlas::hfsplus::fork_data make_two_extent_fork()
{
    atlas::hfsplus::fork_data fork{};
    fork.extents[0].start_block = 10;
    fork.extents[0].block_count = 2;
    fork.extents[1].start_block = 20;
    fork.extents[1].block_count = 3;
    fork.total_blocks = 5;
    fork.logical_size = static_cast<std::uint64_t>(5) * atlas::hfsplus::k_default_block_size;
    fork.clump_size = atlas::hfsplus::k_default_block_size;
    return fork;
}
} // namespace

// ── cases ────────────────────────────────────────────────────
TEST(hfs_plus_extents, resolve_first_and_second_extent)
{
    const atlas::hfsplus::fork_data fork = make_two_extent_fork();

    std::uint32_t abn = 0;
    EXPECT_EQ(atlas::hfsplus::extent_map::resolve(fork, 0, abn), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(abn, 10u);
    EXPECT_EQ(atlas::hfsplus::extent_map::resolve(fork, 1, abn), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(abn, 11u);
    EXPECT_EQ(atlas::hfsplus::extent_map::resolve(fork, 2, abn), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(abn, 20u);
    EXPECT_EQ(atlas::hfsplus::extent_map::resolve(fork, 4, abn), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(abn, 22u);
    EXPECT_EQ(atlas::hfsplus::extent_map::resolve(fork, 5, abn), atlas::hfsplus::k_fs_err_invalid);
}

TEST_F(extents_test, read_write_fork_across_extent_boundary)
{
    atlas::hfsplus::fork_data fork = make_two_extent_fork();

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size * 2> block_a{};
    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size * 3> block_b{};
    block_a.fill(0xAA);
    block_b.fill(0xBB);

    ASSERT_EQ(m_io.write_block(fork.extents[0].start_block, block_a.data(),
                               static_cast<std::uint32_t>(block_a.size())),
              atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(m_io.write_block(fork.extents[1].start_block, block_b.data(),
                               static_cast<std::uint32_t>(block_b.size())),
              atlas::hfsplus::k_fs_ok);

    const std::uint64_t cross_offset = static_cast<std::uint64_t>(fork.extents[0].block_count) *
                                           atlas::hfsplus::k_default_block_size -
                                       16;
    std::array<std::uint8_t, 32> out{};
    ASSERT_EQ(atlas::hfsplus::extent_map::read_fork(m_io, fork, cross_offset, out.data(),
                                                    static_cast<std::uint32_t>(out.size())),
              atlas::hfsplus::k_fs_ok);
    for (std::uint32_t i = 0; i < 16; ++i)
    {
        EXPECT_EQ(out[i], 0xAA);
    }
    for (std::uint32_t i = 16; i < 32; ++i)
    {
        EXPECT_EQ(out[i], 0xBB);
    }

    const std::array<std::uint8_t, 8> patch = {1, 2, 3, 4, 5, 6, 7, 8};
    ASSERT_EQ(atlas::hfsplus::extent_map::write_fork(m_io, fork, cross_offset + 12, patch.data(),
                                                     static_cast<std::uint32_t>(patch.size())),
              atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, 8> verify{};
    ASSERT_EQ(atlas::hfsplus::extent_map::read_fork(m_io, fork, cross_offset + 12, verify.data(),
                                                    static_cast<std::uint32_t>(verify.size())),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(verify.data(), patch.data(), patch.size()), 0);
}

TEST(hfs_plus_extents, append_extent_adds_slot)
{
    // A non-contiguous append takes the next free extent slot.
    atlas::hfsplus::fork_data fork{};
    fork.extents[0].start_block = 5;
    fork.extents[0].block_count = 1;
    fork.total_blocks = 1;

    EXPECT_EQ(atlas::hfsplus::extent_map::append_extent(fork, 9, 2), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(fork.extents[0].block_count, 1u);
    EXPECT_EQ(fork.extents[1].start_block, 9u);
    EXPECT_EQ(fork.extents[1].block_count, 2u);
    EXPECT_EQ(fork.total_blocks, 3u);
}

TEST(hfs_plus_extents, append_extent_coalesces_contiguous_growth)
{
    // Sequential growth must extend the last extent instead of burning a slot;
    // a fork only has 8 inline extents.
    atlas::hfsplus::fork_data fork{};
    fork.extents[0].start_block = 5;
    fork.extents[0].block_count = 1;
    fork.total_blocks = 1;

    EXPECT_EQ(atlas::hfsplus::extent_map::append_extent(fork, 6, 2), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(fork.extents[0].start_block, 5u);
    EXPECT_EQ(fork.extents[0].block_count, 3u);
    EXPECT_EQ(fork.extents[1].block_count, 0u);
    EXPECT_EQ(fork.total_blocks, 3u);
}

TEST(hfs_plus_extents, append_extent_rejects_when_all_slots_used)
{
    atlas::hfsplus::fork_data fork{};
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        fork.extents[i].start_block = 10 + i * 4;
        fork.extents[i].block_count = 1;
    }
    fork.total_blocks = 8;

    EXPECT_EQ(atlas::hfsplus::extent_map::append_extent(fork, 200, 1),
              atlas::hfsplus::k_fs_err_no_space);
}

TEST_F(extents_test, overflow_append_resolve_read_write_and_remove)
{
    // Use a real formatted volume so the extents B-tree exists.
    atlas::hfsplus::hfs_plus_volume vol;
    ASSERT_EQ(vol.bind(&atlas::hfsplus::test_support::g_test_disk,
                       &atlas::hfsplus::test_support::g_test_arena),
              atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(vol.format(), atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(vol.mount(), atlas::hfsplus::k_fs_ok);

    atlas::hfsplus::fork_data fork{};
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        fork.extents[i].start_block = 100 + i * 3;
        fork.extents[i].block_count = 1;
    }
    fork.total_blocks = 8;
    fork.clump_size = atlas::hfsplus::k_default_block_size;

    constexpr std::uint32_t k_file_id = 42;
    atlas::hfsplus::extent_map& emap = vol.get_extent_map();

    // Ninth non-contiguous extent goes to the overflow tree.
    ASSERT_EQ(emap.append_extent_for_file(fork, k_file_id, atlas::hfsplus::k_fork_type_data, 80, 2),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(fork.total_blocks, 10u);
    // Inline slots unchanged.
    EXPECT_EQ(fork.extents[7].start_block, 100u + 7u * 3u);

    std::uint32_t abn = 0;
    ASSERT_EQ(emap.resolve_fork(fork, k_file_id, atlas::hfsplus::k_fork_type_data, 8, abn),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(abn, 80u);
    ASSERT_EQ(emap.resolve_fork(fork, k_file_id, atlas::hfsplus::k_fork_type_data, 9, abn),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(abn, 81u);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> pat{};
    pat.fill(0x5A);
    ASSERT_EQ(m_io.write_block(80, pat.data(), static_cast<std::uint32_t>(pat.size())),
              atlas::hfsplus::k_fs_ok);
    pat.fill(0xA5);
    ASSERT_EQ(m_io.write_block(81, pat.data(), static_cast<std::uint32_t>(pat.size())),
              atlas::hfsplus::k_fs_ok);

    const std::uint64_t off = static_cast<std::uint64_t>(8) * atlas::hfsplus::k_default_block_size;
    std::array<std::uint8_t, 16> out{};
    ASSERT_EQ(emap.read_fork_data(m_io, fork, k_file_id, atlas::hfsplus::k_fork_type_data, off,
                                  out.data(), static_cast<std::uint32_t>(out.size())),
              atlas::hfsplus::k_fs_ok);
    for (std::uint8_t b : out)
    {
        EXPECT_EQ(b, 0x5A);
    }

    ASSERT_EQ(emap.remove_overflow_for_file(k_file_id, atlas::hfsplus::k_fork_type_data),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(emap.resolve_fork(fork, k_file_id, atlas::hfsplus::k_fork_type_data, 8, abn),
              atlas::hfsplus::k_fs_err_invalid);

    ASSERT_EQ(vol.unmount(), atlas::hfsplus::k_fs_ok);
}

TEST_F(extents_test, overflow_spills_into_second_record_for_same_file)
{
    // P3-3: the only overflow-extent test appends exactly one 9th extent,
    // filling one slot of one overflow record. No test ever fills an
    // overflow record's 8 extent slots and spills into a SECOND overflow
    // record for the SAME file -- exactly the pattern a heavily fragmented,
    // long-lived file (a real macOS-authored volume's interop scenario)
    // produces. Exercises append_overflow's "new record" path
    // (extents.cpp:612-624), multi-record resolve_fork/lookup_overflow_record,
    // and for_each_overflow_extent/remove_overflow_for_file spanning both records.
    atlas::hfsplus::hfs_plus_volume vol;
    ASSERT_EQ(vol.bind(&atlas::hfsplus::test_support::g_test_disk,
                       &atlas::hfsplus::test_support::g_test_arena),
              atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(vol.format(), atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(vol.mount(), atlas::hfsplus::k_fs_ok);

    atlas::hfsplus::fork_data fork{};
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        fork.extents[i].start_block = 100 + i * 3;
        fork.extents[i].block_count = 1;
    }
    fork.total_blocks = 8;
    fork.clump_size = atlas::hfsplus::k_default_block_size;

    constexpr std::uint32_t k_file_id = 77;
    atlas::hfsplus::extent_map& emap = vol.get_extent_map();

    // Fill all 8 slots of the first overflow record (logical blocks 8..15),
    // each a distinct non-contiguous single-block extent so none coalesce.
    for (std::uint32_t j = 0; j < 8; ++j)
    {
        ASSERT_EQ(emap.append_extent_for_file(fork, k_file_id, atlas::hfsplus::k_fork_type_data,
                                              200 + j * 3, 1),
                  atlas::hfsplus::k_fs_ok)
            << "j=" << j;
    }
    EXPECT_EQ(fork.total_blocks, 16u);

    // The 9th overflow extent (logical block 16) must spill into a genuinely
    // new second overflow record for this same file.
    ASSERT_EQ(
        emap.append_extent_for_file(fork, k_file_id, atlas::hfsplus::k_fork_type_data, 300, 2),
        atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(fork.total_blocks, 18u);

    // Every logical block across both overflow records must resolve
    // correctly.
    std::uint32_t abn = 0;
    for (std::uint32_t j = 0; j < 8; ++j)
    {
        ASSERT_EQ(emap.resolve_fork(fork, k_file_id, atlas::hfsplus::k_fork_type_data, 8 + j, abn),
                  atlas::hfsplus::k_fs_ok)
            << "j=" << j;
        EXPECT_EQ(abn, 200u + j * 3u);
    }
    ASSERT_EQ(emap.resolve_fork(fork, k_file_id, atlas::hfsplus::k_fork_type_data, 16, abn),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(abn, 300u);
    ASSERT_EQ(emap.resolve_fork(fork, k_file_id, atlas::hfsplus::k_fork_type_data, 17, abn),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(abn, 301u);

    // for_each_overflow_extent must visit all 9 overflow extents across both
    // records.
    struct visit_ctx
    {
        std::uint32_t count = 0;
        std::uint32_t total_blocks = 0;
    } visit;
    ASSERT_EQ(emap.for_each_overflow_extent(
                  k_file_id, atlas::hfsplus::k_fork_type_data,
                  [](std::uint32_t, std::uint32_t block_count, void* ctx)
                  {
                      visit_ctx* v = static_cast<visit_ctx*>(ctx);
                      ++v->count;
                      v->total_blocks += block_count;
                      return true;
                  },
                  &visit),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(visit.count, 9u);
    EXPECT_EQ(visit.total_blocks, 10u); // 8 x 1-block + 1 x 2-block

    // Removal must clean up both records.
    ASSERT_EQ(emap.remove_overflow_for_file(k_file_id, atlas::hfsplus::k_fork_type_data),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(emap.resolve_fork(fork, k_file_id, atlas::hfsplus::k_fork_type_data, 8, abn),
              atlas::hfsplus::k_fs_err_invalid);
    EXPECT_EQ(emap.resolve_fork(fork, k_file_id, atlas::hfsplus::k_fork_type_data, 16, abn),
              atlas::hfsplus::k_fs_err_invalid);

    ASSERT_EQ(vol.unmount(), atlas::hfsplus::k_fs_ok);
}

TEST_F(extents_test, overflow_tree_grows_beyond_single_leaf_node)
{
    // The extents-overflow B-tree's split path (BTree::split_leaf/split_index)
    // was previously only exercised indirectly by the catalog tree's tests;
    // drive the extents overflow tree itself past a single 4096-byte leaf's
    // record capacity and confirm it grows (depth increases / multiple leaf
    // nodes) instead of silently failing or corrupting existing records.
    atlas::hfsplus::hfs_plus_volume vol;
    ASSERT_EQ(vol.bind(&atlas::hfsplus::test_support::g_test_disk,
                       &atlas::hfsplus::test_support::g_test_arena),
              atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(vol.format(), atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(vol.mount(), atlas::hfsplus::k_fs_ok);

    atlas::hfsplus::extent_map& emap = vol.get_extent_map();

    atlas::hfsplus::bt_header before{};
    ASSERT_EQ(vol.extents_tree().read_header(before), atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(before.leaf_records, 0u);

    // 200 distinct files, each pushed one non-contiguous extent past its 8
    // inline slots -- comfortably more than the ~50 records a single
    // 4096-byte leaf node can hold, forcing at least one split.
    constexpr std::uint32_t k_file_count = 200;
    for (std::uint32_t file_id = 1000; file_id < 1000 + k_file_count; ++file_id)
    {
        atlas::hfsplus::fork_data fork{};
        for (std::uint32_t i = 0; i < 8; ++i)
        {
            fork.extents[i].start_block = file_id * 100 + i * 3;
            fork.extents[i].block_count = 1;
        }
        fork.total_blocks = 8;
        fork.clump_size = atlas::hfsplus::k_default_block_size;

        ASSERT_EQ(emap.append_extent_for_file(fork, file_id, atlas::hfsplus::k_fork_type_data,
                                              file_id * 100 + 80, 2),
                  atlas::hfsplus::k_fs_ok)
            << "fileId=" << file_id;
        EXPECT_EQ(fork.total_blocks, 10u);
    }

    atlas::hfsplus::bt_header after{};
    ASSERT_EQ(vol.extents_tree().read_header(after), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(after.leaf_records, k_file_count);
    EXPECT_GT(after.depth, before.depth);
    EXPECT_GT(after.total_nodes, 1u);

    // Every file's overflow extent must still resolve correctly after the
    // tree has split multiple times.
    for (std::uint32_t file_id = 1000; file_id < 1000 + k_file_count; ++file_id)
    {
        atlas::hfsplus::fork_data fork{};
        for (std::uint32_t i = 0; i < 8; ++i)
        {
            fork.extents[i].start_block = file_id * 100 + i * 3;
            fork.extents[i].block_count = 1;
        }
        fork.total_blocks = 10;

        std::uint32_t abn = 0;
        ASSERT_EQ(emap.resolve_fork(fork, file_id, atlas::hfsplus::k_fork_type_data, 8, abn),
                  atlas::hfsplus::k_fs_ok)
            << "fileId=" << file_id;
        EXPECT_EQ(abn, file_id * 100 + 80);
        ASSERT_EQ(emap.resolve_fork(fork, file_id, atlas::hfsplus::k_fork_type_data, 9, abn),
                  atlas::hfsplus::k_fs_ok);
        EXPECT_EQ(abn, file_id * 100 + 81);
    }

    ASSERT_EQ(vol.unmount(), atlas::hfsplus::k_fs_ok);
}

TEST(hfs_plus_extents, resolve_rejects_wrapping_start_block)
{
    // Hostile extent: start_block near UINT32_MAX so start+remaining wraps to a
    // low ABN (e.g. the volume header). Must return corrupt, not a wrapped ABN.
    atlas::hfsplus::fork_data fork{};
    fork.extents[0].start_block = 0xFFFFFFF0u;
    fork.extents[0].block_count = 32u;
    fork.total_blocks = 32u;

    std::uint32_t abn = 0;
    EXPECT_EQ(atlas::hfsplus::extent_map::resolve(fork, 0, abn), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(abn, 0xFFFFFFF0u);
    EXPECT_EQ(atlas::hfsplus::extent_map::resolve(fork, 16, abn), atlas::hfsplus::k_fs_err_corrupt);
}
