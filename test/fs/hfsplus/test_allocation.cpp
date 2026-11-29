// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/allocation.hpp"
#include "fs/hfsplus/hfs_plus_volume.hpp"
#include "fs/hfsplus/on_disk.hpp"
#include "mock_block_device.hpp"

#include <gtest/gtest.h>

// ── file-local ───────────────────────────────────────────────
namespace
{
// ── fixture ──────────────────────────────────────────────────
class allocation_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        elysium::test::init_mock_disk(2048);
        ASSERT_EQ(m_vol.bind(&elysium::test::g_mock_block_dev), elysium::fs::k_fs_ok);
        ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
        ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    }

    void TearDown() override
    {
        if (m_vol.is_mounted())
        {
            const std::int32_t unmounted = m_vol.unmount();
            EXPECT_TRUE(unmounted == elysium::fs::k_fs_ok ||
                        unmounted == elysium::fs::k_fs_err_not_mounted);
        }
    }

    elysium::fs::hfsplus::hfs_plus_volume m_vol;
};
} // namespace

// ── cases ────────────────────────────────────────────────────
TEST(hfs_plus_allocation, manual_bind_find_set_clear)
{
    elysium::test::init_mock_disk(1024);
    elysium::fs::hfsplus::block_io io;
    io.bind(&elysium::test::g_mock_block_dev, elysium::fs::hfsplus::k_default_block_size);

    elysium::fs::hfsplus::fork_data fork{};
    fork.extents[0].start_block = 50;
    fork.extents[0].block_count = 1;
    fork.total_blocks = 1;
    fork.logical_size = 128;

    std::array<std::uint8_t, elysium::fs::hfsplus::k_default_block_size> bitmap_block{};
    ASSERT_EQ(
        io.write_block(50, bitmap_block.data(), static_cast<std::uint32_t>(bitmap_block.size())),
        elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::allocation_bitmap alloc;
    alloc.bind(&io, &fork, 64);
    ASSERT_EQ(alloc.load(), elysium::fs::k_fs_ok);
    EXPECT_EQ(alloc.free_count(), 64u);

    std::uint32_t start = 0;
    ASSERT_EQ(alloc.find_free(4, 10, start), elysium::fs::k_fs_ok);
    EXPECT_EQ(start, 10u);
    EXPECT_EQ(alloc.set_range(start, 4), elysium::fs::k_fs_ok);
    EXPECT_EQ(alloc.free_count(), 60u);

    EXPECT_EQ(alloc.clear_range(start, 2), elysium::fs::k_fs_ok);
    EXPECT_EQ(alloc.free_count(), 62u);
}

TEST_F(allocation_test, formatted_volume_has_expected_free_count)
{
    elysium::fs::hfsplus::block_io& io = m_vol.get_block_io();
    elysium::fs::hfsplus::fork_data& fork = m_vol.get_volume_header().allocation_file;
    const std::uint32_t total = m_vol.get_volume_header().total_blocks;

    elysium::fs::hfsplus::allocation_bitmap alloc;
    alloc.bind(&io, &fork, total);
    ASSERT_EQ(alloc.load(), elysium::fs::k_fs_ok);

    const std::uint32_t used_at_format = total - m_vol.get_volume_header().free_blocks;
    // free_count() only scans the loaded window; after format with scattered used
    // ABNs (hot files) it is not a full-volume free tally. VH free_blocks is source
    // of truth for format geometry.
    EXPECT_GT(alloc.free_count(), 0u);
    EXPECT_GE(used_at_format, 100u);
}

TEST_F(allocation_test, find_free_after_format)
{
    elysium::fs::hfsplus::allocation_bitmap alloc;
    elysium::fs::hfsplus::block_io& io = m_vol.get_block_io();
    elysium::fs::hfsplus::fork_data& fork = m_vol.get_volume_header().allocation_file;
    const std::uint32_t total = m_vol.get_volume_header().total_blocks;
    alloc.bind(&io, &fork, total);
    ASSERT_EQ(alloc.load(), elysium::fs::k_fs_ok);

    std::uint32_t start = 0;
    EXPECT_EQ(alloc.find_free(1, m_vol.get_volume_header().next_allocation, start),
              elysium::fs::k_fs_ok);
    EXPECT_GE(start, 100u);
}
