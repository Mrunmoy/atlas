// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/b_tree.hpp"
#include "fs/hfsplus/endian.hpp"
#include "fs/hfsplus/hfs_plus_volume.hpp"
#include "fs/hfsplus/hot_files.hpp"
#include "fs/hfsplus/mac_time.hpp"
#include "mock_block_device.hpp"
#include "mock_registers.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

// ── file-local ───────────────────────────────────────────────
namespace
{
// ── fixture ──────────────────────────────────────────────────
class hfs_plus_volume_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        elysium::test::reset_mock_state();
        elysium::test::init_mock_disk(4096);
        ASSERT_EQ(m_vol.bind(&elysium::test::g_mock_block_dev), elysium::fs::k_fs_ok);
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

    void format_and_mount()
    {
        ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
        ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    }

    // Reads the primary volume header straight off the mock disk.
    static void read_raw_volume_header(elysium::fs::hfsplus::volume_header& out)
    {
        std::array<std::uint8_t, elysium::fs::hfsplus::k_volume_header_size> raw{};
        std::memcpy(raw.data(),
                    elysium::test::g_mock_disk.storage.data() +
                        elysium::fs::hfsplus::k_volume_header_offset,
                    raw.size());
        ASSERT_TRUE(elysium::fs::hfsplus::decode_volume_header(raw.data(), out));
    }

    static void write_raw_volume_header(const elysium::fs::hfsplus::volume_header& vh)
    {
        std::array<std::uint8_t, elysium::fs::hfsplus::k_volume_header_size> raw{};
        elysium::fs::hfsplus::encode_volume_header(raw.data(), vh);
        std::memcpy(elysium::test::g_mock_disk.storage.data() +
                        elysium::fs::hfsplus::k_volume_header_offset,
                    raw.data(), raw.size());

        const std::uint64_t vol_bytes = static_cast<std::uint64_t>(vh.total_blocks) * vh.block_size;
        const std::uint64_t alt_off =
            vol_bytes - elysium::fs::hfsplus::k_alternate_volume_header_offset;
        std::memcpy(elysium::test::g_mock_disk.storage.data() + static_cast<std::size_t>(alt_off),
                    raw.data(), raw.size());
    }

    // Wipe ms-os JNL2 magic so mount disables the redo journal (Mac-shaped).
    void strip_msos_journal_magic()
    {
        elysium::fs::hfsplus::volume_header vh{};
        read_raw_volume_header(vh);
        const std::uint32_t info_abn = vh.startup_file.extents[0].start_block;
        ASSERT_NE(info_abn, 0u);
        const std::uint32_t block_size = vh.block_size;
        ASSERT_NE(block_size, 0u);
        std::memset(elysium::test::g_mock_disk.storage.data() +
                        static_cast<std::size_t>(info_abn) * block_size,
                    0, block_size);
    }

    // Make a default journaled format look like a plain foreign unjournaled volume.
    void make_foreign_unjournaled()
    {
        elysium::fs::hfsplus::volume_header vh{};
        read_raw_volume_header(vh);
        vh.attributes &= ~elysium::fs::hfsplus::k_attr_journaled;
        vh.journal_info_block = 0;
        vh.startup_file = {};
        write_raw_volume_header(vh);
    }

    // Clear startup fork extents entirely (no ms-os journal area).
    void clear_startup_fork()
    {
        elysium::fs::hfsplus::volume_header vh{};
        read_raw_volume_header(vh);
        vh.startup_file = {};
        write_raw_volume_header(vh);
    }

    // Overwrites a catalog thread record's parent_id in place, by scanning
    // the raw on-disk leaf chain for the key (cnid, "") -- key_len==6 (a
    // bare 4-byte primary + 2-byte name_len=0) uniquely identifies a
    // thread record versus a real folder/file entry, which always has a
    // non-empty name.
    static void corrupt_thread_parent(std::uint32_t cnid, std::uint32_t new_parent)
    {
        elysium::fs::hfsplus::volume_header vh{};
        read_raw_volume_header(vh);
        std::uint8_t* cat =
            elysium::test::g_mock_disk.storage.data() +
            static_cast<std::size_t>(vh.catalog_file.extents[0].start_block) * vh.block_size;
        const std::uint16_t node_size = elysium::fs::hfsplus::load_be16(cat + 14 + 18);
        std::uint32_t node = elysium::fs::hfsplus::load_be32(cat + 14 + 10);

        while (node != 0)
        {
            std::uint8_t* n = cat + static_cast<std::size_t>(node) * node_size;
            const std::uint16_t count = elysium::fs::hfsplus::load_be16(n + 10);
            for (std::uint16_t i = 0; i < count; ++i)
            {
                const std::uint16_t off =
                    elysium::fs::hfsplus::load_be16(n + node_size - 2 * (i + 1));
                const std::uint16_t key_len = elysium::fs::hfsplus::load_be16(n + off);
                const std::uint32_t primary = elysium::fs::hfsplus::load_be32(n + off + 2);
                if (primary == cnid && key_len == 6)
                {
                    std::uint16_t data_off = static_cast<std::uint16_t>(off + 2 + key_len);
                    if ((data_off & 1u) != 0)
                    {
                        ++data_off;
                    }
                    // record: record_type(2) reserved(2) parent_id(4) ...
                    elysium::fs::hfsplus::store_be32(n + data_off + 4, new_parent);
                    return;
                }
            }
            node = elysium::fs::hfsplus::load_be32(n + 0);
        }
        FAIL() << "thread record for cnid " << cnid << " not found";
    }

    elysium::fs::hfsplus::hfs_plus_volume m_vol;
};
} // namespace

// ── cases ────────────────────────────────────────────────────
TEST_F(hfs_plus_volume_test, format_mount_requires_bind)
{
    elysium::fs::hfsplus::hfs_plus_volume unbound;
    EXPECT_EQ(unbound.format(), elysium::fs::k_fs_err_invalid);
}

TEST_F(hfs_plus_volume_test, mount_without_format_fails)
{
    elysium::test::init_mock_disk(2048);
    ASSERT_EQ(m_vol.bind(&elysium::test::g_mock_block_dev), elysium::fs::k_fs_ok);
    EXPECT_NE(m_vol.mount(), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, format_and_mount)
{
    format_and_mount();
    EXPECT_TRUE(m_vol.is_mounted());
}

TEST_F(hfs_plus_volume_test, mkdir_open_write_close_read)
{
    format_and_mount();
    ASSERT_EQ(m_vol.mkdir("/data"), elysium::fs::k_fs_ok);

    const std::int32_t h =
        m_vol.open("/data/log.txt",
                   elysium::fs::k_fs_create | elysium::fs::k_fs_write | elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);

    const char payload[] = "hfsplus-volume";
    EXPECT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>(payload),
                          static_cast<std::uint32_t>(sizeof(payload) - 1)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    const std::int32_t rh = m_vol.open("/data/log.txt", elysium::fs::k_fs_read);
    ASSERT_GE(rh, 0);
    char buf[32] = {};
    EXPECT_EQ(m_vol.read(rh, reinterpret_cast<std::uint8_t*>(buf), sizeof(buf)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_STREQ(buf, payload);
    EXPECT_EQ(m_vol.close(rh), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, data_persists_across_remount)
{
    format_and_mount();

    std::int32_t h = m_vol.open("/persist.bin", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    const std::uint8_t bytes[] = {0xDE, 0xAD, 0xBE, 0xEF};
    ASSERT_EQ(m_vol.write(h, bytes, sizeof(bytes)), static_cast<std::int32_t>(sizeof(bytes)));
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);

    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    h = m_vol.open("/persist.bin", elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);
    std::uint8_t out[4] = {};
    EXPECT_EQ(m_vol.read(h, out, sizeof(out)), 4);
    EXPECT_EQ(std::memcmp(out, bytes, sizeof(bytes)), 0);
    EXPECT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, free_space_decreases_after_write)
{
    format_and_mount();

    std::uint32_t before = 0;
    ASSERT_EQ(m_vol.free_space(before), elysium::fs::k_fs_ok);

    const std::int32_t h =
        m_vol.open("/big.bin", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    std::array<std::uint8_t, elysium::fs::hfsplus::k_default_block_size * 2> chunk{};
    chunk.fill(0x55);
    ASSERT_EQ(m_vol.write(h, chunk.data(), static_cast<std::uint32_t>(chunk.size())),
              static_cast<std::int32_t>(chunk.size()));
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    std::uint32_t after = 0;
    ASSERT_EQ(m_vol.free_space(after), elysium::fs::k_fs_ok);
    EXPECT_LT(after, before);
}

TEST_F(hfs_plus_volume_test, remove_file)
{
    format_and_mount();

    const std::int32_t h =
        m_vol.open("/gone.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    const char c = 'x';
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>(&c), 1), 1);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    EXPECT_EQ(m_vol.remove("/gone.txt"), elysium::fs::k_fs_ok);
    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/gone.txt", st), elysium::fs::k_fs_err_not_found);
}

TEST_F(hfs_plus_volume_test, seek_set_cur_end)
{
    format_and_mount();
    const std::int32_t h = m_vol.open(
        "/seek.bin", elysium::fs::k_fs_create | elysium::fs::k_fs_read | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    const std::uint8_t data[] = {0, 1, 2, 3, 4, 5, 6, 7};
    ASSERT_EQ(m_vol.write(h, data, sizeof(data)), static_cast<std::int32_t>(sizeof(data)));

    EXPECT_EQ(m_vol.seek(h, 2, elysium::fs::k_seek_set), 2);
    EXPECT_EQ(m_vol.seek(h, 2, elysium::fs::k_seek_cur), 4);
    EXPECT_EQ(m_vol.seek(h, 0, elysium::fs::k_seek_end), 8);
    EXPECT_LT(m_vol.seek(h, -1, elysium::fs::k_seek_set), 0);
    EXPECT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, absolute_path_required)
{
    format_and_mount();
    EXPECT_EQ(m_vol.open("relative.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write),
              elysium::fs::k_fs_err_invalid);
}

TEST_F(hfs_plus_volume_test, volume_too_small_rejects_format)
{
    elysium::test::init_mock_disk(256);
    elysium::fs::hfsplus::hfs_plus_volume small;
    ASSERT_EQ(small.bind(&elysium::test::g_mock_block_dev), elysium::fs::k_fs_ok);
    EXPECT_EQ(small.format(), elysium::fs::k_fs_err_invalid);
}

TEST_F(hfs_plus_volume_test, media_uses_full_device_no_clamp)
{
    elysium::test::init_mock_disk(70000);
    ASSERT_EQ(m_vol.bind(&elysium::test::g_mock_block_dev), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);

    const std::uint32_t expected = static_cast<std::uint32_t>(
        70000ull * elysium::fs::k_sector_size / elysium::fs::hfsplus::k_default_block_size);
    EXPECT_EQ(m_vol.get_volume_header().total_blocks, expected);
}

TEST_F(hfs_plus_volume_test, large_volume_uses_full_device)
{
    // Beyond the old 256 MiB static-bitmap era: format must keep the full size.
    static constexpr std::uint32_t k_sectors_per_block =
        elysium::fs::hfsplus::k_default_block_size / elysium::fs::k_sector_size;
    const std::uint32_t blocks = elysium::fs::hfsplus::k_max_bitmap_blocks + 64;
    const std::uint32_t sectors = blocks * k_sectors_per_block;
    elysium::test::init_mock_disk(sectors);
    ASSERT_EQ(m_vol.bind(&elysium::test::g_mock_block_dev), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.get_volume_header().total_blocks, blocks);
}

TEST_F(hfs_plus_volume_test, many_files_survive_remount_after_leaf_splits)
{
    // Enough creates to force catalog leaf splits + index updates; header must
    // persist total_nodes or remount search returns Corrupt.
    format_and_mount();
    ASSERT_EQ(m_vol.mkdir("/bulk"), elysium::fs::k_fs_ok);

    char path[64];
    for (int i = 0; i < 80; ++i)
    {
        std::snprintf(path, sizeof(path), "/bulk/f%03d.txt", i);
        const std::int32_t h = m_vol.open(path, elysium::fs::k_fs_create | elysium::fs::k_fs_write);
        ASSERT_GE(h, 0) << path;
        const char payload[] = "x";
        ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>(payload), 1), 1);
        ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
    }

    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);

    for (int i = 0; i < 80; ++i)
    {
        std::snprintf(path, sizeof(path), "/bulk/f%03d.txt", i);
        elysium::fs::file_stat st{};
        ASSERT_EQ(m_vol.stat(path, st), elysium::fs::k_fs_ok) << path;
        EXPECT_EQ(st.size, 1u);
    }
}

TEST_F(hfs_plus_volume_test, child_named_like_parent_folder_works)
{
    format_and_mount();
    ASSERT_EQ(m_vol.mkdir("/cli"), elysium::fs::k_fs_ok);
    const std::int32_t h =
        m_vol.open("/cli/cli", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);

    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/cli/cli", st), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, create_delete_churn_survives_remount)
{
    format_and_mount();
    ASSERT_EQ(m_vol.mkdir("/s"), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mkdir("/z"), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mkdir("/cli"), elysium::fs::k_fs_ok);

    char path[64];
    char payload[32];
    for (int round = 0; round < 200; ++round)
    {
        for (int i = 0; i < 4; ++i)
        {
            std::snprintf(path, sizeof(path), "/s/f%d.txt", i);
            std::snprintf(payload, sizeof(payload), "stress-%d", i);
            const std::int32_t h =
                m_vol.open(path, elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                     elysium::fs::k_fs_create | elysium::fs::k_fs_trunc);
            ASSERT_GE(h, 0) << "round=" << round << " open " << path;
            ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>(payload),
                                  static_cast<std::uint32_t>(std::strlen(payload))),
                      static_cast<std::int32_t>(std::strlen(payload)));
            ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
            ASSERT_EQ(m_vol.remove(path), elysium::fs::k_fs_ok) << "round=" << round;
        }

        // fuzz-ish
        for (int i = 0; i < 8; ++i)
        {
            std::snprintf(path, sizeof(path), "/z/f%d", i);
            const std::int32_t h =
                m_vol.open(path, elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                     elysium::fs::k_fs_create | elysium::fs::k_fs_trunc);
            if (h >= 0)
            {
                ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>("fz"), 2), 2);
                ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
            }
            if ((i % 3) == 0)
            {
                const std::int32_t removed = m_vol.remove(path);
                ASSERT_TRUE(removed == elysium::fs::k_fs_ok ||
                            removed == elysium::fs::k_fs_err_not_found);
            }
        }

        if ((round % 5) == 0)
        {
            ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok) << "round=" << round;
            ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok) << "round=" << round;
            const char* marker = "/cli/remount.marker";
            const std::int32_t h =
                m_vol.open(marker, elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                       elysium::fs::k_fs_create | elysium::fs::k_fs_trunc);
            ASSERT_GE(h, 0) << "round=" << round;
            ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>("remount-marker"), 14),
                      14);
            ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
            ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);
            ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok) << "remount round=" << round;
            const std::int32_t h2 = m_vol.open(marker, elysium::fs::k_fs_read);
            ASSERT_GE(h2, 0) << "round=" << round;
            char buf[16]{};
            ASSERT_EQ(m_vol.read(h2, reinterpret_cast<std::uint8_t*>(buf), 14), 14);
            ASSERT_EQ(m_vol.close(h2), elysium::fs::k_fs_ok);
            ASSERT_EQ(m_vol.remove(marker), elysium::fs::k_fs_ok);
        }
    }
}

TEST_F(hfs_plus_volume_test, format_writes_mac_mountable_volume_header)
{
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::volume_header vh{};
    read_raw_volume_header(vh);

    EXPECT_EQ(vh.signature, elysium::fs::hfsplus::k_sig_hfs_plus);
    EXPECT_EQ(vh.version, elysium::fs::hfsplus::k_version_hfs_plus);
    EXPECT_EQ(vh.last_mounted_version, elysium::fs::hfsplus::k_mount_version_hfs_plus);

    // macOS refuses to write to a volume that is not flagged cleanly unmounted.
    // Journaled volumes expose Apple journal_info_block + empty JNLx (M14).
    EXPECT_NE(vh.attributes & elysium::fs::hfsplus::k_attr_unmounted, 0u);
    EXPECT_NE(vh.attributes & elysium::fs::hfsplus::k_attr_journaled, 0u);
    EXPECT_NE(vh.journal_info_block, 0u);

    // TN1150: folder_count excludes the root folder.
    EXPECT_EQ(vh.folder_count, 0u);
    EXPECT_EQ(vh.file_count, 1u); // ".hotfiles.btree"
    EXPECT_EQ(vh.next_catalog_id, elysium::fs::hfsplus::k_cn_first_user + 1u);
    EXPECT_EQ(vh.block_size, elysium::fs::hfsplus::k_default_block_size);

    // Metadata forks must be present and inside the volume.
    EXPECT_GT(vh.allocation_file.total_blocks, 0u);
    EXPECT_GT(vh.catalog_file.total_blocks, 0u);
    EXPECT_GT(vh.extents_file.total_blocks, 0u);
    EXPECT_LE(vh.catalog_file.extents[0].start_block + vh.catalog_file.extents[0].block_count,
              vh.total_blocks);

    // Empty JNLx: start == end.
    const std::uint32_t jib_abn = vh.journal_info_block;
    std::uint8_t* jib =
        elysium::test::g_mock_disk.storage.data() +
        static_cast<std::size_t>(jib_abn) * elysium::fs::hfsplus::k_default_block_size;
    EXPECT_NE(elysium::fs::hfsplus::load_be32(jib + elysium::fs::hfsplus::k_jib_flags_offset) &
                  elysium::fs::hfsplus::k_ji_journal_in_fs_mask,
              0u);
    const std::uint64_t j_off =
        elysium::fs::hfsplus::load_be64(jib + elysium::fs::hfsplus::k_jib_offset_offset);
    std::uint8_t* jhdr =
        elysium::test::g_mock_disk.storage.data() + static_cast<std::size_t>(j_off);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(jhdr), elysium::fs::hfsplus::k_apple_journal_magic);
    EXPECT_EQ(
        elysium::fs::hfsplus::load_be64(jhdr + elysium::fs::hfsplus::k_apple_jnl_start_offset),
        elysium::fs::hfsplus::load_be64(jhdr + elysium::fs::hfsplus::k_apple_jnl_end_offset));
}

TEST_F(hfs_plus_volume_test, alternate_volume_header_matches_primary)
{
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::volume_header primary{};
    read_raw_volume_header(primary);

    const std::uint64_t vol_bytes =
        static_cast<std::uint64_t>(primary.total_blocks) * primary.block_size;
    // TN1150 puts the alternate header 1024 bytes before the volume end, which is
    // where macOS and fsck_hfs look for it.
    const std::uint64_t alt_offset =
        vol_bytes - elysium::fs::hfsplus::k_alternate_volume_header_offset;
    std::array<std::uint8_t, elysium::fs::hfsplus::k_volume_header_size> raw{};
    std::memcpy(raw.data(), elysium::test::g_mock_disk.storage.data() + alt_offset, raw.size());

    elysium::fs::hfsplus::volume_header alt{};
    ASSERT_TRUE(elysium::fs::hfsplus::decode_volume_header(raw.data(), alt));
    EXPECT_EQ(alt.signature, primary.signature);
    EXPECT_EQ(alt.total_blocks, primary.total_blocks);
    EXPECT_EQ(alt.catalog_file.extents[0].start_block, primary.catalog_file.extents[0].start_block);
}

TEST_F(hfs_plus_volume_test, last_allocation_block_is_reserved_for_alternate_header)
{
    format_and_mount();

    elysium::fs::hfsplus::volume_header vh{};
    read_raw_volume_header(vh);

    // The alternate header lives in the final allocation block, so that block must
    // never be handed out to a file. Everything else is either metadata or free.
    // Journaled formats reserve JIB + journal buffer outside the startup fork.
    const std::uint32_t journal_blocks =
        (vh.journal_info_block != 0) ? (1u + elysium::fs::hfsplus::k_format_journal_blocks) : 0u;
    const std::uint32_t metadata = 1 + vh.allocation_file.total_blocks +
                                   vh.extents_file.total_blocks + vh.catalog_file.total_blocks +
                                   vh.attributes_file.total_blocks + vh.startup_file.total_blocks +
                                   journal_blocks;
    // One extra ABN reserved for alt VH; Hot Files B-tree consumes 2 ABNs at format.
    EXPECT_EQ(vh.free_blocks, vh.total_blocks - metadata - 2 - 1);
}

TEST_F(hfs_plus_volume_test, format_names_root_catalog_record)
{
    format_and_mount();

    char name[64] = {};
    ASSERT_GT(m_vol.volume_name(name, sizeof(name)), 0);
    EXPECT_STREQ(name, elysium::fs::hfsplus::k_default_volume_name);
}

TEST_F(hfs_plus_volume_test, mount_clears_unmounted_bit_and_unmount_restores_it)
{
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::volume_header mounted{};
    read_raw_volume_header(mounted);
    EXPECT_EQ(mounted.attributes & elysium::fs::hfsplus::k_attr_unmounted, 0u)
        << "a mounted volume must look dirty to the next mounter";

    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);
    elysium::fs::hfsplus::volume_header unmounted{};
    read_raw_volume_header(unmounted);
    EXPECT_NE(unmounted.attributes & elysium::fs::hfsplus::k_attr_unmounted, 0u);
}

TEST_F(hfs_plus_volume_test, journaled_volume_with_dirty_apple_journal_mounts_read_only)
{
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);

    // Corrupt the clean Apple journal into an unrecognized dirty state (start !=
    // end without a replayable transaction). Mount must fall back to read-only.
    elysium::fs::hfsplus::volume_header vh{};
    read_raw_volume_header(vh);
    const std::uint32_t jib_abn = vh.journal_info_block;
    ASSERT_GT(jib_abn, 0u);

    std::uint8_t* jib =
        elysium::test::g_mock_disk.storage.data() +
        static_cast<std::size_t>(jib_abn) * elysium::fs::hfsplus::k_default_block_size;
    const std::uint64_t journal_off =
        elysium::fs::hfsplus::load_be64(jib + elysium::fs::hfsplus::k_jib_offset_offset);

    std::uint8_t* jhdr =
        elysium::test::g_mock_disk.storage.data() + static_cast<std::size_t>(journal_off);
    elysium::fs::hfsplus::store_be64(jhdr + elysium::fs::hfsplus::k_apple_jnl_start_offset, 0x1000);
    elysium::fs::hfsplus::store_be64(jhdr + elysium::fs::hfsplus::k_apple_jnl_end_offset, 0x2000);

    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    EXPECT_TRUE(m_vol.is_read_only());
    EXPECT_EQ(m_vol.mkdir("/nope"), elysium::fs::k_fs_err_read_only);

    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/", st), elysium::fs::k_fs_ok) << "reads must still work";
}

TEST_F(hfs_plus_volume_test, journaled_volume_with_clean_apple_journal_mounts_writable)
{
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    EXPECT_FALSE(m_vol.is_read_only());
    EXPECT_EQ(m_vol.get_journal().mode(), elysium::fs::hfsplus::journal_mode::apple);
    EXPECT_EQ(m_vol.mkdir("/ok"), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, crash_before_commit_apply_leaves_catalog_home_unchanged)
{
    // Catalog/bitmap/VH home writes are deferred until journal commit applies.
    // Injecting failure after the journal is durable must not leave partial
    // metadata on the live forks.
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);

    m_vol.get_journal().set_inject_fail_after_journal_write(true);
    EXPECT_EQ(m_vol.mkdir("/partial"), elysium::fs::k_fs_err_io);
    EXPECT_TRUE(m_vol.get_journal().dirty());
    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);

    // Wipe the dirty journal so remount cannot replay, then confirm the live
    // catalog never received the mkdir metadata.
    elysium::fs::hfsplus::volume_header vh{};
    {
        elysium::fs::hfsplus::block_io io;
        io.bind(&elysium::test::g_mock_block_dev, elysium::fs::hfsplus::k_default_block_size);
        std::array<std::uint8_t, elysium::fs::hfsplus::k_volume_header_size> raw{};
        ASSERT_EQ(
            io.read_bytes(elysium::fs::hfsplus::k_volume_header_offset, raw.data(), raw.size()),
            elysium::fs::k_fs_ok);
        ASSERT_TRUE(elysium::fs::hfsplus::decode_volume_header(raw.data(), vh));
    }
    const std::uint32_t jib_abn = vh.journal_info_block;
    ASSERT_GT(jib_abn, 0u);
    std::uint8_t* jib =
        elysium::test::g_mock_disk.storage.data() +
        static_cast<std::size_t>(jib_abn) * elysium::fs::hfsplus::k_default_block_size;
    const std::uint64_t journal_off =
        elysium::fs::hfsplus::load_be64(jib + elysium::fs::hfsplus::k_jib_offset_offset);
    const std::uint64_t journal_size =
        elysium::fs::hfsplus::load_be64(jib + elysium::fs::hfsplus::k_jib_size_offset);
    std::memset(elysium::test::g_mock_disk.storage.data() + static_cast<std::size_t>(journal_off),
                0, static_cast<std::size_t>(journal_size));
    // Force a clean Apple journal header so mount stays writable without replay.
    std::uint8_t* jhdr =
        elysium::test::g_mock_disk.storage.data() + static_cast<std::size_t>(journal_off);
    elysium::fs::hfsplus::store_be32(jhdr, elysium::fs::hfsplus::k_apple_journal_magic);
    elysium::fs::hfsplus::store_be32(jhdr + 4, elysium::fs::hfsplus::k_apple_journal_endian);
    elysium::fs::hfsplus::store_be64(jhdr + elysium::fs::hfsplus::k_apple_jnl_start_offset,
                                     elysium::fs::hfsplus::k_apple_jnl_hdr_size);
    elysium::fs::hfsplus::store_be64(jhdr + elysium::fs::hfsplus::k_apple_jnl_end_offset,
                                     elysium::fs::hfsplus::k_apple_jnl_hdr_size);
    elysium::fs::hfsplus::store_be64(jhdr + elysium::fs::hfsplus::k_apple_jnl_size_offset,
                                     journal_size);
    elysium::fs::hfsplus::store_be32(jhdr + elysium::fs::hfsplus::k_apple_jnl_blhdr_size_offset,
                                     elysium::fs::hfsplus::k_apple_blhdr_size);
    elysium::fs::hfsplus::store_be32(jhdr + elysium::fs::hfsplus::k_apple_jnl_jhdr_size_offset,
                                     elysium::fs::hfsplus::k_apple_jnl_hdr_size);
    const std::uint32_t ck = elysium::fs::hfsplus::journal::apple_checksum(
        jhdr, elysium::fs::hfsplus::k_apple_jnl_jhdr_size_offset + 4);
    elysium::fs::hfsplus::store_be32(jhdr + elysium::fs::hfsplus::k_apple_jnl_checksum_offset, ck);

    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    EXPECT_FALSE(m_vol.is_read_only());
    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/partial", st), elysium::fs::k_fs_err_not_found);
}

TEST_F(hfs_plus_volume_test, dirty_apple_journal_replays_on_remount)
{
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mkdir("/kept"), elysium::fs::k_fs_ok);

    const std::uint32_t target_abn = m_vol.first_user_abn();
    ASSERT_GT(target_abn, 0u);
    std::array<std::uint8_t, elysium::fs::hfsplus::k_default_block_size> updated{};
    updated.fill(0x5A);

    ASSERT_EQ(m_vol.get_journal().begin(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.get_journal().log_block(target_abn, updated.data(),
                                            static_cast<std::uint32_t>(updated.size())),
              elysium::fs::k_fs_ok);
    m_vol.get_journal().set_inject_fail_after_journal_write(true);
    EXPECT_EQ(m_vol.get_journal().commit(), elysium::fs::k_fs_err_io);
    EXPECT_TRUE(m_vol.get_journal().dirty());
    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);

    // Clobber the live block so only journal replay restores it.
    std::memset(elysium::test::g_mock_disk.storage.data() +
                    static_cast<std::size_t>(target_abn) *
                        elysium::fs::hfsplus::k_default_block_size,
                0, elysium::fs::hfsplus::k_default_block_size);

    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    EXPECT_FALSE(m_vol.is_read_only());
    EXPECT_FALSE(m_vol.get_journal().dirty());

    std::array<std::uint8_t, elysium::fs::hfsplus::k_default_block_size> restored{};
    ASSERT_EQ(m_vol.get_block_io().read_block(target_abn, restored.data(),
                                              static_cast<std::uint32_t>(restored.size())),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(std::memcmp(restored.data(), updated.data(), updated.size()), 0);

    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/kept", st), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, large_file_chunked_write_past_eight_extents)
{
    // Regression: 4 KiB writes used to consume one extent each and fail at 32 KiB.
    format_and_mount();
    ASSERT_EQ(m_vol.mkdir("/big"), elysium::fs::k_fs_ok);
    const std::int32_t h =
        m_vol.open("/big/blob.bin", elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                        elysium::fs::k_fs_create | elysium::fs::k_fs_trunc);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 4096> chunk{};
    const std::uint32_t total = 256u * 1024u;
    for (std::uint32_t off = 0; off < total; off += chunk.size())
    {
        for (std::size_t i = 0; i < chunk.size(); ++i)
        {
            chunk[i] = static_cast<std::uint8_t>(off + i);
        }
        ASSERT_EQ(m_vol.write(h, chunk.data(), static_cast<std::uint32_t>(chunk.size())),
                  static_cast<std::int32_t>(chunk.size()))
            << "off=" << off;
    }
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    const std::int32_t r = m_vol.open("/big/blob.bin", elysium::fs::k_fs_read);
    ASSERT_GE(r, 0);
    for (std::uint32_t off = 0; off < total; off += chunk.size())
    {
        ASSERT_EQ(m_vol.read(r, chunk.data(), static_cast<std::uint32_t>(chunk.size())),
                  static_cast<std::int32_t>(chunk.size()));
        EXPECT_EQ(chunk[0], static_cast<std::uint8_t>(off));
        EXPECT_EQ(chunk[4095], static_cast<std::uint8_t>(off + 4095));
    }
    ASSERT_EQ(m_vol.close(r), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, remove_file_while_unrelated_file_is_open_works)
{
    format_and_mount();
    const std::int32_t keep = m_vol.open(
        "/keep.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write | elysium::fs::k_fs_read);
    ASSERT_GE(keep, 0);
    const std::int32_t doomed = m_vol.open(
        "/doomed.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write | elysium::fs::k_fs_read);
    ASSERT_GE(doomed, 0);
    ASSERT_EQ(m_vol.close(doomed), elysium::fs::k_fs_ok);

    EXPECT_EQ(m_vol.remove("/doomed.txt"), elysium::fs::k_fs_ok);
    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/doomed.txt", st), elysium::fs::k_fs_err_not_found);
    EXPECT_EQ(m_vol.close(keep), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, remove_open_file_returns_busy)
{
    format_and_mount();
    const std::int32_t h = m_vol.open(
        "/busy.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write | elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);
    EXPECT_EQ(m_vol.remove("/busy.txt"), elysium::fs::k_fs_err_busy);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.remove("/busy.txt"), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, remove_file_with_resource_fork_frees_all_blocks)
{
    format_and_mount();
    const std::int32_t h =
        m_vol.open("/with-rsrc.bin",
                   elysium::fs::k_fs_create | elysium::fs::k_fs_write | elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);
    std::array<std::uint8_t, 64> payload{};
    payload.fill(0x42);
    ASSERT_EQ(m_vol.write(h, payload.data(), static_cast<std::uint32_t>(payload.size())),
              static_cast<std::int32_t>(payload.size()));
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    std::uint32_t free_before = 0;
    ASSERT_EQ(m_vol.free_space(free_before), elysium::fs::k_fs_ok);

    // Attach a one-block resource fork using a freshly allocated user ABN.
    std::uint32_t rsrc_start = 0;
    ASSERT_EQ(
        m_vol.allocation().find_free(1, m_vol.get_volume_header().next_allocation, rsrc_start),
        elysium::fs::k_fs_ok);
    ASSERT_GE(rsrc_start, m_vol.first_user_abn());
    ASSERT_EQ(m_vol.allocation().set_range(rsrc_start, 1), elysium::fs::k_fs_ok);
    m_vol.get_volume_header().free_blocks -= 1;
    m_vol.get_volume_header().next_allocation = rsrc_start + 1;

    elysium::fs::hfsplus::catalog_lookup_result lr{};
    ASSERT_EQ(
        m_vol.get_catalog().lookup(elysium::fs::hfsplus::k_cn_root_folder, "with-rsrc.bin", lr),
        elysium::fs::k_fs_ok);
    elysium::fs::hfsplus::catalog_file_record fr{};
    ASSERT_EQ(elysium::fs::hfsplus::catalog::decode_file_record(lr.record_buf, lr.record_len, fr),
              elysium::fs::k_fs_ok);
    elysium::fs::hfsplus::fork_data rsrc{};
    rsrc.logical_size = m_vol.get_block_io().block_size();
    rsrc.total_blocks = 1;
    rsrc.extents[0].start_block = rsrc_start;
    rsrc.extents[0].block_count = 1;
    ASSERT_EQ(m_vol.get_catalog().update_file_forks(elysium::fs::hfsplus::k_cn_root_folder,
                                                    "with-rsrc.bin", fr.data_fork, &rsrc),
              elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.allocation().flush(), elysium::fs::k_fs_ok);

    std::uint32_t free_mid = 0;
    ASSERT_EQ(m_vol.free_space(free_mid), elysium::fs::k_fs_ok);
    EXPECT_LT(free_mid, free_before);

    ASSERT_EQ(m_vol.remove("/with-rsrc.bin"), elysium::fs::k_fs_ok);
    std::uint32_t free_after = 0;
    ASSERT_EQ(m_vol.free_space(free_after), elysium::fs::k_fs_ok);
    EXPECT_GE(free_after, free_before);
}

TEST_F(hfs_plus_volume_test, rename_open_file_flushes_to_new_name_on_close)
{
    format_and_mount();
    const std::int32_t h =
        m_vol.open("/oldname.txt",
                   elysium::fs::k_fs_create | elysium::fs::k_fs_write | elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.rename("/oldname.txt", "/newname.txt"), elysium::fs::k_fs_ok);

    const char payload[] = "after-rename";
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>(payload),
                          static_cast<std::uint32_t>(sizeof(payload) - 1)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    elysium::fs::file_stat gone{};
    EXPECT_EQ(m_vol.stat("/oldname.txt", gone), elysium::fs::k_fs_err_not_found);

    const std::int32_t r = m_vol.open("/newname.txt", elysium::fs::k_fs_read);
    ASSERT_GE(r, 0);
    char buf[32] = {};
    EXPECT_EQ(m_vol.read(r, reinterpret_cast<std::uint8_t*>(buf), sizeof(buf)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_STREQ(buf, payload);
    ASSERT_EQ(m_vol.close(r), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, rename_directory_into_own_subdirectory_fails)
{
    format_and_mount();
    ASSERT_EQ(m_vol.mkdir("/parent"), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mkdir("/parent/child"), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.rename("/parent", "/parent/child/nested"), elysium::fs::k_fs_err_invalid);
    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/parent", st), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.stat("/parent/child", st), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, open_requires_access_flags_and_enforces_them)
{
    format_and_mount();
    EXPECT_EQ(m_vol.open("/x.txt", elysium::fs::k_fs_create), elysium::fs::k_fs_err_invalid);

    const std::int32_t w = m_vol.open("/x.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(w, 0);
    const char payload[] = "rw";
    ASSERT_EQ(m_vol.write(w, reinterpret_cast<const std::uint8_t*>(payload), 2), 2);
    ASSERT_EQ(m_vol.close(w), elysium::fs::k_fs_ok);

    const std::int32_t ro = m_vol.open("/x.txt", elysium::fs::k_fs_read);
    ASSERT_GE(ro, 0);
    std::uint8_t scratch[2] = {};
    EXPECT_EQ(m_vol.write(ro, scratch, 2), elysium::fs::k_fs_err_invalid);
    EXPECT_EQ(m_vol.read(ro, scratch, 2), 2);
    ASSERT_EQ(m_vol.close(ro), elysium::fs::k_fs_ok);

    const std::int32_t wo = m_vol.open("/x.txt", elysium::fs::k_fs_write);
    ASSERT_GE(wo, 0);
    EXPECT_EQ(m_vol.read(wo, scratch, 2), elysium::fs::k_fs_err_invalid);
    ASSERT_EQ(m_vol.close(wo), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, format_stamps_volume_header_from_rtc)
{
    elysium::test::g_rtc_ready = true;
    elysium::test::g_rtc_year = 26;
    elysium::test::g_rtc_month = 9;
    elysium::test::g_rtc_day = 6;
    elysium::test::g_rtc_hours = 6;
    elysium::test::g_rtc_minutes = 18;
    elysium::test::g_rtc_seconds = 0;
    const std::uint32_t expected =
        elysium::fs::hfsplus::mac_time::from_calendar(2026, 9, 6, 6, 18, 0);

    format_and_mount();

    elysium::fs::hfsplus::volume_header vh{};
    read_raw_volume_header(vh);
    EXPECT_EQ(vh.create_date, expected);
    EXPECT_EQ(vh.modify_date, expected);
}

TEST_F(hfs_plus_volume_test, write_bumps_file_content_mod_date)
{
    format_and_mount();

    elysium::test::g_rtc_year = 26;
    elysium::test::g_rtc_month = 9;
    elysium::test::g_rtc_day = 6;
    elysium::test::g_rtc_hours = 10;
    elysium::test::g_rtc_minutes = 0;
    elysium::test::g_rtc_seconds = 0;
    const std::uint32_t t_create =
        elysium::fs::hfsplus::mac_time::from_calendar(2026, 9, 6, 10, 0, 0);

    const std::int32_t h =
        m_vol.open("/stamp.txt", elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::catalog_lookup_result lr{};
    ASSERT_EQ(m_vol.get_catalog().lookup(elysium::fs::hfsplus::k_cn_root_folder, "stamp.txt", lr),
              elysium::fs::k_fs_ok);
    elysium::fs::hfsplus::catalog_file_record fr{};
    ASSERT_EQ(elysium::fs::hfsplus::catalog::decode_file_record(lr.record_buf, lr.record_len, fr),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(fr.create_date, t_create);
    EXPECT_EQ(fr.content_mod_date, t_create);

    elysium::test::g_rtc_hours = 11;
    const std::uint32_t t_write =
        elysium::fs::hfsplus::mac_time::from_calendar(2026, 9, 6, 11, 0, 0);
    const std::int32_t w = m_vol.open("/stamp.txt", elysium::fs::k_fs_write);
    ASSERT_GE(w, 0);
    const char* payload = "hi";
    ASSERT_EQ(m_vol.write(w, reinterpret_cast<const std::uint8_t*>(payload), 2), 2);
    ASSERT_EQ(m_vol.close(w), elysium::fs::k_fs_ok);

    ASSERT_EQ(m_vol.get_catalog().lookup(elysium::fs::hfsplus::k_cn_root_folder, "stamp.txt", lr),
              elysium::fs::k_fs_ok);
    ASSERT_EQ(elysium::fs::hfsplus::catalog::decode_file_record(lr.record_buf, lr.record_len, fr),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(fr.create_date, t_create);
    EXPECT_EQ(fr.content_mod_date, t_write);
}

TEST_F(hfs_plus_volume_test, format_uses_fallback_when_rtc_not_ready)
{
    elysium::test::g_rtc_ready = false;
    format_and_mount();

    elysium::fs::hfsplus::volume_header vh{};
    read_raw_volume_header(vh);
    EXPECT_EQ(vh.create_date, elysium::fs::hfsplus::mac_time::k_fallback);
}

TEST_F(hfs_plus_volume_test, create_stamps_mac_unicode_text_encoding)
{
    format_and_mount();
    ASSERT_EQ(m_vol.mkdir("/enc"), elysium::fs::k_fs_ok);

    const std::int32_t h =
        m_vol.open("/enc/a.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::catalog_lookup_result lr{};
    ASSERT_EQ(m_vol.get_catalog().lookup(elysium::fs::hfsplus::k_cn_root_folder, "enc", lr),
              elysium::fs::k_fs_ok);
    elysium::fs::hfsplus::catalog_folder_record folder{};
    ASSERT_EQ(
        elysium::fs::hfsplus::catalog::decode_folder_record(lr.record_buf, lr.record_len, folder),
        elysium::fs::k_fs_ok);
    EXPECT_EQ(folder.text_encoding, elysium::fs::hfsplus::k_text_encoding_mac_unicode);

    ASSERT_EQ(m_vol.get_catalog().lookup(folder.folder_id, "a.txt", lr), elysium::fs::k_fs_ok);
    elysium::fs::hfsplus::catalog_file_record file{};
    ASSERT_EQ(elysium::fs::hfsplus::catalog::decode_file_record(lr.record_buf, lr.record_len, file),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(file.text_encoding, elysium::fs::hfsplus::k_text_encoding_mac_unicode);
}

TEST_F(hfs_plus_volume_test, foreign_volume_without_journal_magic_supports_crud)
{
    ASSERT_EQ(m_vol.format(false, false), elysium::fs::k_fs_ok);
    strip_msos_journal_magic();

    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    EXPECT_FALSE(m_vol.get_journal().enabled());
    EXPECT_FALSE(m_vol.is_read_only());

    elysium::fs::hfsplus::volume_header before{};
    read_raw_volume_header(before);
    const std::uint32_t free_before = before.free_blocks;
    const std::uint32_t files_before = before.file_count;
    const std::uint32_t folders_before = before.folder_count;
    const std::uint32_t next_id_before = before.next_catalog_id;

    ASSERT_EQ(m_vol.mkdir("/foreign"), elysium::fs::k_fs_ok);
    const std::int32_t h =
        m_vol.open("/foreign/note.txt",
                   elysium::fs::k_fs_create | elysium::fs::k_fs_write | elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);
    const char payload[] = "mac-shaped";
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>(payload),
                          static_cast<std::uint32_t>(sizeof(payload) - 1)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.rename("/foreign/note.txt", "/foreign/moved.txt"), elysium::fs::k_fs_ok);

    const std::int32_t dh = m_vol.opendir("/foreign");
    ASSERT_GE(dh, 0);
    elysium::fs::dir_ent ent{};
    bool saw_moved = false;
    for (;;)
    {
        const std::int32_t rc = m_vol.readdir(dh, ent);
        if (rc == elysium::fs::k_fs_err_not_found)
        {
            break;
        }
        ASSERT_EQ(rc, elysium::fs::k_fs_ok);
        if (std::strcmp(ent.name, "moved.txt") == 0)
        {
            saw_moved = true;
        }
    }
    EXPECT_TRUE(saw_moved);
    ASSERT_EQ(m_vol.closedir(dh), elysium::fs::k_fs_ok);

    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::volume_header after_unmount{};
    read_raw_volume_header(after_unmount);
    EXPECT_NE(after_unmount.attributes & elysium::fs::hfsplus::k_attr_unmounted, 0u);
    EXPECT_EQ(after_unmount.file_count, files_before + 1);
    EXPECT_EQ(after_unmount.folder_count, folders_before + 1);
    EXPECT_GT(after_unmount.next_catalog_id, next_id_before);
    EXPECT_LT(after_unmount.free_blocks, free_before);

    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    EXPECT_FALSE(m_vol.get_journal().enabled());

    const std::int32_t rh = m_vol.open("/foreign/moved.txt", elysium::fs::k_fs_read);
    ASSERT_GE(rh, 0);
    char buf[16] = {};
    EXPECT_EQ(m_vol.read(rh, reinterpret_cast<std::uint8_t*>(buf), sizeof(buf)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_STREQ(buf, payload);
    ASSERT_EQ(m_vol.close(rh), elysium::fs::k_fs_ok);

    ASSERT_EQ(m_vol.remove("/foreign/moved.txt"), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.remove("/foreign"), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, foreign_volume_with_empty_startup_fork_supports_write)
{
    ASSERT_EQ(m_vol.format(false, false), elysium::fs::k_fs_ok);
    clear_startup_fork();

    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    EXPECT_FALSE(m_vol.get_journal().enabled());

    const std::int32_t h =
        m_vol.open("/nostart.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    const char payload[] = "ok";
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>(payload), 2), 2);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);

    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/nostart.txt", st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.size, 2u);
}

TEST_F(hfs_plus_volume_test, hfs_x_format_allows_distinct_case_names)
{
    ASSERT_EQ(m_vol.format(true), elysium::fs::k_fs_ok);
    elysium::fs::hfsplus::volume_header vh{};
    read_raw_volume_header(vh);
    EXPECT_EQ(vh.signature, elysium::fs::hfsplus::k_sig_hfs_x);
    EXPECT_EQ(vh.version, elysium::fs::hfsplus::k_version_hfs_x);

    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.mkdir("/A"), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.mkdir("/a"), elysium::fs::k_fs_ok);

    elysium::fs::file_stat st_a{};
    elysium::fs::file_stat st_a_lower{};
    EXPECT_EQ(m_vol.stat("/A", st_a), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.stat("/a", st_a_lower), elysium::fs::k_fs_ok);
    EXPECT_NE(0u, st_a.attributes & elysium::fs::k_attr_directory);
    EXPECT_NE(0u, st_a_lower.attributes & elysium::fs::k_attr_directory);
}

TEST_F(hfs_plus_volume_test, hfs_plus_format_collides_on_case_folded_names)
{
    format_and_mount();
    EXPECT_EQ(m_vol.mkdir("/A"), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.mkdir("/a"), elysium::fs::k_fs_err_exists);
}

TEST_F(hfs_plus_volume_test, resource_fork_write_survives_remount)
{
    format_and_mount();

    const std::int32_t data_h = m_vol.open(
        "/forks.bin", elysium::fs::k_fs_create | elysium::fs::k_fs_write | elysium::fs::k_fs_read);
    ASSERT_GE(data_h, 0);
    const char data_payload[] = "DATA";
    ASSERT_EQ(m_vol.write(data_h, reinterpret_cast<const std::uint8_t*>(data_payload), 4), 4);
    ASSERT_EQ(m_vol.close(data_h), elysium::fs::k_fs_ok);

    const std::int32_t rsrc_h =
        m_vol.open("/forks.bin",
                   elysium::fs::k_fs_write | elysium::fs::k_fs_read | elysium::fs::k_fs_rsrc_fork);
    ASSERT_GE(rsrc_h, 0);
    const char rsrc_payload[] = "RSRC-PAYLOAD";
    ASSERT_EQ(m_vol.write(rsrc_h, reinterpret_cast<const std::uint8_t*>(rsrc_payload),
                          static_cast<std::uint32_t>(sizeof(rsrc_payload) - 1)),
              static_cast<std::int32_t>(sizeof(rsrc_payload) - 1));
    ASSERT_EQ(m_vol.close(rsrc_h), elysium::fs::k_fs_ok);

    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);

    const std::int32_t data_r = m_vol.open("/forks.bin", elysium::fs::k_fs_read);
    ASSERT_GE(data_r, 0);
    char data_buf[8] = {};
    EXPECT_EQ(m_vol.read(data_r, reinterpret_cast<std::uint8_t*>(data_buf), sizeof(data_buf)), 4);
    EXPECT_STREQ(data_buf, "DATA");
    ASSERT_EQ(m_vol.close(data_r), elysium::fs::k_fs_ok);

    const std::int32_t rsrc_r =
        m_vol.open("/forks.bin", elysium::fs::k_fs_read | elysium::fs::k_fs_rsrc_fork);
    ASSERT_GE(rsrc_r, 0);
    char rsrc_buf[32] = {};
    EXPECT_EQ(m_vol.read(rsrc_r, reinterpret_cast<std::uint8_t*>(rsrc_buf), sizeof(rsrc_buf)),
              static_cast<std::int32_t>(sizeof(rsrc_payload) - 1));
    EXPECT_STREQ(rsrc_buf, rsrc_payload);
    ASSERT_EQ(m_vol.close(rsrc_r), elysium::fs::k_fs_ok);

    elysium::fs::file_stat st{};
    ASSERT_EQ(m_vol.stat("/forks.bin", st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.size, 4u);
}

TEST_F(hfs_plus_volume_test, journaled_format_leaves_startup_empty)
{
    ASSERT_EQ(m_vol.format(false, true), elysium::fs::k_fs_ok);
    elysium::fs::hfsplus::volume_header vh{};
    read_raw_volume_header(vh);
    EXPECT_NE(vh.attributes & elysium::fs::hfsplus::k_attr_journaled, 0u);
    EXPECT_EQ(vh.startup_file.total_blocks, 0u);
    EXPECT_EQ(vh.startup_file.extents[0].start_block, 0u);
}

TEST_F(hfs_plus_volume_test, catalog_id_wrap_sets_reused_bit)
{
    format_and_mount();
    m_vol.get_volume_header().next_catalog_id = 0xFFFFFFFFu;
    ASSERT_EQ(m_vol.mkdir("/wrap"), elysium::fs::k_fs_ok);
    EXPECT_NE(m_vol.get_volume_header().attributes &
                  elysium::fs::hfsplus::k_attr_catalog_node_ids_reused,
              0u);
    EXPECT_GE(m_vol.get_volume_header().next_catalog_id, elysium::fs::hfsplus::k_cn_first_user);
    EXPECT_LT(m_vol.get_volume_header().next_catalog_id, 0xFFFFFFFFu);
}

TEST_F(hfs_plus_volume_test, spare_block_sets_spared_flag_and_blocks_reuse)
{
    format_and_mount();
    const std::uint32_t abn = m_vol.metadata_zone_end();
    ASSERT_LT(abn + 1, m_vol.get_volume_header().total_blocks);
    ASSERT_EQ(m_vol.spare_block(abn), elysium::fs::k_fs_ok);
    EXPECT_NE(m_vol.get_volume_header().attributes & elysium::fs::hfsplus::k_attr_spared_blocks,
              0u);
    EXPECT_TRUE(m_vol.allocation().is_used(abn));
    EXPECT_EQ(m_vol.spare_block(abn), elysium::fs::k_fs_err_invalid);
}

TEST_F(hfs_plus_volume_test, format_sets_next_allocation_past_metadata_zone)
{
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    EXPECT_GE(m_vol.metadata_zone_end(), m_vol.first_user_abn());
    EXPECT_EQ(m_vol.get_volume_header().next_allocation, m_vol.metadata_zone_end());
    EXPECT_GT(
        m_vol.get_volume_header().finder_info[elysium::fs::hfsplus::k_finder_info_hot_file_start],
        0u);
}

TEST_F(hfs_plus_volume_test, check_clean_volume_reports_zero_errors)
{
    format_and_mount();
    std::uint32_t errors = 99;
    EXPECT_EQ(m_vol.check(errors), elysium::fs::k_fs_ok);
    EXPECT_EQ(errors, 0u);
}

TEST_F(hfs_plus_volume_test, check_accepts_attr_fork_data_extents)
{
    format_and_mount();
    ASSERT_EQ(m_vol.open("/ax.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                        elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    std::array<std::uint8_t, elysium::fs::hfsplus::k_attr_inline_max_size + 64> payload{};
    payload.fill(0x3C);
    ASSERT_EQ(m_vol.setxattr("/ax.txt", "user.big", payload.data(),
                             static_cast<std::uint32_t>(payload.size())),
              elysium::fs::k_fs_ok);

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), elysium::fs::k_fs_ok);
    EXPECT_EQ(errors, 0u);
}

TEST_F(hfs_plus_volume_test, check_detects_attr_fork_bitmap_hole)
{
    format_and_mount();
    ASSERT_EQ(m_vol.open("/hole.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                          elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    std::array<std::uint8_t, elysium::fs::hfsplus::k_attr_inline_max_size + 8> payload{};
    payload.fill(0x11);
    ASSERT_EQ(m_vol.setxattr("/hole.txt", "user.big", payload.data(),
                             static_cast<std::uint32_t>(payload.size())),
              elysium::fs::k_fs_ok);

    std::uint32_t cnid = 0;
    ASSERT_EQ(m_vol.get_catalog().resolve_path("/hole.txt", cnid), elysium::fs::k_fs_ok);
    std::uint32_t rec_type = 0;
    elysium::fs::hfsplus::fork_data fork{};
    ASSERT_EQ(m_vol.get_attributes().inspect(cnid, "user.big", rec_type, fork),
              elysium::fs::k_fs_ok);
    ASSERT_EQ(rec_type, elysium::fs::hfsplus::k_attr_rec_fork_data);
    ASSERT_GT(fork.extents[0].block_count, 0u);

    ASSERT_EQ(m_vol.allocation().clear_range(fork.extents[0].start_block, 1), elysium::fs::k_fs_ok);

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), elysium::fs::k_fs_err_corrupt);
    EXPECT_GT(errors, 0u);
}

TEST_F(hfs_plus_volume_test, check_accepts_attr_extents_overflow)
{
    format_and_mount();

    const std::uint32_t user_start = m_vol.first_user_abn();
    const std::uint32_t total = m_vol.get_volume_header().total_blocks;
    for (std::uint32_t abn = user_start; abn < total; abn += 2)
    {
        if (!m_vol.allocation().is_used(abn))
        {
            ASSERT_EQ(m_vol.allocation().set_range(abn, 1), elysium::fs::k_fs_ok);
            ASSERT_GT(m_vol.get_volume_header().free_blocks, 0u);
            --m_vol.get_volume_header().free_blocks;
        }
    }

    ASSERT_EQ(m_vol.open("/ae.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                        elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    const std::uint32_t bs = m_vol.get_volume_header().block_size;
    const std::uint32_t k_size = 9u * bs;
    std::vector<std::uint8_t> payload(k_size, 0x5E);
    ASSERT_EQ(m_vol.setxattr("/ae.txt", "user.ae", payload.data(), k_size), elysium::fs::k_fs_ok);

    std::uint32_t cnid = 0;
    ASSERT_EQ(m_vol.get_catalog().resolve_path("/ae.txt", cnid), elysium::fs::k_fs_ok);
    std::uint32_t rec_type = 0;
    elysium::fs::hfsplus::fork_data fork{};
    ASSERT_EQ(m_vol.get_attributes().inspect(cnid, "user.ae", rec_type, fork),
              elysium::fs::k_fs_ok);
    ASSERT_EQ(rec_type, elysium::fs::hfsplus::k_attr_rec_fork_data);
    std::uint32_t covered = 0;
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        covered += fork.extents[i].block_count;
    }
    ASSERT_EQ(covered, 8u);
    std::array<elysium::fs::hfsplus::extent, 8> overflow{};
    bool found = false;
    ASSERT_EQ(m_vol.get_attributes().lookup_attr_extents(cnid, "user.ae", covered, overflow, found),
              elysium::fs::k_fs_ok);
    ASSERT_TRUE(found);

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), elysium::fs::k_fs_ok);
    EXPECT_EQ(errors, 0u);
}

TEST_F(hfs_plus_volume_test, check_detects_attr_extents_bitmap_hole)
{
    format_and_mount();

    const std::uint32_t user_start = m_vol.first_user_abn();
    const std::uint32_t total = m_vol.get_volume_header().total_blocks;
    for (std::uint32_t abn = user_start; abn < total; abn += 2)
    {
        if (!m_vol.allocation().is_used(abn))
        {
            ASSERT_EQ(m_vol.allocation().set_range(abn, 1), elysium::fs::k_fs_ok);
            ASSERT_GT(m_vol.get_volume_header().free_blocks, 0u);
            --m_vol.get_volume_header().free_blocks;
        }
    }

    ASSERT_EQ(m_vol.open("/aehole.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                            elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    const std::uint32_t bs = m_vol.get_volume_header().block_size;
    const std::uint32_t k_size = 9u * bs;
    std::vector<std::uint8_t> payload(k_size, 0x44);
    ASSERT_EQ(m_vol.setxattr("/aehole.txt", "user.ae", payload.data(), k_size),
              elysium::fs::k_fs_ok);

    std::uint32_t cnid = 0;
    ASSERT_EQ(m_vol.get_catalog().resolve_path("/aehole.txt", cnid), elysium::fs::k_fs_ok);
    std::uint32_t rec_type = 0;
    elysium::fs::hfsplus::fork_data fork{};
    ASSERT_EQ(m_vol.get_attributes().inspect(cnid, "user.ae", rec_type, fork),
              elysium::fs::k_fs_ok);
    ASSERT_EQ(rec_type, elysium::fs::hfsplus::k_attr_rec_fork_data);
    std::uint32_t covered = 0;
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        covered += fork.extents[i].block_count;
    }
    ASSERT_EQ(covered, 8u);

    std::array<elysium::fs::hfsplus::extent, 8> overflow{};
    bool found = false;
    ASSERT_EQ(m_vol.get_attributes().lookup_attr_extents(cnid, "user.ae", covered, overflow, found),
              elysium::fs::k_fs_ok);
    ASSERT_TRUE(found);
    ASSERT_GT(overflow[0].block_count, 0u);

    ASSERT_EQ(m_vol.allocation().clear_range(overflow[0].start_block, 1), elysium::fs::k_fs_ok);

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), elysium::fs::k_fs_err_corrupt);
    EXPECT_GT(errors, 0u);
}

TEST_F(hfs_plus_volume_test, check_detects_file_count_mismatch)
{
    format_and_mount();
    ASSERT_EQ(m_vol.mkdir("/d"), elysium::fs::k_fs_ok);
    std::uint32_t errors = 0;
    ASSERT_EQ(m_vol.check(errors), elysium::fs::k_fs_ok);

    // Poison VH file_count without touching the catalog.
    m_vol.get_volume_header().file_count += 7;
    errors = 0;
    EXPECT_EQ(m_vol.check(errors), elysium::fs::k_fs_err_corrupt);
    EXPECT_GT(errors, 0u);
}

TEST_F(hfs_plus_volume_test, check_bounds_walk_for_corrupted_extent_block_count)
{
    format_and_mount();
    ASSERT_EQ(m_vol.mkdir("/d"), elysium::fs::k_fs_ok);

    // A corrupted/crafted extent block_count is an untrusted on-disk field
    // (up to 4 billion); check() must not spend anywhere near that many
    // allocation_bitmap::is_used() iterations walking a single extent.
    m_vol.get_volume_header().catalog_file.extents[0].block_count = 0xFFFFFFFFu;

    std::uint32_t errors = 0;
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    EXPECT_EQ(m_vol.check(errors), elysium::fs::k_fs_err_corrupt);
    const std::chrono::steady_clock::duration elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_GT(errors, 0u);
    EXPECT_LT(elapsed, std::chrono::seconds(2))
        << "check() should bound its walk to the volume's own total block count";
}

TEST_F(hfs_plus_volume_test, check_detects_corrupt_volume_header_signature)
{
    format_and_mount();

    // Corrupt only the alternate header after mount has finished writing.
    const std::uint64_t vol_bytes =
        static_cast<std::uint64_t>(m_vol.get_volume_header().total_blocks) *
        m_vol.get_volume_header().block_size;
    const std::uint64_t alt_off =
        vol_bytes - elysium::fs::hfsplus::k_alternate_volume_header_offset;
    elysium::test::g_mock_disk.storage[static_cast<std::size_t>(alt_off)] = 0x00;
    elysium::test::g_mock_disk.storage[static_cast<std::size_t>(alt_off) + 1] = 0x00;

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), elysium::fs::k_fs_err_corrupt);
    EXPECT_GT(errors, 0u);
}

TEST_F(hfs_plus_volume_test, mount_unwraps_hfs_wrapper)
{
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);

    // Insert classic-wrapper padding so the HFS+ image starts at allocation block 1.
    constexpr std::uint32_t k_wrapper_al_blk_siz = 4096;
    constexpr std::uint16_t k_embed_start_abn = 1;
    const std::uint64_t embed_off =
        static_cast<std::uint64_t>(k_embed_start_abn) * k_wrapper_al_blk_siz;
    std::vector<std::uint8_t>& storage = elysium::test::g_mock_disk.storage;
    storage.insert(storage.begin(), static_cast<std::size_t>(embed_off), 0);
    elysium::test::g_mock_disk.sector_count =
        static_cast<std::uint32_t>(storage.size() / elysium::fs::k_sector_size);

    // Classic HFS MDB at byte 1024 with embedded HFS+ descriptor.
    std::uint8_t* mdb = storage.data() + elysium::fs::hfsplus::k_volume_header_offset;
    elysium::fs::hfsplus::store_be16(mdb + elysium::fs::hfsplus::k_mdb_sig_offset,
                                     elysium::fs::hfsplus::k_sig_hfs_mdb);
    elysium::fs::hfsplus::store_be32(mdb + elysium::fs::hfsplus::k_mdb_al_blk_siz_offset,
                                     k_wrapper_al_blk_siz);
    elysium::fs::hfsplus::store_be16(mdb + elysium::fs::hfsplus::k_mdb_al_bl_st_offset, 0);
    elysium::fs::hfsplus::store_be16(mdb + elysium::fs::hfsplus::k_mdb_embed_sig_offset,
                                     elysium::fs::hfsplus::k_sig_hfs_plus);
    elysium::fs::hfsplus::store_be16(mdb + elysium::fs::hfsplus::k_mdb_embed_extent_offset,
                                     k_embed_start_abn);
    elysium::fs::hfsplus::store_be16(mdb + elysium::fs::hfsplus::k_mdb_embed_extent_offset + 2,
                                     100);

    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.get_block_io().volume_byte_offset(), embed_off);
    EXPECT_EQ(m_vol.mkdir("/wrapped"), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, format_creates_hot_files_btree)
{
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    elysium::fs::file_stat st{};
    ASSERT_EQ(m_vol.stat("/.hotfiles.btree", st), elysium::fs::k_fs_ok);
    EXPECT_GT(st.size, 0u);

    // hot_files_info lives in the B-tree header user-data record.
    const std::int32_t h = m_vol.open("/.hotfiles.btree", elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);
    std::array<std::uint8_t, 512> hdr{};
    ASSERT_EQ(m_vol.read(h, hdr.data(), static_cast<std::uint32_t>(hdr.size())),
              static_cast<std::int32_t>(hdr.size()));
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
    elysium::fs::hfsplus::hot_files_info info{};
    elysium::fs::hfsplus::decode_hot_files_info(
        hdr.data() + elysium::fs::hfsplus::k_bt_header_data_offset, info);
    EXPECT_EQ(info.magic, elysium::fs::hfsplus::k_hot_files_info_magic);
    EXPECT_EQ(info.duration, elysium::fs::hfsplus::k_hot_file_default_duration);
    EXPECT_EQ(info.max_file_count, elysium::fs::hfsplus::k_hot_file_default_max_file_count);
}

TEST_F(hfs_plus_volume_test, read_records_hot_file_thread)
{
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    const char msg[] = "hot";
    const std::int32_t w = m_vol.open(
        "/hot.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write | elysium::fs::k_fs_read);
    ASSERT_GE(w, 0);
    ASSERT_EQ(m_vol.write(w, reinterpret_cast<const std::uint8_t*>(msg),
                          static_cast<std::uint32_t>(sizeof(msg) - 1)),
              static_cast<std::int32_t>(sizeof(msg) - 1));
    ASSERT_EQ(m_vol.close(w), elysium::fs::k_fs_ok);

    // Auto-record on read() must not collide with user data extents.
    {
        elysium::fs::hfsplus::catalog_lookup_result hl{};
        ASSERT_EQ(m_vol.get_catalog().lookup(elysium::fs::hfsplus::k_cn_root_folder,
                                             ".hotfiles.btree", hl),
                  elysium::fs::k_fs_ok);
        elysium::fs::hfsplus::catalog_file_record hf{};
        ASSERT_EQ(
            elysium::fs::hfsplus::catalog::decode_file_record(hl.record_buf, hl.record_len, hf),
            elysium::fs::k_fs_ok);
        elysium::fs::hfsplus::catalog_lookup_result fl{};
        ASSERT_EQ(m_vol.get_catalog().lookup(elysium::fs::hfsplus::k_cn_root_folder, "hot.txt", fl),
                  elysium::fs::k_fs_ok);
        elysium::fs::hfsplus::catalog_file_record ff{};
        ASSERT_EQ(
            elysium::fs::hfsplus::catalog::decode_file_record(fl.record_buf, fl.record_len, ff),
            elysium::fs::k_fs_ok);
        const std::uint32_t hot_start = hf.data_fork.extents[0].start_block;
        const std::uint32_t hot_end = hot_start + hf.data_fork.extents[0].block_count;
        const std::uint32_t file_start = ff.data_fork.extents[0].start_block;
        EXPECT_GE(file_start, hot_end);
    }

    elysium::fs::hfsplus::catalog_lookup_result file_lr{};
    ASSERT_EQ(
        m_vol.get_catalog().lookup(elysium::fs::hfsplus::k_cn_root_folder, "hot.txt", file_lr),
        elysium::fs::k_fs_ok);
    elysium::fs::hfsplus::catalog_file_record file_fr{};
    ASSERT_EQ(elysium::fs::hfsplus::catalog::decode_file_record(file_lr.record_buf,
                                                                file_lr.record_len, file_fr),
              elysium::fs::k_fs_ok);

    const std::int32_t r = m_vol.open("/hot.txt", elysium::fs::k_fs_read);
    ASSERT_GE(r, 0);
    char buf[8]{};
    ASSERT_EQ(m_vol.read(r, reinterpret_cast<std::uint8_t*>(buf), sizeof(buf)), 3);
    EXPECT_STREQ(buf, "hot");
    ASSERT_EQ(m_vol.close(r), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::catalog_lookup_result lr{};
    ASSERT_EQ(
        m_vol.get_catalog().lookup(elysium::fs::hfsplus::k_cn_root_folder, ".hotfiles.btree", lr),
        elysium::fs::k_fs_ok);
    elysium::fs::hfsplus::catalog_file_record hot_fr{};
    ASSERT_EQ(
        elysium::fs::hfsplus::catalog::decode_file_record(lr.record_buf, lr.record_len, hot_fr),
        elysium::fs::k_fs_ok);

    std::array<std::uint8_t, elysium::fs::hfsplus::k_catalog_node_size> node{};
    elysium::fs::hfsplus::b_tree hot_tree{};
    hot_tree.bind(&m_vol.get_block_io(), &hot_fr.data_fork, node.data());
    elysium::fs::hfsplus::bt_header hh{};
    ASSERT_EQ(hot_tree.read_header(hh), elysium::fs::k_fs_ok);
    EXPECT_GE(hh.leaf_records, 1u);

    std::uint8_t thread_key[elysium::fs::hfsplus::k_hot_file_key_length]{};
    elysium::fs::hfsplus::encode_hot_file_key(elysium::fs::hfsplus::k_fork_type_data,
                                              elysium::fs::hfsplus::k_hot_file_lookup_tag,
                                              file_fr.file_id, thread_key);
    std::uint32_t node_num = 0;
    std::uint16_t rec_idx = 0;
    bool found = false;
    ASSERT_EQ(hot_tree.search(thread_key, elysium::fs::hfsplus::k_hot_file_key_length,
                              elysium::fs::hfsplus::hot_file_key_compare, nullptr, node_num,
                              rec_idx, found),
              elysium::fs::k_fs_ok);
    EXPECT_TRUE(found);
}

TEST_F(hfs_plus_volume_test, read_bumps_hot_file_temperature)
{
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    const std::int32_t w = m_vol.open(
        "/bump.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write | elysium::fs::k_fs_read);
    ASSERT_GE(w, 0);
    ASSERT_EQ(m_vol.write(w, reinterpret_cast<const std::uint8_t*>("ab"), 2), 2);
    ASSERT_EQ(m_vol.close(w), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::catalog_lookup_result file_lr{};
    ASSERT_EQ(
        m_vol.get_catalog().lookup(elysium::fs::hfsplus::k_cn_root_folder, "bump.txt", file_lr),
        elysium::fs::k_fs_ok);
    elysium::fs::hfsplus::catalog_file_record file_fr{};
    ASSERT_EQ(elysium::fs::hfsplus::catalog::decode_file_record(file_lr.record_buf,
                                                                file_lr.record_len, file_fr),
              elysium::fs::k_fs_ok);

    auto read_once = [&]()
    {
        const std::int32_t h = m_vol.open("/bump.txt", elysium::fs::k_fs_read);
        ASSERT_GE(h, 0);
        char b[4]{};
        ASSERT_EQ(m_vol.read(h, reinterpret_cast<std::uint8_t*>(b), sizeof(b)), 2);
        ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
    };
    read_once();
    read_once();

    elysium::fs::hfsplus::catalog_lookup_result lr{};
    ASSERT_EQ(
        m_vol.get_catalog().lookup(elysium::fs::hfsplus::k_cn_root_folder, ".hotfiles.btree", lr),
        elysium::fs::k_fs_ok);
    elysium::fs::hfsplus::catalog_file_record hot_fr{};
    ASSERT_EQ(
        elysium::fs::hfsplus::catalog::decode_file_record(lr.record_buf, lr.record_len, hot_fr),
        elysium::fs::k_fs_ok);
    std::array<std::uint8_t, elysium::fs::hfsplus::k_catalog_node_size> node{};
    elysium::fs::hfsplus::b_tree hot_tree{};
    hot_tree.bind(&m_vol.get_block_io(), &hot_fr.data_fork, node.data());
    elysium::fs::hfsplus::bt_header hh{};
    ASSERT_EQ(hot_tree.read_header(hh), elysium::fs::k_fs_ok);

    std::uint8_t thread_key[elysium::fs::hfsplus::k_hot_file_key_length]{};
    elysium::fs::hfsplus::encode_hot_file_key(elysium::fs::hfsplus::k_fork_type_data,
                                              elysium::fs::hfsplus::k_hot_file_lookup_tag,
                                              file_fr.file_id, thread_key);
    std::uint32_t node_num = 0;
    std::uint16_t rec_idx = 0;
    bool found = false;
    ASSERT_EQ(hot_tree.search(thread_key, elysium::fs::hfsplus::k_hot_file_key_length,
                              elysium::fs::hfsplus::hot_file_key_compare, nullptr, node_num,
                              rec_idx, found),
              elysium::fs::k_fs_ok);
    ASSERT_TRUE(found);
    std::uint16_t data_len = 0;
    const std::uint8_t* data = hot_tree.record_data(rec_idx, data_len);
    ASSERT_NE(data, nullptr);
    ASSERT_GE(data_len, 4u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(data),
              elysium::fs::hfsplus::k_hot_file_min_temperature + 1u);
}

TEST_F(hfs_plus_volume_test, format_wrapped_mounts_via_mdb)
{
    ASSERT_EQ(m_vol.format_wrapped(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.get_block_io().volume_byte_offset(), 4096u);
    ASSERT_EQ(m_vol.mkdir("/wrapped"), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test,
       rename_cycle_check_bounded_by_folder_count_not_catalog_id_high_water_mark)
{
    format_and_mount();
    ASSERT_EQ(m_vol.mkdir("/a"), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mkdir("/b"), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mkdir("/c"), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::catalog_lookup_result b_lr{};
    elysium::fs::hfsplus::catalog_lookup_result c_lr{};
    ASSERT_EQ(m_vol.get_catalog().lookup(elysium::fs::hfsplus::k_cn_root_folder, "b", b_lr),
              elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.get_catalog().lookup(elysium::fs::hfsplus::k_cn_root_folder, "c", c_lr),
              elysium::fs::k_fs_ok);

    // A corrupted thread-parent chain that cycles between b and c only --
    // deliberately excluding both the root and the folder actually being
    // moved (a), so the walk can never terminate by reaching either of
    // those and must instead run to the loop's own bound.
    corrupt_thread_parent(b_lr.cnid, c_lr.cnid);
    corrupt_thread_parent(c_lr.cnid, b_lr.cnid);

    // Simulate a long-lived, heavily soak-tested volume: next_catalog_id is
    // huge (it only ever grows) while the real folder count stays tiny.
    // Pre-fix, the cycle-check loop bound tracked next_catalog_id directly, so
    // this alone would make a single corrupted-cycle rename spin through
    // millions of blocking catalog lookups.
    m_vol.get_volume_header().next_catalog_id = 10000000u;

    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    const std::int32_t rn = m_vol.rename("/a", "/c/moved-a");
    const std::chrono::steady_clock::duration elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_EQ(rn, elysium::fs::k_fs_err_corrupt)
        << "an unresolvable ancestor chain (never reaching root or the moving "
           "folder) must report corruption once the bound is exhausted";
    EXPECT_LT(elapsed, std::chrono::seconds(2))
        << "cycle check should bound its walk to the volume's own folder count";
}

TEST_F(hfs_plus_volume_test, write_fails_cleanly_on_disk_full_and_volume_stays_consistent)
{
    // Finding #23 test-gap: drive a real formatted volume to genuine
    // exhaustion via write() and confirm the failure is clean (no partial/
    // corrupt growth, no crash) and the volume is still fully usable and
    // consistent afterward -- including a *second* operation (mkdir) that
    // must also see the same disk-full condition rather than corrupting
    // something while trying to claim space that isn't there.
    format_and_mount();

    std::uint32_t free_before = 0;
    ASSERT_EQ(m_vol.free_space(free_before), elysium::fs::k_fs_ok);
    ASSERT_GT(free_before, 0u);

    const std::int32_t h = m_vol.open(
        "/hog.bin", elysium::fs::k_fs_create | elysium::fs::k_fs_write | elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 64 * 1024> chunk{};
    chunk.fill(0x7E);

    std::uint64_t written = 0;
    std::int32_t last_rc = elysium::fs::k_fs_ok;
    // Generous cap: even at the smallest allocation block size this test's
    // volume cannot possibly need anywhere near this many 64 KiB writes to
    // fill up -- a real bug (e.g. an infinite retry) must not hang the suite.
    for (std::uint32_t i = 0; i < 4096; ++i)
    {
        last_rc = m_vol.write(h, chunk.data(), static_cast<std::uint32_t>(chunk.size()));
        if (last_rc < 0)
        {
            break;
        }
        written += static_cast<std::uint64_t>(last_rc);
    }

    ASSERT_LT(last_rc, 0) << "test volume did not actually fill up -- widen the loop or shrink "
                             "the volume";
    EXPECT_TRUE(last_rc == elysium::fs::k_fs_err_no_space ||
                last_rc == elysium::fs::k_fs_err_disk_full)
        << "unexpected error code on disk-full: " << last_rc;

    // The failed write must not have grown the file at all (all-or-nothing).
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
    elysium::fs::file_stat st{};
    ASSERT_EQ(m_vol.stat("/hog.bin", st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.size, written);

    // A second, unrelated catalog operation must behave sanely once user
    // data blocks are exhausted: mkdir needs no fork data blocks (just a
    // catalog record pair), so it may legitimately still succeed off the
    // catalog tree's own pre-reserved node capacity -- but it must not
    // silently corrupt anything while doing so, and a subsequent stat must
    // agree with whatever mkdir actually reported.
    const std::int32_t mkrc = m_vol.mkdir("/one-more-dir");
    elysium::fs::file_stat dir_st{};
    if (mkrc == elysium::fs::k_fs_ok)
    {
        EXPECT_EQ(m_vol.stat("/one-more-dir", dir_st), elysium::fs::k_fs_ok);
    }
    else
    {
        EXPECT_LT(mkrc, 0);
        EXPECT_EQ(m_vol.stat("/one-more-dir", dir_st), elysium::fs::k_fs_err_not_found);
    }

    std::uint32_t free_after = 0;
    ASSERT_EQ(m_vol.free_space(free_after), elysium::fs::k_fs_ok);
    EXPECT_LT(free_after, free_before);

    std::uint32_t errors = 99;
    ASSERT_EQ(m_vol.check(errors), elysium::fs::k_fs_ok);
    EXPECT_EQ(errors, 0u);

    // Remount and confirm the fully-written prefix reads back intact.
    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);

    ASSERT_EQ(m_vol.stat("/hog.bin", st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.size, written);

    const std::int32_t rh = m_vol.open("/hog.bin", elysium::fs::k_fs_read);
    ASSERT_GE(rh, 0);
    std::array<std::uint8_t, 64 * 1024> read_back{};
    std::uint64_t verified = 0;
    while (verified < written)
    {
        const std::uint32_t want = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(read_back.size(), written - verified));
        const std::int32_t rr = m_vol.read(rh, read_back.data(), want);
        ASSERT_EQ(rr, static_cast<std::int32_t>(want));
        for (std::uint32_t i = 0; i < want; ++i)
        {
            ASSERT_EQ(read_back[i], 0x7E) << "mismatch at byte " << (verified + i);
        }
        verified += want;
    }
    ASSERT_EQ(m_vol.close(rh), elysium::fs::k_fs_ok);

    errors = 99;
    ASSERT_EQ(m_vol.check(errors), elysium::fs::k_fs_ok);
    EXPECT_EQ(errors, 0u);
}

TEST_F(hfs_plus_volume_test, bind_journal_rejects_overflowing_startup_fork_without_crashing)
{
    // P2-15: bind_journal()'s legacy JNL2 bounds check used to be
    // `info_abn + blocks > m_vh.total_blocks`, which underflows/wraps in
    // uint32_t arithmetic for a corrupted start_block near UINT32_MAX,
    // letting the journal bind to a wildly out-of-range block. A corrupted
    // volume with this shape must mount with the journal safely disabled
    // (matching the existing "unrecognized startup fork" fallback) rather
    // than crash or attempt I/O at the wrapped-around address.
    format_and_mount();
    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::volume_header vh{};
    read_raw_volume_header(vh);
    vh.attributes &= ~elysium::fs::hfsplus::k_attr_journaled;
    vh.journal_info_block = 0;
    vh.startup_file = {};
    vh.startup_file.extents[0].start_block = 0xFFFFFFF0u;
    vh.startup_file.extents[0].block_count = 32u;
    write_raw_volume_header(vh);

    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.get_journal().mode(), elysium::fs::hfsplus::journal_mode::disabled);

    // The volume must still be fully usable with the journal disabled.
    EXPECT_EQ(m_vol.mkdir("/after-corrupt-startup"), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, mount_rejects_core_fork_extent_beyond_total_blocks)
{
    // P2-16: init_modules() bound the journal_info_block against total_blocks but
    // never validated catalog_file/extents_file/attributes_file/allocation_file's
    // own on-disk extents before reading through them. A crafted/corrupted
    // volume header with e.g. catalog_file pointed far past the volume must be
    // rejected at mount() rather than reaching the block-device layer with a
    // plausible-looking but out-of-range sector index.
    format_and_mount();
    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::volume_header vh{};
    read_raw_volume_header(vh);
    vh.catalog_file.extents[0].start_block = vh.total_blocks + 1000u;
    write_raw_volume_header(vh);

    EXPECT_EQ(m_vol.mount(), elysium::fs::k_fs_err_corrupt);
}

TEST_F(hfs_plus_volume_test, mount_rejects_core_fork_extent_that_overflows)
{
    // Same as above, but the extent's start_block+block_count itself wraps
    // past UINT32_MAX -- fork_end_abn() must treat that as maximally
    // out-of-range rather than a small, in-range wrapped value.
    format_and_mount();
    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::volume_header vh{};
    read_raw_volume_header(vh);
    vh.extents_file.extents[0].start_block = 0xFFFFFFF0u;
    vh.extents_file.extents[0].block_count = 32u;
    write_raw_volume_header(vh);

    EXPECT_EQ(m_vol.mount(), elysium::fs::k_fs_err_corrupt);
}

TEST_F(hfs_plus_volume_test, rename_to_identical_path_is_a_no_op)
{
    // P3-15: POSIX rename() treats renaming a path to itself as a harmless
    // no-op, not a collision with itself.
    format_and_mount();
    std::int32_t h = m_vol.open("/a.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>("hello"), 5), 5);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    EXPECT_EQ(m_vol.rename("/a.txt", "/a.txt"), elysium::fs::k_fs_ok);

    elysium::fs::file_stat st{};
    ASSERT_EQ(m_vol.stat("/a.txt", st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.size, 5u);

    const std::int32_t rh = m_vol.open("/a.txt", elysium::fs::k_fs_read);
    ASSERT_GE(rh, 0);
    char data[8]{};
    ASSERT_EQ(m_vol.read(rh, reinterpret_cast<std::uint8_t*>(data), sizeof(data)), 5);
    EXPECT_STREQ(data, "hello");
    ASSERT_EQ(m_vol.close(rh), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, rename_to_different_case_of_same_path_still_renames)
{
    // The identical-path short-circuit compares raw byte strings, not
    // case-folded names, so it must not swallow a legitimate same-parent
    // rename that only changes stored case on a (default) case-insensitive,
    // case-preserving volume.
    format_and_mount();
    std::int32_t h = m_vol.open("/a.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>("hi"), 2), 2);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    EXPECT_EQ(m_vol.rename("/a.txt", "/A.txt"), elysium::fs::k_fs_ok);

    elysium::fs::file_stat st{};
    ASSERT_EQ(m_vol.stat("/A.txt", st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.size, 2u);

    elysium::fs::hfsplus::catalog_lookup_result lr{};
    ASSERT_EQ(m_vol.get_catalog().lookup(elysium::fs::hfsplus::k_cn_root_folder, "A.txt", lr),
              elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, check_reports_incomplete_when_catalog_walk_is_capped)
{
    // P2-5: Fsck's catalog leaf walk caps at k_max_walk (4096) records. Below
    // that cap, the fix is a no-op (still compares files/folders against the
    // volume header). Past it, a genuine file_count/folder_count mismatch was
    // previously silently skipped and check() could return k_fs_ok on a
    // catalog whose header disagreed with reality -- it must now report the
    // check as incomplete (k_fs_err_corrupt) instead of false confidence.
    elysium::test::init_mock_disk(262144); // 128 MiB: room for 4096+ catalog entries.
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);

    constexpr std::uint32_t k_file_count = 4200; // > Fsck's k_max_walk
    for (std::uint32_t i = 0; i < k_file_count; ++i)
    {
        char path[32];
        std::snprintf(path, sizeof(path), "/f%05u", i);
        ASSERT_EQ(m_vol.mkdir(path), elysium::fs::k_fs_ok) << "i=" << i;
    }

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), elysium::fs::k_fs_err_corrupt);
    EXPECT_GT(errors, 0u);
}

TEST_F(hfs_plus_volume_test, check_detects_corrupt_hot_files_header)
{
    // P3-7: the Hot Files B-tree header check only verified read_header()'s
    // own success and node_size != 0 -- no cross-check of the header's
    // internal consistency. Corrupt free_nodes to exceed total_nodes (an
    // invariant BTree::allocate_node itself relies on elsewhere) via the
    // normal file API against the real ".hotfiles.btree" pass-through file.
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);

    const std::int32_t h =
        m_vol.open("/.hotfiles.btree", elysium::fs::k_fs_read | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    constexpr std::int32_t k_free_nodes_offset =
        static_cast<std::int32_t>(elysium::fs::hfsplus::k_bt_node_desc_size) + 26;
    ASSERT_EQ(m_vol.seek(h, k_free_nodes_offset, elysium::fs::k_seek_set), k_free_nodes_offset);
    const std::uint8_t bogus_free_nodes[4] = {0xFF, 0xFF, 0xFF, 0xFF};
    ASSERT_EQ(m_vol.write(h, bogus_free_nodes, 4), 4);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), elysium::fs::k_fs_err_corrupt);
    EXPECT_GT(errors, 0u);
}

TEST_F(hfs_plus_volume_test, open_trunc_persists_freed_blocks_in_volume_header)
{
    // open(O_TRUNC) must flush the allocation bitmap and volume header inside
    // the same journal transaction as free_fork_extents(), so freed ABNs are
    // durable before close() updates the catalog fork record.
    format_and_mount();

    constexpr std::uint32_t k_bytes = elysium::fs::hfsplus::k_default_block_size * 8;
    std::vector<std::uint8_t> payload(k_bytes, 0xAB);
    std::int32_t h =
        m_vol.open("/trunc-me.bin", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.write(h, payload.data(), k_bytes), static_cast<std::int32_t>(k_bytes));
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::volume_header before{};
    read_raw_volume_header(before);

    h = m_vol.open("/trunc-me.bin", elysium::fs::k_fs_write | elysium::fs::k_fs_trunc);
    ASSERT_GE(h, 0);

    elysium::fs::hfsplus::volume_header after{};
    read_raw_volume_header(after);
    EXPECT_GT(after.free_blocks, before.free_blocks);

    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);

    // Freed space must still be usable after remount.
    h = m_vol.open("/reuse.bin", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.write(h, payload.data(), k_bytes), static_cast<std::int32_t>(k_bytes));
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
}

TEST_F(hfs_plus_volume_test, mount_rejects_hostile_apple_journal_info_block_geometry)
{
    format_and_mount();
    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::volume_header vh{};
    read_raw_volume_header(vh);
    ASSERT_NE(vh.journal_info_block, 0u);
    ASSERT_NE((vh.attributes & elysium::fs::hfsplus::k_attr_journaled), 0u);

    const std::uint32_t bs = vh.block_size;
    std::uint8_t* jib = elysium::test::g_mock_disk.storage.data() +
                        static_cast<std::size_t>(vh.journal_info_block) * bs;
    elysium::fs::hfsplus::store_be32(jib + elysium::fs::hfsplus::k_jib_flags_offset,
                                     elysium::fs::hfsplus::k_ji_journal_in_fs_mask);
    elysium::fs::hfsplus::store_be64(jib + elysium::fs::hfsplus::k_jib_offset_offset,
                                     UINT64_MAX - 1024u);
    elysium::fs::hfsplus::store_be64(jib + elysium::fs::hfsplus::k_jib_size_offset, 4096u);

    EXPECT_EQ(m_vol.mount(), elysium::fs::k_fs_err_corrupt);
}
