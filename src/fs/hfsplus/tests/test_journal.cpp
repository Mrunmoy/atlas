// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/block_io.hpp"
#include "atlas/hfsplus/hfs_plus_volume.hpp"
#include "atlas/hfsplus/journal.hpp"
#include "atlas/hfsplus/on_disk.hpp"
#include "hfsplus_test_disk.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstring>

// ── file-local ───────────────────────────────────────────────
namespace
{
constexpr std::uint32_t k_info_abn = 100;
constexpr std::uint32_t k_journal_start_abn = 101;
constexpr std::uint32_t k_journal_block_count = 16;
constexpr std::uint32_t k_target_abn = 50;

// ── fixture ──────────────────────────────────────────────────
class journal_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        atlas::hfsplus::test_support::init_test_disk(2048);
        m_io.bind(&atlas::hfsplus::test_support::g_test_disk, atlas::hfsplus::k_default_block_size,
                  0, &atlas::hfsplus::test_support::g_test_arena);
        m_journal.bind(&m_io, k_info_abn, m_staging.data(), k_journal_start_abn,
                       k_journal_block_count);
    }

    atlas::hfsplus::block_io m_io;
    atlas::hfsplus::journal m_journal;
    std::array<std::uint8_t, atlas::hfsplus::k_journal_staging_size> m_staging{};
};
} // namespace

// ── cases ────────────────────────────────────────────────────
TEST_F(journal_test, begin_log_block_commit_round_trip)
{
    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> original{};
    original.fill(0x11);
    ASSERT_EQ(m_io.write_block(k_target_abn, original.data(),
                               static_cast<std::uint32_t>(original.size())),
              atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> updated{};
    updated.fill(0x22);

    ASSERT_EQ(m_journal.begin(), atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(m_journal.log_block(k_target_abn, updated.data(),
                                  static_cast<std::uint32_t>(updated.size())),
              atlas::hfsplus::k_fs_ok);

    // Home block must stay unchanged until commit publishes + applies.
    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> still_original{};
    ASSERT_EQ(m_io.read_block(k_target_abn, still_original.data(),
                              static_cast<std::uint32_t>(still_original.size())),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(still_original.data(), original.data(), original.size()), 0);

    bool found = false;
    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> logged{};
    ASSERT_EQ(m_journal.read_logged_block(k_target_abn, logged.data(), found),
              atlas::hfsplus::k_fs_ok);
    EXPECT_TRUE(found);
    EXPECT_EQ(std::memcmp(logged.data(), updated.data(), updated.size()), 0);

    ASSERT_EQ(m_journal.commit(), atlas::hfsplus::k_fs_ok);
    EXPECT_FALSE(m_journal.dirty());

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> read_back{};
    ASSERT_EQ(m_io.read_block(k_target_abn, read_back.data(),
                              static_cast<std::uint32_t>(read_back.size())),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(read_back.data(), updated.data(), updated.size()), 0);
}

TEST_F(journal_test, inject_fail_leaves_dirty_and_replay_restores)
{
    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> original{};
    original.fill(0xAA);
    ASSERT_EQ(m_io.write_block(k_target_abn, original.data(),
                               static_cast<std::uint32_t>(original.size())),
              atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> updated{};
    updated.fill(0xBB);

    ASSERT_EQ(m_journal.begin(), atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(m_journal.log_block(k_target_abn, updated.data(),
                                  static_cast<std::uint32_t>(updated.size())),
              atlas::hfsplus::k_fs_ok);
    m_journal.set_inject_fail_after_journal_write(true);
    EXPECT_EQ(m_journal.commit(), atlas::hfsplus::k_fs_err_io);
    EXPECT_TRUE(m_journal.dirty());

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> still_original{};
    ASSERT_EQ(m_io.read_block(k_target_abn, still_original.data(),
                              static_cast<std::uint32_t>(still_original.size())),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(still_original.data(), original.data(), original.size()), 0);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> cleared{};
    cleared.fill(0);
    ASSERT_EQ(
        m_io.write_block(k_target_abn, cleared.data(), static_cast<std::uint32_t>(cleared.size())),
        atlas::hfsplus::k_fs_ok);

    m_journal.set_inject_fail_after_journal_write(false);
    ASSERT_EQ(m_journal.replay(), atlas::hfsplus::k_fs_ok);
    EXPECT_FALSE(m_journal.dirty());

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> restored{};
    ASSERT_EQ(
        m_io.read_block(k_target_abn, restored.data(), static_cast<std::uint32_t>(restored.size())),
        atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(restored.data(), updated.data(), updated.size()), 0);
}

TEST_F(journal_test, replay_noop_when_clean)
{
    EXPECT_EQ(m_journal.replay(), atlas::hfsplus::k_fs_ok);
    EXPECT_FALSE(m_journal.dirty());
}

TEST_F(journal_test, replay_drops_dirty_without_valid_header)
{
    // Simulate dirty=1 with no JNL2 transaction header in the journal area
    // (legacy crash window; commit now writes the journal header before dirty).
    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> info{};
    atlas::hfsplus::store_be32(info.data() + atlas::hfsplus::k_journal_info_magic_offset,
                               atlas::hfsplus::k_journal_magic);
    atlas::hfsplus::store_be32(info.data() + atlas::hfsplus::k_journal_info_flags_offset,
                               atlas::hfsplus::k_journal_info_dirty);
    ASSERT_EQ(m_io.write_block(k_info_abn, info.data(), static_cast<std::uint32_t>(info.size())),
              atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> empty{};
    ASSERT_EQ(m_io.write_block(k_journal_start_abn, empty.data(),
                               static_cast<std::uint32_t>(empty.size())),
              atlas::hfsplus::k_fs_ok);

    ASSERT_EQ(m_journal.replay(), atlas::hfsplus::k_fs_ok);
    EXPECT_FALSE(m_journal.dirty());
    EXPECT_TRUE(m_journal.enabled());
}

TEST_F(journal_test, replay_disables_journal_without_info_magic)
{
    // A foreign volume's startup file must never be replayed as an atlas journal,
    // however its bytes happen to line up with the dirty flag.
    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> info{};
    info.fill(0xFF);
    ASSERT_EQ(m_io.write_block(k_info_abn, info.data(), static_cast<std::uint32_t>(info.size())),
              atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> target{};
    target.fill(0x77);
    ASSERT_EQ(
        m_io.write_block(k_target_abn, target.data(), static_cast<std::uint32_t>(target.size())),
        atlas::hfsplus::k_fs_ok);

    ASSERT_EQ(m_journal.replay(), atlas::hfsplus::k_fs_ok);
    EXPECT_FALSE(m_journal.dirty());
    EXPECT_FALSE(m_journal.enabled());

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> after{};
    ASSERT_EQ(m_io.read_block(k_target_abn, after.data(), static_cast<std::uint32_t>(after.size())),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(after[0], 0x77);
}

TEST_F(journal_test, disabled_journal_transactions_are_no_ops)
{
    atlas::hfsplus::journal unbound;
    unbound.bind(&m_io, 0, nullptr, 0, 0);
    EXPECT_FALSE(unbound.enabled());
    EXPECT_EQ(unbound.create_empty(), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(unbound.replay(), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(unbound.begin(), atlas::hfsplus::k_fs_ok);
    std::array<std::uint8_t, 4> data{};
    EXPECT_EQ(unbound.log_block(k_target_abn, data.data(), 4), atlas::hfsplus::k_fs_err_invalid);
    EXPECT_EQ(unbound.commit(), atlas::hfsplus::k_fs_ok);
}

TEST_F(journal_test, probe_apple_journal_detects_clean_and_dirty)
{
    static constexpr std::uint32_t k_jib_abn = 200;
    static constexpr std::uint32_t k_apple_jnl_abn = 201;

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> jib{};
    atlas::hfsplus::store_be32(jib.data() + atlas::hfsplus::k_jib_flags_offset,
                               atlas::hfsplus::k_ji_journal_in_fs_mask);
    atlas::hfsplus::store_be64(jib.data() + atlas::hfsplus::k_jib_offset_offset,
                               static_cast<std::uint64_t>(k_apple_jnl_abn) *
                                   atlas::hfsplus::k_default_block_size);
    atlas::hfsplus::store_be64(jib.data() + atlas::hfsplus::k_jib_size_offset,
                               atlas::hfsplus::k_default_block_size);
    ASSERT_EQ(m_io.write_block(k_jib_abn, jib.data(), static_cast<std::uint32_t>(jib.size())),
              atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> hdr{};
    atlas::hfsplus::store_be32(hdr.data(), atlas::hfsplus::k_apple_journal_magic);
    atlas::hfsplus::store_be64(hdr.data() + atlas::hfsplus::k_apple_jnl_start_offset, 0x800);
    atlas::hfsplus::store_be64(hdr.data() + atlas::hfsplus::k_apple_jnl_end_offset, 0x800);
    ASSERT_EQ(m_io.write_block(k_apple_jnl_abn, hdr.data(), static_cast<std::uint32_t>(hdr.size())),
              atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> scratch{};
    bool clean = false;
    ASSERT_EQ(atlas::hfsplus::journal::probe_apple_journal(m_io, k_jib_abn, scratch.data(), clean),
              atlas::hfsplus::k_fs_ok);
    EXPECT_TRUE(clean);

    // start != end means Apple left transactions to replay.
    atlas::hfsplus::store_be64(hdr.data() + atlas::hfsplus::k_apple_jnl_end_offset, 0x1000);
    ASSERT_EQ(m_io.write_block(k_apple_jnl_abn, hdr.data(), static_cast<std::uint32_t>(hdr.size())),
              atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(atlas::hfsplus::journal::probe_apple_journal(m_io, k_jib_abn, scratch.data(), clean),
              atlas::hfsplus::k_fs_ok);
    EXPECT_FALSE(clean);
}

TEST_F(journal_test, probe_apple_journal_accepts_little_endian_header)
{
    static constexpr std::uint32_t k_jib_abn = 210;
    static constexpr std::uint32_t k_apple_jnl_abn = 211;

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> jib{};
    atlas::hfsplus::store_be32(jib.data() + atlas::hfsplus::k_jib_flags_offset,
                               atlas::hfsplus::k_ji_journal_in_fs_mask);
    atlas::hfsplus::store_be64(jib.data() + atlas::hfsplus::k_jib_offset_offset,
                               static_cast<std::uint64_t>(k_apple_jnl_abn) *
                                   atlas::hfsplus::k_default_block_size);
    atlas::hfsplus::store_be64(jib.data() + atlas::hfsplus::k_jib_size_offset,
                               atlas::hfsplus::k_default_block_size);
    ASSERT_EQ(m_io.write_block(k_jib_abn, jib.data(), static_cast<std::uint32_t>(jib.size())),
              atlas::hfsplus::k_fs_ok);

    // Intel Macs write the journal header little-endian.
    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> hdr{};
    const std::uint32_t magic = atlas::hfsplus::k_apple_journal_magic;
    hdr[0] = static_cast<std::uint8_t>(magic & 0xFF);
    hdr[1] = static_cast<std::uint8_t>((magic >> 8) & 0xFF);
    hdr[2] = static_cast<std::uint8_t>((magic >> 16) & 0xFF);
    hdr[3] = static_cast<std::uint8_t>((magic >> 24) & 0xFF);
    hdr[atlas::hfsplus::k_apple_jnl_start_offset] = 0x40;
    hdr[atlas::hfsplus::k_apple_jnl_end_offset] = 0x40;
    ASSERT_EQ(m_io.write_block(k_apple_jnl_abn, hdr.data(), static_cast<std::uint32_t>(hdr.size())),
              atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> scratch{};
    bool clean = false;
    ASSERT_EQ(atlas::hfsplus::journal::probe_apple_journal(m_io, k_jib_abn, scratch.data(), clean),
              atlas::hfsplus::k_fs_ok);
    EXPECT_TRUE(clean);
}

TEST_F(journal_test, formatted_volume_journal_replays_on_mount)
{
    atlas::hfsplus::hfs_plus_volume vol;
    ASSERT_EQ(vol.bind(&atlas::hfsplus::test_support::g_test_disk,
                       &atlas::hfsplus::test_support::g_test_arena),
              atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(vol.format(), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(vol.mount(), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(vol.get_journal().mode(), atlas::hfsplus::journal_mode::apple);
    EXPECT_FALSE(vol.get_journal().dirty());
    EXPECT_EQ(vol.unmount(), atlas::hfsplus::k_fs_ok);
}

TEST_F(journal_test, apple_journal_inject_fail_leaves_dirty_and_replay_restores)
{
    static constexpr std::uint32_t k_jib_abn = 100;
    static constexpr std::uint32_t k_journal_abn = 101;
    static constexpr std::uint32_t k_journal_blocks = 32;

    const std::uint64_t j_off =
        static_cast<std::uint64_t>(k_journal_abn) * atlas::hfsplus::k_default_block_size;
    const std::uint64_t j_size =
        static_cast<std::uint64_t>(k_journal_blocks) * atlas::hfsplus::k_default_block_size;

    atlas::hfsplus::journal apple;
    apple.bind_apple(&m_io, k_jib_abn, m_staging.data(), j_off, j_size);
    ASSERT_EQ(apple.create_empty(), atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(apple.mode(), atlas::hfsplus::journal_mode::apple);
    EXPECT_FALSE(apple.dirty());

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> original{};
    original.fill(0xAA);
    ASSERT_EQ(m_io.write_block(k_target_abn, original.data(),
                               static_cast<std::uint32_t>(original.size())),
              atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> updated{};
    updated.fill(0xBB);

    ASSERT_EQ(apple.begin(), atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(
        apple.log_block(k_target_abn, updated.data(), static_cast<std::uint32_t>(updated.size())),
        atlas::hfsplus::k_fs_ok);
    apple.set_inject_fail_after_journal_write(true);
    EXPECT_EQ(apple.commit(), atlas::hfsplus::k_fs_err_io);
    EXPECT_TRUE(apple.dirty());

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> cleared{};
    cleared.fill(0);
    ASSERT_EQ(
        m_io.write_block(k_target_abn, cleared.data(), static_cast<std::uint32_t>(cleared.size())),
        atlas::hfsplus::k_fs_ok);

    apple.set_inject_fail_after_journal_write(false);
    ASSERT_EQ(apple.replay(), atlas::hfsplus::k_fs_ok);
    EXPECT_FALSE(apple.dirty());

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> restored{};
    ASSERT_EQ(
        m_io.read_block(k_target_abn, restored.data(), static_cast<std::uint32_t>(restored.size())),
        atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(restored.data(), updated.data(), updated.size()), 0);
}

TEST_F(journal_test, apple_journal_rejects_zero_checksum_header)
{
    static constexpr std::uint32_t k_jib_abn = 100;
    static constexpr std::uint32_t k_journal_abn = 101;
    static constexpr std::uint32_t k_journal_blocks = 32;

    const std::uint64_t j_off =
        static_cast<std::uint64_t>(k_journal_abn) * atlas::hfsplus::k_default_block_size;
    const std::uint64_t j_size =
        static_cast<std::uint64_t>(k_journal_blocks) * atlas::hfsplus::k_default_block_size;

    atlas::hfsplus::journal apple;
    apple.bind_apple(&m_io, k_jib_abn, m_staging.data(), j_off, j_size);
    ASSERT_EQ(apple.create_empty(), atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> updated{};
    updated.fill(0xBB);
    ASSERT_EQ(apple.begin(), atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(
        apple.log_block(k_target_abn, updated.data(), static_cast<std::uint32_t>(updated.size())),
        atlas::hfsplus::k_fs_ok);
    apple.set_inject_fail_after_journal_write(true);
    EXPECT_EQ(apple.commit(), atlas::hfsplus::k_fs_err_io);
    EXPECT_TRUE(apple.dirty());
    apple.set_inject_fail_after_journal_write(false);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> cleared{};
    cleared.fill(0);
    ASSERT_EQ(
        m_io.write_block(k_target_abn, cleared.data(), static_cast<std::uint32_t>(cleared.size())),
        atlas::hfsplus::k_fs_ok);

    // Corrupt the on-disk journal_header checksum to exactly 0, leaving every
    // other field (including start/end/size/blhdr_size/jhdr_size) untouched and
    // internally consistent -- this is exactly the shape a bit-flip or a
    // crafted header could produce, and must no longer be treated as
    // "checksum not present".
    std::array<std::uint8_t, 4> zero{0, 0, 0, 0};
    ASSERT_EQ(m_io.write_bytes(j_off + atlas::hfsplus::k_apple_jnl_checksum_offset, zero.data(),
                               static_cast<std::uint32_t>(zero.size())),
              atlas::hfsplus::k_fs_ok);

    EXPECT_EQ(apple.replay(), atlas::hfsplus::k_fs_err_corrupt);

    // The transaction must not have been applied: replay was refused before
    // ever touching the target block.
    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> after_replay{};
    ASSERT_EQ(m_io.read_block(k_target_abn, after_replay.data(),
                              static_cast<std::uint32_t>(after_replay.size())),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(after_replay.data(), cleared.data(), cleared.size()), 0);
}

TEST_F(journal_test, apple_journal_wrapped_transaction_replays)
{
    static constexpr std::uint32_t k_jib_abn = 100;
    static constexpr std::uint32_t k_journal_abn = 101;
    static constexpr std::uint32_t k_journal_blocks = 8;

    const std::uint64_t j_off =
        static_cast<std::uint64_t>(k_journal_abn) * atlas::hfsplus::k_default_block_size;
    const std::uint64_t j_size =
        static_cast<std::uint64_t>(k_journal_blocks) * atlas::hfsplus::k_default_block_size;
    const std::uint32_t jhdr = atlas::hfsplus::k_apple_jnl_hdr_size;
    const std::uint32_t blhdr = atlas::hfsplus::k_apple_blhdr_size;
    const std::uint32_t bsize = atlas::hfsplus::k_default_block_size;

    atlas::hfsplus::journal apple;
    apple.bind_apple(&m_io, k_jib_abn, m_staging.data(), j_off, j_size);
    ASSERT_EQ(apple.create_empty(), atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> updated{};
    updated.fill(0x5A);

    const std::uint64_t start = j_size - 2048;
    const std::uint64_t txn_len = blhdr + bsize;
    const std::uint64_t end = jhdr + ((start - jhdr + txn_len) % (j_size - jhdr));

    std::array<std::uint8_t, atlas::hfsplus::k_apple_blhdr_size> hdr{};
    atlas::hfsplus::store_be16(hdr.data() + 0, 32);
    atlas::hfsplus::store_be16(hdr.data() + 2, 2);
    atlas::hfsplus::store_be32(hdr.data() + 4, static_cast<std::uint32_t>(txn_len));
    atlas::hfsplus::store_be64(hdr.data() + 16 + 16, static_cast<std::uint64_t>(k_target_abn) *
                                                         (atlas::hfsplus::k_default_block_size /
                                                          atlas::hfsplus::k_sector_size));
    atlas::hfsplus::store_be32(hdr.data() + 16 + 16 + 8, bsize);
    // block_list_header.checksum lives at offset 8; it must be a real,
    // non-zero checksum -- Journal::apply_apple_transaction() no longer treats
    // a stored 0 as "not present" (see PR #19 review finding #18).
    const std::uint32_t blhdr_ck = atlas::hfsplus::journal::apple_checksum(hdr.data(), blhdr);
    atlas::hfsplus::store_be32(hdr.data() + 8, blhdr_ck);

    const std::uint32_t first =
        static_cast<std::uint32_t>(std::min(static_cast<std::uint64_t>(blhdr), j_size - start));
    ASSERT_EQ(m_io.write_bytes(j_off + start, hdr.data(), first), atlas::hfsplus::k_fs_ok);
    if (first < blhdr)
    {
        ASSERT_EQ(m_io.write_bytes(j_off + jhdr, hdr.data() + first, blhdr - first),
                  atlas::hfsplus::k_fs_ok);
    }

    std::uint64_t data_off = 0;
    if (start + blhdr <= j_size)
    {
        data_off = start + blhdr;
    }
    else
    {
        data_off = jhdr + (blhdr - (j_size - start));
    }
    const std::uint32_t dfirst =
        static_cast<std::uint32_t>(std::min(static_cast<std::uint64_t>(bsize), j_size - data_off));
    ASSERT_EQ(m_io.write_bytes(j_off + data_off, updated.data(), dfirst), atlas::hfsplus::k_fs_ok);
    if (dfirst < bsize)
    {
        ASSERT_EQ(m_io.write_bytes(j_off + jhdr, updated.data() + dfirst, bsize - dfirst),
                  atlas::hfsplus::k_fs_ok);
    }

    std::array<std::uint8_t, atlas::hfsplus::k_apple_jnl_hdr_size> jh{};
    atlas::hfsplus::store_be32(jh.data(), atlas::hfsplus::k_apple_journal_magic);
    atlas::hfsplus::store_be32(jh.data() + 4, atlas::hfsplus::k_apple_journal_endian);
    atlas::hfsplus::store_be64(jh.data() + atlas::hfsplus::k_apple_jnl_start_offset, start);
    atlas::hfsplus::store_be64(jh.data() + atlas::hfsplus::k_apple_jnl_end_offset, end);
    atlas::hfsplus::store_be64(jh.data() + atlas::hfsplus::k_apple_jnl_size_offset, j_size);
    atlas::hfsplus::store_be32(jh.data() + atlas::hfsplus::k_apple_jnl_blhdr_size_offset, blhdr);
    atlas::hfsplus::store_be32(jh.data() + atlas::hfsplus::k_apple_jnl_jhdr_size_offset, jhdr);
    const std::uint32_t ck = atlas::hfsplus::journal::apple_checksum(
        jh.data(), atlas::hfsplus::k_apple_jnl_jhdr_size_offset + 4);
    atlas::hfsplus::store_be32(jh.data() + atlas::hfsplus::k_apple_jnl_checksum_offset, ck);
    ASSERT_EQ(m_io.write_bytes(j_off, jh.data(), static_cast<std::uint32_t>(jh.size())),
              atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> cleared{};
    cleared.fill(0);
    ASSERT_EQ(
        m_io.write_block(k_target_abn, cleared.data(), static_cast<std::uint32_t>(cleared.size())),
        atlas::hfsplus::k_fs_ok);

    ASSERT_EQ(apple.replay(), atlas::hfsplus::k_fs_ok);
    EXPECT_FALSE(apple.dirty());

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> restored{};
    ASSERT_EQ(
        m_io.read_block(k_target_abn, restored.data(), static_cast<std::uint32_t>(restored.size())),
        atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(restored.data(), updated.data(), updated.size()), 0);
}

TEST_F(journal_test, replay_preserves_foreign_volume_blhdr_size_instead_of_overwriting)
{
    // P2-6: write_apple_header() used to unconditionally stamp atlas's own
    // k_apple_blhdr_size/k_apple_jnl_hdr_size into the journal_header regardless of
    // what was actually on disk. Mount a "foreign" journal whose declared
    // blhdr_size (2048) differs from atlas's own (1024), with one real
    // pending transaction shaped to that declared size, and confirm that
    // replaying and marking it clean preserves the volume's own declared
    // blhdr_size rather than silently rewriting it to atlas's constant.
    static constexpr std::uint32_t k_jib_abn = 100;
    static constexpr std::uint32_t k_journal_abn = 101;
    static constexpr std::uint32_t k_journal_blocks = 8;
    static constexpr std::uint32_t k_foreign_blhdr_size = 2048;

    const std::uint64_t j_off =
        static_cast<std::uint64_t>(k_journal_abn) * atlas::hfsplus::k_default_block_size;
    const std::uint64_t j_size =
        static_cast<std::uint64_t>(k_journal_blocks) * atlas::hfsplus::k_default_block_size;
    const std::uint32_t jhdr = atlas::hfsplus::k_apple_jnl_hdr_size;
    const std::uint32_t bsize = atlas::hfsplus::k_default_block_size;

    atlas::hfsplus::journal apple;
    apple.bind_apple(&m_io, k_jib_abn, m_staging.data(), j_off, j_size);
    ASSERT_EQ(apple.create_empty(), atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> updated{};
    updated.fill(0x5A);

    // Simple non-wrapping layout: transaction starts right after the jhdr.
    const std::uint64_t start = jhdr;
    const std::uint64_t txn_len = k_foreign_blhdr_size + bsize;
    const std::uint64_t end = start + txn_len;
    ASSERT_LE(end, j_size) << "test layout must not wrap for this simplified case";

    std::array<std::uint8_t, k_foreign_blhdr_size> hdr{};
    atlas::hfsplus::store_be16(hdr.data() + 2,
                               2); // num_blocks: binfo[0] sentinel + 1 data block
    atlas::hfsplus::store_be32(hdr.data() + 4, static_cast<std::uint32_t>(txn_len));
    atlas::hfsplus::store_be64(hdr.data() + 16 + 16, static_cast<std::uint64_t>(k_target_abn) *
                                                         (atlas::hfsplus::k_default_block_size /
                                                          atlas::hfsplus::k_sector_size));
    atlas::hfsplus::store_be32(hdr.data() + 16 + 16 + 8, bsize);
    const std::uint32_t blhdr_ck =
        atlas::hfsplus::journal::apple_checksum(hdr.data(), k_foreign_blhdr_size);
    atlas::hfsplus::store_be32(hdr.data() + 8, blhdr_ck);
    ASSERT_EQ(m_io.write_bytes(j_off + start, hdr.data(), static_cast<std::uint32_t>(hdr.size())),
              atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(m_io.write_bytes(j_off + start + k_foreign_blhdr_size, updated.data(),
                               static_cast<std::uint32_t>(updated.size())),
              atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_apple_jnl_hdr_size> jh{};
    atlas::hfsplus::store_be32(jh.data(), atlas::hfsplus::k_apple_journal_magic);
    atlas::hfsplus::store_be32(jh.data() + 4, atlas::hfsplus::k_apple_journal_endian);
    atlas::hfsplus::store_be64(jh.data() + atlas::hfsplus::k_apple_jnl_start_offset, start);
    atlas::hfsplus::store_be64(jh.data() + atlas::hfsplus::k_apple_jnl_end_offset, end);
    atlas::hfsplus::store_be64(jh.data() + atlas::hfsplus::k_apple_jnl_size_offset, j_size);
    atlas::hfsplus::store_be32(jh.data() + atlas::hfsplus::k_apple_jnl_blhdr_size_offset,
                               k_foreign_blhdr_size);
    atlas::hfsplus::store_be32(jh.data() + atlas::hfsplus::k_apple_jnl_jhdr_size_offset, jhdr);
    const std::uint32_t ck = atlas::hfsplus::journal::apple_checksum(
        jh.data(), atlas::hfsplus::k_apple_jnl_jhdr_size_offset + 4);
    atlas::hfsplus::store_be32(jh.data() + atlas::hfsplus::k_apple_jnl_checksum_offset, ck);
    ASSERT_EQ(m_io.write_bytes(j_off, jh.data(), static_cast<std::uint32_t>(jh.size())),
              atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> cleared{};
    ASSERT_EQ(
        m_io.write_block(k_target_abn, cleared.data(), static_cast<std::uint32_t>(cleared.size())),
        atlas::hfsplus::k_fs_ok);

    ASSERT_EQ(apple.replay(), atlas::hfsplus::k_fs_ok);
    EXPECT_FALSE(apple.dirty());

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> restored{};
    ASSERT_EQ(
        m_io.read_block(k_target_abn, restored.data(), static_cast<std::uint32_t>(restored.size())),
        atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(restored.data(), updated.data(), updated.size()), 0);

    // The volume's own declared blhdr_size must survive the "mark clean"
    // write that follows a successful replay.
    std::array<std::uint8_t, atlas::hfsplus::k_apple_jnl_hdr_size> jh_after{};
    ASSERT_EQ(m_io.read_bytes(j_off, jh_after.data(), static_cast<std::uint32_t>(jh_after.size())),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(
        atlas::hfsplus::load_be32(jh_after.data() + atlas::hfsplus::k_apple_jnl_blhdr_size_offset),
        k_foreign_blhdr_size);
}

TEST_F(journal_test, second_crash_during_replay_leaves_partial_apply_recoverable)
{
    // Finding #24 test-gap: every existing crash-injection test interrupts
    // the ORIGINAL commit (before any home-location write happens) and then
    // lets a single, uninterrupted replay() restore everything. None cover a
    // second power loss occurring DURING replay itself -- e.g. after block 1
    // of 3 has been written back to its home location but before blocks 2-3.
    // Recovery must still make progress on a subsequent replay attempt.
    static constexpr std::uint32_t k_jib_abn = 100;
    static constexpr std::uint32_t k_journal_abn = 101;
    static constexpr std::uint32_t k_journal_blocks = 32;
    static constexpr std::uint32_t k_target1 = 50;
    static constexpr std::uint32_t k_target2 = 51;
    static constexpr std::uint32_t k_target3 = 52;

    const std::uint64_t j_off =
        static_cast<std::uint64_t>(k_journal_abn) * atlas::hfsplus::k_default_block_size;
    const std::uint64_t j_size =
        static_cast<std::uint64_t>(k_journal_blocks) * atlas::hfsplus::k_default_block_size;

    atlas::hfsplus::journal apple;
    apple.bind_apple(&m_io, k_jib_abn, m_staging.data(), j_off, j_size);
    ASSERT_EQ(apple.create_empty(), atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> original{};
    original.fill(0xAA);
    for (std::uint32_t abn : {k_target1, k_target2, k_target3})
    {
        ASSERT_EQ(
            m_io.write_block(abn, original.data(), static_cast<std::uint32_t>(original.size())),
            atlas::hfsplus::k_fs_ok);
    }

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> updated1{};
    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> updated2{};
    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> updated3{};
    updated1.fill(0xB1);
    updated2.fill(0xB2);
    updated3.fill(0xB3);

    // Log a real 3-block transaction and let it write to the journal area,
    // but stop it before ANY home-location write happens (crash #1, at the
    // original commit -- already covered elsewhere, needed here only to get
    // a genuine multi-block pending transaction on disk).
    ASSERT_EQ(apple.begin(), atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(
        apple.log_block(k_target1, updated1.data(), static_cast<std::uint32_t>(updated1.size())),
        atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(
        apple.log_block(k_target2, updated2.data(), static_cast<std::uint32_t>(updated2.size())),
        atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(
        apple.log_block(k_target3, updated3.data(), static_cast<std::uint32_t>(updated3.size())),
        atlas::hfsplus::k_fs_ok);
    apple.set_inject_fail_after_journal_write(true);
    EXPECT_EQ(apple.commit(), atlas::hfsplus::k_fs_err_io);
    ASSERT_TRUE(apple.dirty());
    apple.set_inject_fail_after_journal_write(false);

    // Crash #2: a first replay attempt gets interrupted partway through
    // applying the block list -- block 1 lands on its home location, then
    // the device fails writing block 2, so block 3 is never even attempted.
    const std::uint32_t sectors_per_block =
        atlas::hfsplus::k_default_block_size / atlas::hfsplus::k_sector_size;
    atlas::hfsplus::test_support::g_test_disk.write_error_at =
        static_cast<std::int32_t>(k_target2 * sectors_per_block);

    EXPECT_NE(apple.replay(), atlas::hfsplus::k_fs_ok);
    EXPECT_TRUE(apple.dirty()) << "an interrupted replay must not advance the journal header, "
                                  "or the un-applied remainder of the transaction is lost";

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> read_back{};
    ASSERT_EQ(
        m_io.read_block(k_target1, read_back.data(), static_cast<std::uint32_t>(read_back.size())),
        atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(read_back.data(), updated1.data(), read_back.size()), 0)
        << "block 1 was applied before the injected failure and must stay applied";

    ASSERT_EQ(
        m_io.read_block(k_target2, read_back.data(), static_cast<std::uint32_t>(read_back.size())),
        atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(read_back.data(), original.data(), read_back.size()), 0)
        << "block 2's write was itself interrupted and must not be torn/partial";

    ASSERT_EQ(
        m_io.read_block(k_target3, read_back.data(), static_cast<std::uint32_t>(read_back.size())),
        atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(read_back.data(), original.data(), read_back.size()), 0)
        << "block 3 was never reached and must be untouched";

    // Third boot: the device is healthy again. A subsequent replay must
    // still make progress -- reapplying the whole transaction from the
    // start (including the already-correct block 1) is expected and must
    // be safe -- and fully recover every block.
    atlas::hfsplus::test_support::g_test_disk.write_error_at = -1;
    ASSERT_EQ(apple.replay(), atlas::hfsplus::k_fs_ok);
    EXPECT_FALSE(apple.dirty());

    ASSERT_EQ(
        m_io.read_block(k_target1, read_back.data(), static_cast<std::uint32_t>(read_back.size())),
        atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(read_back.data(), updated1.data(), read_back.size()), 0);
    ASSERT_EQ(
        m_io.read_block(k_target2, read_back.data(), static_cast<std::uint32_t>(read_back.size())),
        atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(read_back.data(), updated2.data(), read_back.size()), 0);
    ASSERT_EQ(
        m_io.read_block(k_target3, read_back.data(), static_cast<std::uint32_t>(read_back.size())),
        atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(read_back.data(), updated3.data(), read_back.size()), 0);
}

TEST_F(journal_test, bind_apple_disables_when_journal_past_volume_end)
{
    m_io.set_total_blocks(256);
    const std::uint64_t vol_bytes =
        static_cast<std::uint64_t>(m_io.total_blocks()) * m_io.block_size();

    atlas::hfsplus::journal apple;
    apple.bind_apple(&m_io, k_info_abn, m_staging.data(), vol_bytes - 512,
                     atlas::hfsplus::k_apple_jnl_hdr_size + atlas::hfsplus::k_apple_blhdr_size +
                         atlas::hfsplus::k_sector_size + 4096);
    EXPECT_EQ(apple.mode(), atlas::hfsplus::journal_mode::disabled);
}

TEST_F(journal_test, replay_apple_rejects_wrapping_sector_target)
{
    // Craft a dirty Apple transaction whose binfo sector wraps when multiplied
    // by 512, which would otherwise land the replay write on low disk offsets.
    static constexpr std::uint32_t k_jib_abn = 100;
    static constexpr std::uint32_t k_journal_abn = 101;
    static constexpr std::uint32_t k_journal_blocks = 8;

    m_io.set_total_blocks(2048);

    const std::uint64_t j_off =
        static_cast<std::uint64_t>(k_journal_abn) * atlas::hfsplus::k_default_block_size;
    const std::uint64_t j_size =
        static_cast<std::uint64_t>(k_journal_blocks) * atlas::hfsplus::k_default_block_size;
    const std::uint32_t jhdr = atlas::hfsplus::k_apple_jnl_hdr_size;
    const std::uint32_t blhdr = atlas::hfsplus::k_apple_blhdr_size;
    const std::uint32_t bsize = atlas::hfsplus::k_default_block_size;

    atlas::hfsplus::journal apple;
    apple.bind_apple(&m_io, k_jib_abn, m_staging.data(), j_off, j_size);
    ASSERT_EQ(apple.create_empty(), atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> payload{};
    payload.fill(0xDE);

    const std::uint64_t start = jhdr;
    const std::uint64_t txn_len = blhdr + bsize;
    const std::uint64_t end = start + txn_len;

    std::array<std::uint8_t, atlas::hfsplus::k_apple_blhdr_size> hdr{};
    atlas::hfsplus::store_be16(hdr.data() + 2, 2);
    atlas::hfsplus::store_be32(hdr.data() + 4, static_cast<std::uint32_t>(txn_len));
    // sector such that sector * 512 wraps in uint64.
    const std::uint64_t hostile_sector = (UINT64_MAX / atlas::hfsplus::k_sector_size) + 1u;
    atlas::hfsplus::store_be64(hdr.data() + 16 + 16, hostile_sector);
    atlas::hfsplus::store_be32(hdr.data() + 16 + 16 + 8, bsize);
    const std::uint32_t blhdr_ck = atlas::hfsplus::journal::apple_checksum(hdr.data(), blhdr);
    atlas::hfsplus::store_be32(hdr.data() + 8, blhdr_ck);
    ASSERT_EQ(m_io.write_bytes(j_off + start, hdr.data(), static_cast<std::uint32_t>(hdr.size())),
              atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(m_io.write_bytes(j_off + start + blhdr, payload.data(),
                               static_cast<std::uint32_t>(payload.size())),
              atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_apple_jnl_hdr_size> jh{};
    atlas::hfsplus::store_be32(jh.data(), atlas::hfsplus::k_apple_journal_magic);
    atlas::hfsplus::store_be32(jh.data() + 4, atlas::hfsplus::k_apple_journal_endian);
    atlas::hfsplus::store_be64(jh.data() + atlas::hfsplus::k_apple_jnl_start_offset, start);
    atlas::hfsplus::store_be64(jh.data() + atlas::hfsplus::k_apple_jnl_end_offset, end);
    atlas::hfsplus::store_be64(jh.data() + atlas::hfsplus::k_apple_jnl_size_offset, j_size);
    atlas::hfsplus::store_be32(jh.data() + atlas::hfsplus::k_apple_jnl_blhdr_size_offset, blhdr);
    atlas::hfsplus::store_be32(jh.data() + atlas::hfsplus::k_apple_jnl_jhdr_size_offset, jhdr);
    const std::uint32_t ck = atlas::hfsplus::journal::apple_checksum(
        jh.data(), atlas::hfsplus::k_apple_jnl_jhdr_size_offset + 4);
    atlas::hfsplus::store_be32(jh.data() + atlas::hfsplus::k_apple_jnl_checksum_offset, ck);
    ASSERT_EQ(m_io.write_bytes(j_off, jh.data(), static_cast<std::uint32_t>(jh.size())),
              atlas::hfsplus::k_fs_ok);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> sentinel{};
    sentinel.fill(0x11);
    ASSERT_EQ(m_io.write_block(k_target_abn, sentinel.data(),
                               static_cast<std::uint32_t>(sentinel.size())),
              atlas::hfsplus::k_fs_ok);
    // Also stamp ABN 0 so a wrapped write would be visible.
    ASSERT_EQ(m_io.write_block(0, sentinel.data(), static_cast<std::uint32_t>(sentinel.size())),
              atlas::hfsplus::k_fs_ok);

    EXPECT_EQ(apple.replay(), atlas::hfsplus::k_fs_err_corrupt);

    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> read_back{};
    ASSERT_EQ(m_io.read_block(0, read_back.data(), static_cast<std::uint32_t>(read_back.size())),
              atlas::hfsplus::k_fs_ok);
    EXPECT_EQ(std::memcmp(read_back.data(), sentinel.data(), read_back.size()), 0);
}

TEST_F(journal_test, commit_calls_device_sync_barriers)
{
    // JNL2 commit must invoke at least two device sync() barriers (after writing journal+info,
    // and after home-block checkpoint before marking clean).
    std::array<std::uint8_t, atlas::hfsplus::k_default_block_size> payload{};
    payload.fill(0x5Au);

    const std::uint64_t before_jnl2 = atlas::hfsplus::test_support::g_test_disk.sync_count;
    ASSERT_EQ(m_journal.begin(), atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(m_journal.log_block(k_target_abn, payload.data(),
                                  static_cast<std::uint32_t>(payload.size())),
              atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(m_journal.commit(), atlas::hfsplus::k_fs_ok);
    EXPECT_GE(atlas::hfsplus::test_support::g_test_disk.sync_count - before_jnl2, 2u);

    // Apple journal commit must likewise invoke at least two device sync() barriers.
    atlas::hfsplus::journal apple{};
    const std::uint64_t j_off =
        static_cast<std::uint64_t>(k_journal_start_abn) * atlas::hfsplus::k_default_block_size;
    const std::uint64_t j_size = 16u * atlas::hfsplus::k_default_block_size;
    apple.bind_apple(&m_io, k_info_abn, m_staging.data(), j_off, j_size);
    ASSERT_EQ(apple.create_empty(), atlas::hfsplus::k_fs_ok);

    const std::uint64_t before_apple = atlas::hfsplus::test_support::g_test_disk.sync_count;
    ASSERT_EQ(apple.begin(), atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(
        apple.log_block(k_target_abn, payload.data(), static_cast<std::uint32_t>(payload.size())),
        atlas::hfsplus::k_fs_ok);
    ASSERT_EQ(apple.commit(), atlas::hfsplus::k_fs_ok);
    EXPECT_GE(atlas::hfsplus::test_support::g_test_disk.sync_count - before_apple, 2u);
}
