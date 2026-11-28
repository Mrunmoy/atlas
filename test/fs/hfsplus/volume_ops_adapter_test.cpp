// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/file_system.hpp"
#include "mock_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

namespace
{
const fs::volume_ops* hfs_ops()
{
    return fs::backend(fs::file_system_type::hfs_plus);
}

class volume_ops_adapter_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        test::init_mock_disk(2048);
        ASSERT_NE(hfs_ops(), nullptr);
        ASSERT_EQ(hfs_ops()->bind(&test::g_mock_block_dev), fs::k_fs_ok);
    }

    void TearDown() override
    {
        if (hfs_ops() != nullptr)
        {
            (void)hfs_ops()->unmount();
        }
    }

    void format_and_mount()
    {
        ASSERT_EQ(hfs_ops()->format(), fs::k_fs_ok);
        ASSERT_EQ(hfs_ops()->mount(), fs::k_fs_ok);
    }
};
} // namespace

TEST(volume_ops_adapter, backend_registered)
{
    ASSERT_NE(fs::backend(fs::file_system_type::hfs_plus), nullptr);
}

TEST(volume_ops_adapter, parse_hfs_plus_type)
{
    fs::file_system_type type = fs::file_system_type::fat;
    EXPECT_EQ(fs::parse_file_system_type("hfsplus", &type), fs::k_fs_ok);
    EXPECT_EQ(type, fs::file_system_type::hfs_plus);
}

TEST_F(volume_ops_adapter_test, format_mount_create_write_read)
{
    format_and_mount();

    const std::int32_t h = hfs_ops()->open("/note.txt", fs::k_fs_create | fs::k_fs_write | fs::k_fs_read);
    ASSERT_GE(h, 0);

    const char payload[] = "volume-ops-hfs";
    EXPECT_EQ(hfs_ops()->write(h, reinterpret_cast<const std::uint8_t*>(payload),
                              static_cast<std::uint32_t>(sizeof(payload) - 1)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(hfs_ops()->seek(h, 0, fs::k_seek_set), 0);

    char buf[32] = {};
    EXPECT_EQ(hfs_ops()->read(h, reinterpret_cast<std::uint8_t*>(buf), sizeof(buf)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_STREQ(buf, payload);
    EXPECT_EQ(hfs_ops()->close(h), fs::k_fs_ok);
}

TEST_F(volume_ops_adapter_test, mkdir_stat_remove)
{
    format_and_mount();
    EXPECT_EQ(hfs_ops()->mkdir("/logs"), fs::k_fs_ok);

    fs::file_stat st{};
    EXPECT_EQ(hfs_ops()->stat("/logs", &st), fs::k_fs_ok);
    EXPECT_TRUE((st.attributes & fs::k_attr_directory) != 0);

    const std::int32_t h = hfs_ops()->open("/logs/event.txt", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);
    const char c = '!';
    ASSERT_EQ(hfs_ops()->write(h, reinterpret_cast<const std::uint8_t*>(&c), 1), 1);
    ASSERT_EQ(hfs_ops()->close(h), fs::k_fs_ok);

    EXPECT_EQ(hfs_ops()->remove("/logs/event.txt"), fs::k_fs_ok);
    EXPECT_EQ(hfs_ops()->stat("/logs/event.txt", &st), fs::k_fs_err_not_found);
}

TEST_F(volume_ops_adapter_test, free_space_reports_bytes)
{
    format_and_mount();
    std::uint32_t free_bytes = 0;
    EXPECT_EQ(hfs_ops()->free_space(&free_bytes), fs::k_fs_ok);
    EXPECT_GT(free_bytes, 0u);
}

TEST_F(volume_ops_adapter_test, data_persists_across_remount)
{
    format_and_mount();

    std::int32_t h = hfs_ops()->open("/persist.dat", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);
    const std::uint8_t bytes[] = {0x01, 0x02, 0x03};
    ASSERT_EQ(hfs_ops()->write(h, bytes, sizeof(bytes)), static_cast<std::int32_t>(sizeof(bytes)));
    ASSERT_EQ(hfs_ops()->close(h), fs::k_fs_ok);
    ASSERT_EQ(hfs_ops()->unmount(), fs::k_fs_ok);

    ASSERT_EQ(hfs_ops()->mount(), fs::k_fs_ok);
    h = hfs_ops()->open("/persist.dat", fs::k_fs_read);
    ASSERT_GE(h, 0);
    std::uint8_t out[3] = {};
    EXPECT_EQ(hfs_ops()->read(h, out, sizeof(out)), 3);
    EXPECT_EQ(std::memcmp(out, bytes, sizeof(bytes)), 0);
    EXPECT_EQ(hfs_ops()->close(h), fs::k_fs_ok);
}

TEST_F(volume_ops_adapter_test, opendir_readdir_closedir_lists_entries)
{
    // P3-16: opendir/readdir/closedir were never exercised through the
    // VolumeOps dispatch table -- kAll HFS+ test files construct their own
    // standalone HfsPlusVolume and bypass this table entirely, so a
    // positional wiring mistake in kHfsPlusOps (several adjacent fields
    // share the same function-pointer signature) would go undetected.
    format_and_mount();
    ASSERT_EQ(hfs_ops()->mkdir("/listme"), fs::k_fs_ok);
    const std::int32_t h = hfs_ops()->open("/listme/a.txt", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(hfs_ops()->close(h), fs::k_fs_ok);

    const std::int32_t dh = hfs_ops()->opendir("/listme");
    ASSERT_GE(dh, 0);

    bool saw_file = false;
    for (int i = 0; i < 10; ++i)
    {
        fs::dir_ent ent{};
        const std::int32_t rr = hfs_ops()->readdir(dh, &ent);
        if (rr == fs::k_fs_err_not_found)
        {
            break;
        }
        ASSERT_EQ(rr, fs::k_fs_ok);
        if (std::strcmp(ent.name, "a.txt") == 0)
        {
            saw_file = true;
        }
    }
    EXPECT_TRUE(saw_file);
    EXPECT_EQ(hfs_ops()->closedir(dh), fs::k_fs_ok);
}

TEST_F(volume_ops_adapter_test, xattr_set_get_list_remove_round_trip)
{
    format_and_mount();
    const std::int32_t h = hfs_ops()->open("/xattr.txt", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(hfs_ops()->close(h), fs::k_fs_ok);

    const char* name = "user.comment";
    const char payload[] = "via-volumeops";
    ASSERT_EQ(hfs_ops()->setxattr("/xattr.txt", name, reinterpret_cast<const std::uint8_t*>(payload),
                                 static_cast<std::uint32_t>(sizeof(payload) - 1)),
              fs::k_fs_ok);

    std::array<std::uint8_t, 32> buf{};
    EXPECT_EQ(
        hfs_ops()->getxattr("/xattr.txt", name, buf.data(), static_cast<std::uint32_t>(buf.size())),
        static_cast<std::int32_t>(sizeof(payload) - 1));

    std::array<char, 64> list_buf{};
    const std::int32_t list_len = hfs_ops()->listxattr("/xattr.txt", list_buf.data(),
                                                     static_cast<std::uint32_t>(list_buf.size()));
    ASSERT_GT(list_len, 0);
    EXPECT_STREQ(list_buf.data(), name);

    EXPECT_EQ(hfs_ops()->removexattr("/xattr.txt", name), fs::k_fs_ok);
    EXPECT_EQ(hfs_ops()->getxattr("/xattr.txt", name, nullptr, 0), fs::k_fs_err_not_found);
}

TEST_F(volume_ops_adapter_test, symlink_readlink_and_link_work_through_dispatch_table)
{
    format_and_mount();
    const std::int32_t h = hfs_ops()->open("/target.txt", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(hfs_ops()->close(h), fs::k_fs_ok);

    ASSERT_EQ(hfs_ops()->symlink("target.txt", "/sym"), fs::k_fs_ok);
    std::array<char, 32> link_buf{};
    EXPECT_GT(
        hfs_ops()->readlink("/sym", link_buf.data(), static_cast<std::uint32_t>(link_buf.size())), 0);
    EXPECT_STREQ(link_buf.data(), "target.txt");

    ASSERT_EQ(hfs_ops()->link("/target.txt", "/hardlink.txt"), fs::k_fs_ok);
    fs::file_stat st{};
    EXPECT_EQ(hfs_ops()->stat("/hardlink.txt", &st), fs::k_fs_ok);
}

TEST_F(volume_ops_adapter_test, chmod_chown_round_trip_through_dispatch_table)
{
    format_and_mount();
    const std::int32_t h = hfs_ops()->open("/perms.txt", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(hfs_ops()->close(h), fs::k_fs_ok);

    EXPECT_EQ(hfs_ops()->chmod("/perms.txt", 0640), fs::k_fs_ok);
    EXPECT_EQ(hfs_ops()->chown("/perms.txt", 501, 20), fs::k_fs_ok);

    fs::file_stat st{};
    ASSERT_EQ(hfs_ops()->stat("/perms.txt", &st), fs::k_fs_ok);
    EXPECT_EQ(st.mode & 0777u, 0640u);
    EXPECT_EQ(st.uid, 501u);
    EXPECT_EQ(st.gid, 20u);
}
