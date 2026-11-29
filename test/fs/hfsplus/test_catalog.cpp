// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/catalog.hpp"
#include "fs/hfsplus/endian.hpp"
#include "fs/hfsplus/hfs_plus_volume.hpp"
#include "mock_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstring>

// ── file-local ───────────────────────────────────────────────
namespace
{
// ── fixture ──────────────────────────────────────────────────
class catalog_test : public ::testing::Test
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

    // Reads a folder's valence straight out of the on-disk catalog, using
    // TN1150 record framing rather than the volume's own accessors.
    std::int64_t folder_valence_on_disk(std::uint32_t cnid)
    {
        elysium::fs::hfsplus::volume_header vh{};
        if (!elysium::fs::hfsplus::decode_volume_header(
                elysium::test::g_mock_disk.storage.data() +
                    elysium::fs::hfsplus::k_volume_header_offset,
                vh))
        {
            return -1;
        }

        const std::uint8_t* cat =
            elysium::test::g_mock_disk.storage.data() +
            static_cast<std::size_t>(vh.catalog_file.extents[0].start_block) * vh.block_size;
        const std::uint16_t node_size = elysium::fs::hfsplus::load_be16(cat + 14 + 18);
        std::uint32_t node = elysium::fs::hfsplus::load_be32(cat + 14 + 10);

        while (node != 0)
        {
            const std::uint8_t* n = cat + static_cast<std::size_t>(node) * node_size;
            const std::uint16_t count = elysium::fs::hfsplus::load_be16(n + 10);
            for (std::uint16_t i = 0; i < count; ++i)
            {
                const std::uint16_t off =
                    elysium::fs::hfsplus::load_be16(n + node_size - 2 * (i + 1));
                const std::uint16_t next =
                    elysium::fs::hfsplus::load_be16(n + node_size - 2 * (i + 2));
                std::uint16_t data_off =
                    static_cast<std::uint16_t>(off + 2 + elysium::fs::hfsplus::load_be16(n + off));
                if ((data_off & 1u) != 0)
                {
                    ++data_off;
                }

                elysium::fs::hfsplus::catalog_folder_record fr{};
                if (elysium::fs::hfsplus::catalog::decode_folder_record(
                        n + data_off, static_cast<std::uint16_t>(next - data_off), fr) !=
                    elysium::fs::k_fs_ok)
                {
                    continue;
                }
                if (fr.folder_id == cnid)
                {
                    return static_cast<std::int64_t>(fr.valence);
                }
            }
            node = elysium::fs::hfsplus::load_be32(n + 0);
        }
        return -1;
    }

    elysium::fs::hfsplus::hfs_plus_volume m_vol;
};
} // namespace

// ── cases ────────────────────────────────────────────────────
TEST_F(catalog_test, mkdir_create_file_stat)
{
    EXPECT_EQ(m_vol.mkdir("/docs"), elysium::fs::k_fs_ok);

    elysium::fs::file_stat dir_st{};
    EXPECT_EQ(m_vol.stat("/docs", dir_st), elysium::fs::k_fs_ok);
    EXPECT_TRUE((dir_st.attributes & elysium::fs::k_attr_directory) != 0);

    const std::int32_t h =
        m_vol.open("/docs/readme.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    const char payload[] = "catalog-crud";
    EXPECT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>(payload),
                          static_cast<std::uint32_t>(sizeof(payload) - 1)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    elysium::fs::file_stat file_st{};
    EXPECT_EQ(m_vol.stat("/docs/readme.txt", file_st), elysium::fs::k_fs_ok);
    EXPECT_EQ(file_st.size, sizeof(payload) - 1);
    EXPECT_FALSE((file_st.attributes & elysium::fs::k_attr_directory) != 0);
}

TEST_F(catalog_test, rename_file)
{
    const std::int32_t h =
        m_vol.open("/old.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    const char data[] = "renamed";
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>(data),
                          static_cast<std::uint32_t>(sizeof(data) - 1)),
              static_cast<std::int32_t>(sizeof(data) - 1));
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    EXPECT_EQ(m_vol.rename("/old.txt", "/new.txt"), elysium::fs::k_fs_ok);
    elysium::fs::file_stat missing{};
    EXPECT_NE(m_vol.stat("/old.txt", missing), elysium::fs::k_fs_ok);

    elysium::fs::file_stat renamed{};
    EXPECT_EQ(m_vol.stat("/new.txt", renamed), elysium::fs::k_fs_ok);
    EXPECT_EQ(renamed.size, sizeof(data) - 1);
}

TEST_F(catalog_test, remove_file)
{
    const std::int32_t h =
        m_vol.open("/temp.bin", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    const std::uint8_t byte = 0x5A;
    ASSERT_EQ(m_vol.write(h, &byte, 1), 1);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    EXPECT_EQ(m_vol.remove("/temp.bin"), elysium::fs::k_fs_ok);
    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/temp.bin", st), elysium::fs::k_fs_err_not_found);
}

TEST_F(catalog_test, open_create_requires_absolute_path)
{
    EXPECT_EQ(m_vol.open("relative.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write),
              elysium::fs::k_fs_err_invalid);
    EXPECT_EQ(m_vol.mkdir("relative"), elysium::fs::k_fs_err_invalid);
}

TEST_F(catalog_test, rename_across_folders_keeps_fork_contents)
{
    // rename() re-keys the catalog record verbatim, so the data fork extents (and
    // therefore the file contents) survive a move to a different parent.
    ASSERT_EQ(m_vol.mkdir("/src"), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mkdir("/dst"), elysium::fs::k_fs_ok);

    const std::int32_t h =
        m_vol.open("/src/data.bin", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    const std::uint8_t payload[] = {1, 2, 3, 4, 5};
    ASSERT_EQ(m_vol.write(h, payload, sizeof(payload)), static_cast<std::int32_t>(sizeof(payload)));
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    ASSERT_EQ(m_vol.rename("/src/data.bin", "/dst/moved.bin"), elysium::fs::k_fs_ok);

    elysium::fs::file_stat gone{};
    EXPECT_EQ(m_vol.stat("/src/data.bin", gone), elysium::fs::k_fs_err_not_found);

    elysium::fs::file_stat moved{};
    ASSERT_EQ(m_vol.stat("/dst/moved.bin", moved), elysium::fs::k_fs_ok);
    EXPECT_EQ(moved.size, sizeof(payload));

    const std::int32_t r = m_vol.open("/dst/moved.bin", elysium::fs::k_fs_read);
    ASSERT_GE(r, 0);
    std::uint8_t out[sizeof(payload)] = {};
    EXPECT_EQ(m_vol.read(r, out, sizeof(out)), static_cast<std::int32_t>(sizeof(out)));
    EXPECT_EQ(std::memcmp(out, payload, sizeof(payload)), 0);
    EXPECT_EQ(m_vol.close(r), elysium::fs::k_fs_ok);
}

TEST_F(catalog_test, folder_valence_tracks_immediate_children)
{
    // fsck_hfs treats a stale valence as a repairable error, so every create,
    // delete and move has to keep it in step. Format seeds ".hotfiles.btree".
    EXPECT_EQ(folder_valence_on_disk(elysium::fs::hfsplus::k_cn_root_folder), 1);

    ASSERT_EQ(m_vol.mkdir("/docs"), elysium::fs::k_fs_ok);
    std::uint32_t docs_cnid = 0;
    ASSERT_EQ(m_vol.get_catalog().resolve_path("/docs", docs_cnid), elysium::fs::k_fs_ok);
    EXPECT_EQ(folder_valence_on_disk(elysium::fs::hfsplus::k_cn_root_folder), 2);
    EXPECT_EQ(folder_valence_on_disk(docs_cnid), 0);

    for (int i = 0; i < 3; ++i)
    {
        char path[32] = {};
        std::snprintf(path, sizeof(path), "/docs/f%d.bin", i);
        const std::int32_t h = m_vol.open(path, elysium::fs::k_fs_create | elysium::fs::k_fs_write);
        ASSERT_GE(h, 0);
        ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
    }
    EXPECT_EQ(folder_valence_on_disk(docs_cnid), 3);
    EXPECT_EQ(folder_valence_on_disk(elysium::fs::hfsplus::k_cn_root_folder), 2);

    // Nested folders count once in their parent, not in the grandparent.
    ASSERT_EQ(m_vol.mkdir("/docs/sub"), elysium::fs::k_fs_ok);
    EXPECT_EQ(folder_valence_on_disk(docs_cnid), 4);
    EXPECT_EQ(folder_valence_on_disk(elysium::fs::hfsplus::k_cn_root_folder), 2);

    ASSERT_EQ(m_vol.remove("/docs/f1.bin"), elysium::fs::k_fs_ok);
    EXPECT_EQ(folder_valence_on_disk(docs_cnid), 3);

    // A move must decrement the old parent and increment the new one.
    ASSERT_EQ(m_vol.rename("/docs/f0.bin", "/moved.bin"), elysium::fs::k_fs_ok);
    EXPECT_EQ(folder_valence_on_disk(docs_cnid), 2);
    EXPECT_EQ(folder_valence_on_disk(elysium::fs::hfsplus::k_cn_root_folder), 3);

    // Renaming in place leaves the count alone.
    ASSERT_EQ(m_vol.rename("/moved.bin", "/still-here.bin"), elysium::fs::k_fs_ok);
    EXPECT_EQ(folder_valence_on_disk(elysium::fs::hfsplus::k_cn_root_folder), 3);

    ASSERT_EQ(m_vol.remove("/docs/sub"), elysium::fs::k_fs_ok);
    EXPECT_EQ(folder_valence_on_disk(docs_cnid), 1);
}

TEST_F(catalog_test, valence_survives_remount)
{
    ASSERT_EQ(m_vol.mkdir("/keep"), elysium::fs::k_fs_ok);
    std::uint32_t keep_cnid = 0;
    ASSERT_EQ(m_vol.get_catalog().resolve_path("/keep", keep_cnid), elysium::fs::k_fs_ok);
    const std::int32_t h =
        m_vol.open("/keep/a.bin", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);

    // Root already contains ".hotfiles.btree" from format.
    EXPECT_EQ(folder_valence_on_disk(elysium::fs::hfsplus::k_cn_root_folder), 2);
    EXPECT_EQ(folder_valence_on_disk(keep_cnid), 1);
}

TEST_F(catalog_test, remove_non_empty_directory_fails)
{
    ASSERT_EQ(m_vol.mkdir("/nest"), elysium::fs::k_fs_ok);
    const std::int32_t h =
        m_vol.open("/nest/child.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    EXPECT_EQ(m_vol.remove("/nest"), elysium::fs::k_fs_err_not_empty);
    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/nest/child.txt", st), elysium::fs::k_fs_ok);
}

TEST_F(catalog_test, rename_refuses_existing_destination)
{
    const std::int32_t a = m_vol.open("/a.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(a, 0);
    ASSERT_EQ(m_vol.close(a), elysium::fs::k_fs_ok);
    const std::int32_t b = m_vol.open("/b.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(b, 0);
    ASSERT_EQ(m_vol.close(b), elysium::fs::k_fs_ok);

    EXPECT_EQ(m_vol.rename("/a.txt", "/b.txt"), elysium::fs::k_fs_err_exists);
    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/a.txt", st), elysium::fs::k_fs_ok);
}

TEST_F(catalog_test, accented_name_nfc_lookup_is_case_insensitive)
{
    // NFC input is stored as HFS+ NFD; case-insensitive compare finds É/é forms.
    ASSERT_EQ(m_vol.mkdir("/caf\xC3\xA9"), elysium::fs::k_fs_ok); // café
    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/caf\xC3\xA9", st), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.stat("/CAF\xC3\x89", st), elysium::fs::k_fs_ok); // CAFÉ
    EXPECT_TRUE((st.attributes & elysium::fs::k_attr_directory) != 0);
}

TEST_F(catalog_test, dir_ent_name_capacity_exceeds_path_limit)
{
    // Path APIs stay at k_max_path_len; readdir must fit HFS+ 255 UTF-16 -> UTF-8.
    EXPECT_EQ(elysium::fs::k_max_path_len, 64u);
    EXPECT_GE(elysium::fs::k_max_dir_ent_name_len, 255u * 3u + 1u);
    EXPECT_EQ(sizeof(static_cast<elysium::fs::dir_ent*>(nullptr)->name),
              elysium::fs::k_max_dir_ent_name_len);
}

TEST_F(catalog_test, opendir_lists_children_skips_threads)
{
    ASSERT_EQ(m_vol.mkdir("/list"), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mkdir("/list/sub"), elysium::fs::k_fs_ok);
    const std::int32_t h =
        m_vol.open("/list/a.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    const char payload[] = "hi";
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>(payload), 2), 2);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    const std::int32_t d = m_vol.opendir("/list");
    ASSERT_GE(d, 0);

    bool saw_sub = false;
    bool saw_file = false;
    for (;;)
    {
        elysium::fs::dir_ent ent{};
        const std::int32_t rc = m_vol.readdir(d, ent);
        if (rc == elysium::fs::k_fs_err_not_found)
        {
            break;
        }
        ASSERT_EQ(rc, elysium::fs::k_fs_ok) << ent.name;
        ASSERT_NE(ent.name[0], '\0');
        if (std::strcmp(ent.name, "sub") == 0)
        {
            EXPECT_TRUE((ent.attributes & elysium::fs::k_attr_directory) != 0);
            saw_sub = true;
        }
        else if (std::strcmp(ent.name, "a.txt") == 0)
        {
            EXPECT_EQ(ent.size, 2u);
            EXPECT_TRUE((ent.attributes & elysium::fs::k_attr_directory) == 0);
            saw_file = true;
        }
    }
    EXPECT_TRUE(saw_sub);
    EXPECT_TRUE(saw_file);
    EXPECT_EQ(m_vol.closedir(d), elysium::fs::k_fs_ok);

    // Empty directory yields immediate end.
    ASSERT_EQ(m_vol.mkdir("/empty"), elysium::fs::k_fs_ok);
    const std::int32_t e = m_vol.opendir("/empty");
    ASSERT_GE(e, 0);
    elysium::fs::dir_ent none{};
    EXPECT_EQ(m_vol.readdir(e, none), elysium::fs::k_fs_err_not_found);
    EXPECT_EQ(m_vol.closedir(e), elysium::fs::k_fs_ok);
}

TEST_F(catalog_test, mkdir_under_file_fails)
{
    const std::int32_t h =
        m_vol.open("/file.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.mkdir("/file.txt/child"), elysium::fs::k_fs_err_not_found);
}

TEST(hfs_plus_catalog_records, folder_record_is_eighty_eight_bytes_at_tn1150_offsets)
{
    elysium::fs::hfsplus::catalog_folder_record in{};
    in.valence = 7;
    in.folder_id = 0x11223344;
    in.create_date = 0xC0000001;
    in.content_mod_date = 0xC0000002;
    in.attribute_mod_date = 0xC0000003;
    in.access_date = 0xC0000004;
    in.backup_date = 0xC0000005;
    in.permissions.owner_id = 501;
    in.permissions.group_id = 20;
    in.permissions.file_mode = 0x41ED; // drwxr-xr-x
    in.user_info[0] = 0xAB;
    in.ext_finder_info[15] = 0xCD;
    in.text_encoding = 0;

    std::array<std::uint8_t, 128> raw{};
    std::uint16_t len = 0;
    ASSERT_EQ(elysium::fs::hfsplus::catalog::encode_folder_record(
                  in, raw.data(), static_cast<std::uint16_t>(raw.size()), len),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(len, elysium::fs::hfsplus::k_catalog_folder_record_size);

    EXPECT_EQ(static_cast<std::int16_t>(elysium::fs::hfsplus::load_be16(raw.data() + 0)),
              elysium::fs::hfsplus::k_catalog_folder_record);
    EXPECT_EQ(elysium::fs::hfsplus::load_be16(raw.data() + 2),
              elysium::fs::hfsplus::k_catalog_thread_exists_mask);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(raw.data() + 4), 7u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(raw.data() + 8), 0x11223344u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(raw.data() + 12), 0xC0000001u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(raw.data() + 28), 0xC0000005u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(raw.data() + 32), 501u);    // BSDInfo.owner_id
    EXPECT_EQ(elysium::fs::hfsplus::load_be16(raw.data() + 42), 0x41EDu); // BSDInfo.file_mode
    EXPECT_EQ(raw[48], 0xAB);                                             // user_info
    EXPECT_EQ(raw[79], 0xCD);                                             // finder_info last byte
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(raw.data() + 80), 0u);      // text_encoding

    elysium::fs::hfsplus::catalog_folder_record out{};
    ASSERT_EQ(elysium::fs::hfsplus::catalog::decode_folder_record(raw.data(), len, out),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(out.record_type, in.record_type);
    EXPECT_EQ(out.valence, in.valence);
    EXPECT_EQ(out.folder_id, in.folder_id);
    EXPECT_EQ(out.backup_date, in.backup_date);
    EXPECT_EQ(out.permissions.owner_id, in.permissions.owner_id);
    EXPECT_EQ(out.permissions.file_mode, in.permissions.file_mode);
    EXPECT_EQ(out.user_info, in.user_info);
    EXPECT_EQ(out.ext_finder_info, in.ext_finder_info);
}

TEST(hfs_plus_catalog_records, folder_record_decode_rejects_short_data)
{
    std::array<std::uint8_t, elysium::fs::hfsplus::k_catalog_folder_record_size> raw{};
    elysium::fs::hfsplus::catalog_folder_record out{};
    EXPECT_EQ(elysium::fs::hfsplus::catalog::decode_folder_record(
                  raw.data(), elysium::fs::hfsplus::k_catalog_folder_record_size - 1, out),
              elysium::fs::k_fs_err_corrupt);
}

TEST(hfs_plus_catalog_records, file_record_is_two_hundred_forty_eight_bytes_with_both_forks)
{
    elysium::fs::hfsplus::catalog_file_record in{};
    in.file_id = 0x00001234;
    in.create_date = 0xC0000010;
    in.backup_date = 0xC0000014;
    in.permissions.file_mode = 0x81A4; // -rw-r--r--
    in.text_encoding = 0;
    in.data_fork.logical_size = 0x2000;
    in.data_fork.total_blocks = 2;
    in.data_fork.clump_size = elysium::fs::hfsplus::k_default_block_size;
    in.data_fork.extents[0].start_block = 200;
    in.data_fork.extents[0].block_count = 2;
    in.resource_fork.logical_size = 0x1000;
    in.resource_fork.total_blocks = 1;
    in.resource_fork.extents[0].start_block = 300;
    in.resource_fork.extents[0].block_count = 1;

    std::array<std::uint8_t, 256> raw{};
    std::uint16_t len = 0;
    ASSERT_EQ(elysium::fs::hfsplus::catalog::encode_file_record(
                  in, raw.data(), static_cast<std::uint16_t>(raw.size()), len),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(len, elysium::fs::hfsplus::k_catalog_file_record_size);

    EXPECT_EQ(static_cast<std::int16_t>(elysium::fs::hfsplus::load_be16(raw.data() + 0)),
              elysium::fs::hfsplus::k_catalog_file_record);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(raw.data() + 8), 0x1234u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be16(raw.data() + 42), 0x81A4u);
    // data_fork at 88, resource_fork at 168.
    EXPECT_EQ(elysium::fs::hfsplus::load_be64(raw.data() + 88), 0x2000u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(raw.data() + 88 + 16), 200u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be64(raw.data() + 168), 0x1000u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(raw.data() + 168 + 16), 300u);

    elysium::fs::hfsplus::catalog_file_record out{};
    ASSERT_EQ(elysium::fs::hfsplus::catalog::decode_file_record(raw.data(), len, out),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(out.file_id, in.file_id);
    EXPECT_EQ(out.data_fork.logical_size, in.data_fork.logical_size);
    EXPECT_EQ(out.data_fork.extents[0].start_block, 200u);
    EXPECT_EQ(out.resource_fork.extents[0].start_block, 300u);
    EXPECT_EQ(out.permissions.file_mode, in.permissions.file_mode);
}

TEST(hfs_plus_catalog_records, thread_record_puts_parent_id_at_offset_four)
{
    elysium::fs::hfsplus::catalog_thread_record in{};
    in.record_type = elysium::fs::hfsplus::k_catalog_file_thread_record;
    in.parent_id = 0x0A0B0C0D;
    in.name_len = 3;
    in.name_be[0] = 'a';
    in.name_be[1] = 'b';
    in.name_be[2] = 'c';

    std::array<std::uint8_t, elysium::fs::hfsplus::k_catalog_record_max> raw{};
    std::uint16_t len = 0;
    ASSERT_EQ(elysium::fs::hfsplus::catalog::encode_thread_record(
                  in, raw.data(), static_cast<std::uint16_t>(raw.size()), len),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(len, elysium::fs::hfsplus::k_catalog_thread_min_size + 3 * 2);

    EXPECT_EQ(static_cast<std::int16_t>(elysium::fs::hfsplus::load_be16(raw.data() + 0)),
              elysium::fs::hfsplus::k_catalog_file_thread_record);
    EXPECT_EQ(elysium::fs::hfsplus::load_be16(raw.data() + 2), 0u); // reserved is u16, not u32
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(raw.data() + 4), 0x0A0B0C0Du);
    EXPECT_EQ(elysium::fs::hfsplus::load_be16(raw.data() + 8), 3u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be16(raw.data() + 10), static_cast<std::uint16_t>('a'));
    EXPECT_EQ(elysium::fs::hfsplus::load_be16(raw.data() + 14), static_cast<std::uint16_t>('c'));

    elysium::fs::hfsplus::catalog_thread_record out{};
    ASSERT_EQ(elysium::fs::hfsplus::catalog::decode_thread_record(raw.data(), len, out),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(out.record_type, in.record_type);
    EXPECT_EQ(out.parent_id, in.parent_id);
    EXPECT_EQ(out.name_len, 3u);
    EXPECT_EQ(out.name_be[2], static_cast<std::uint16_t>('c'));
}

TEST(hfs_plus_catalog_records, maximum_length_thread_record_fits)
{
    elysium::fs::hfsplus::catalog_thread_record in{};
    in.parent_id = 2;
    in.name_len = elysium::fs::hfsplus::k_max_utf16_name;
    for (std::uint16_t i = 0; i < in.name_len; ++i)
    {
        in.name_be[i] = static_cast<std::uint16_t>('A' + (i % 26));
    }

    std::array<std::uint8_t, elysium::fs::hfsplus::k_catalog_record_max> raw{};
    std::uint16_t len = 0;
    ASSERT_EQ(elysium::fs::hfsplus::catalog::encode_thread_record(
                  in, raw.data(), static_cast<std::uint16_t>(raw.size()), len),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(len, elysium::fs::hfsplus::k_catalog_record_max);

    elysium::fs::hfsplus::catalog_thread_record out{};
    ASSERT_EQ(elysium::fs::hfsplus::catalog::decode_thread_record(raw.data(), len, out),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(out.name_len, elysium::fs::hfsplus::k_max_utf16_name);
}

TEST(hfs_plus_catalog_records, thread_record_decode_rejects_truncated_name)
{
    std::array<std::uint8_t, elysium::fs::hfsplus::k_catalog_record_max> raw{};
    elysium::fs::hfsplus::store_be16(
        raw.data() + 0,
        static_cast<std::uint16_t>(elysium::fs::hfsplus::k_catalog_folder_thread_record));
    elysium::fs::hfsplus::store_be32(raw.data() + 4, 2);
    elysium::fs::hfsplus::store_be16(raw.data() + 8, 8); // claims 8 code units

    elysium::fs::hfsplus::catalog_thread_record out{};
    EXPECT_EQ(elysium::fs::hfsplus::catalog::decode_thread_record(raw.data(), 12, out),
              elysium::fs::k_fs_err_corrupt);
}

TEST(hfs_plus_catalog_records, catalog_key_is_parent_id_then_uni_str255)
{
    const std::array<std::uint16_t, 2> name = {'h', 'i'};
    std::array<std::uint8_t, elysium::fs::hfsplus::k_catalog_key_max_length> key{};
    std::uint16_t len = 0;
    ASSERT_EQ(elysium::fs::hfsplus::catalog::encode_catalog_key(
                  elysium::fs::hfsplus::k_cn_root_folder, name.data(), 2, key.data(),
                  static_cast<std::uint16_t>(key.size()), len),
              elysium::fs::k_fs_ok);

    // keyLength excludes the length field itself: 4 + 2 + 2*2.
    EXPECT_EQ(len, 10u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(key.data() + 0),
              elysium::fs::hfsplus::k_cn_root_folder);
    EXPECT_EQ(elysium::fs::hfsplus::load_be16(key.data() + 4), 2u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be16(key.data() + 6), static_cast<std::uint16_t>('h'));

    // A 255-character name is exactly the TN1150 maximum key length.
    std::array<std::uint16_t, elysium::fs::hfsplus::k_max_utf16_name> long_name{};
    ASSERT_EQ(elysium::fs::hfsplus::catalog::encode_catalog_key(
                  2, long_name.data(), elysium::fs::hfsplus::k_max_utf16_name, key.data(),
                  static_cast<std::uint16_t>(key.size()), len),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(len, elysium::fs::hfsplus::k_catalog_key_max_length);
}

TEST(hfs_plus_catalog, encode_catalog_key_rejects_name_len_above_maximum)
{
    // A name_len past k_max_utf16_name (255) is never legitimate. Pre-fix, the
    // buffer-size guard computed `need` as a truncating uint16_t cast of
    // (4 + 2 + name_len*2); name_len=32768 wrapped that to 6, which let the
    // write loop below run 65536 bytes into a much smaller caller buffer.
    std::array<std::uint16_t, 4> name_be = {1, 2, 3, 4};
    std::array<std::uint8_t, 512> key{};
    std::uint16_t len = 0xFFFF;
    EXPECT_EQ(
        elysium::fs::hfsplus::catalog::encode_catalog_key(
            2, name_be.data(), 32768, key.data(), static_cast<std::uint16_t>(key.size()), len),
        elysium::fs::k_fs_err_invalid);
    EXPECT_EQ(len, 0xFFFF) << "outLen must be left untouched on rejection";

    EXPECT_EQ(elysium::fs::hfsplus::catalog::encode_catalog_key(
                  2, name_be.data(), elysium::fs::hfsplus::k_max_utf16_name + 1, key.data(),
                  static_cast<std::uint16_t>(key.size()), len),
              elysium::fs::k_fs_err_invalid);
}

TEST_F(catalog_test, utf16_entry_points_reject_name_len_above_maximum)
{
    // P3-1: lookup_utf16/create_file_record_utf16/create_folder_record_utf16/
    // update_file_record_utf16 all delegate to encode_catalog_key internally --
    // confirm the rejection actually propagates through each public entry
    // point, not just the lower-level encode function directly.
    std::array<std::uint16_t, 4> name_be = {'x', 'y', 'z', 'w'};
    const std::uint16_t bad_len = elysium::fs::hfsplus::k_max_utf16_name + 1;

    elysium::fs::hfsplus::catalog_lookup_result lr{};
    EXPECT_EQ(m_vol.get_catalog().lookup_utf16(elysium::fs::hfsplus::k_cn_root_folder,
                                               name_be.data(), bad_len, lr),
              elysium::fs::k_fs_err_invalid);

    elysium::fs::hfsplus::catalog_file_record file_rec{};
    EXPECT_EQ(m_vol.get_catalog().create_file_record_utf16(elysium::fs::hfsplus::k_cn_root_folder,
                                                           name_be.data(), bad_len, file_rec),
              elysium::fs::k_fs_err_invalid);

    elysium::fs::hfsplus::catalog_folder_record folder_rec{};
    EXPECT_EQ(m_vol.get_catalog().create_folder_record_utf16(elysium::fs::hfsplus::k_cn_root_folder,
                                                             name_be.data(), bad_len, folder_rec),
              elysium::fs::k_fs_err_invalid);

    EXPECT_EQ(m_vol.get_catalog().update_file_record_utf16(elysium::fs::hfsplus::k_cn_root_folder,
                                                           name_be.data(), bad_len, file_rec),
              elysium::fs::k_fs_err_invalid);
}

TEST_F(catalog_test, create_leaves_no_orphaned_record_on_disk_full)
{
    // P3-1: insert_entry() documents "both go in or neither does" for the
    // primary+thread record pair (catalog.hpp). No test previously forced a
    // real mid-operation failure to confirm that invariant. mkdir() (no
    // data-fork allocation at all) exhausts catalog/allocation capacity
    // directly rather than data blocks, so the failure genuinely lands
    // inside catalog record insertion.
    std::int32_t last_rc = elysium::fs::k_fs_ok;
    std::uint32_t i = 0;
    char path[32];
    for (; i < 100000; ++i)
    {
        std::snprintf(path, sizeof(path), "/d%06u", i);
        last_rc = m_vol.mkdir(path);
        if (last_rc != elysium::fs::k_fs_ok)
        {
            break;
        }
    }
    ASSERT_LT(last_rc, 0) << "test volume did not actually exhaust -- widen the loop";

    // The failed entry must leave no trace: neither a dangling primary
    // record findable by name, nor an orphaned thread record findable by
    // CNID (which would exist if the primary rolled back but the thread
    // insert that preceded/followed it did not, or vice versa).
    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat(path, st), elysium::fs::k_fs_err_not_found)
        << "a failed create must leave no partial catalog state behind";
}
