// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/file_system.hpp"
#include "mock_block_device.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>

namespace
{
const fs::volume_ops* ops()
{
    return fs::backend(fs::file_system_type::little_fs);
}

class little_fs_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        test::init_mock_disk(16384);
        ASSERT_NE(ops(), nullptr);
        ASSERT_EQ(ops()->bind(&test::g_mock_block_dev), fs::k_fs_ok);
    }

    void TearDown() override
    {
        if (ops() != nullptr)
        {
            (void)ops()->unmount();
        }
    }

    void format_and_mount()
    {
        ASSERT_EQ(ops()->format(), fs::k_fs_ok);
        ASSERT_EQ(ops()->mount(), fs::k_fs_ok);
    }
};
} // namespace

TEST_F(little_fs_test, mount_without_format_fails)
{
    EXPECT_NE(ops()->mount(), fs::k_fs_ok);
}

TEST_F(little_fs_test, format_and_mount)
{
    EXPECT_EQ(ops()->format(), fs::k_fs_ok);
    EXPECT_EQ(ops()->mount(), fs::k_fs_ok);
}

TEST_F(little_fs_test, unmount_without_mount)
{
    EXPECT_EQ(ops()->unmount(), fs::k_fs_err_not_mounted);
}

TEST_F(little_fs_test, mount_then_unmount)
{
    format_and_mount();
    EXPECT_EQ(ops()->unmount(), fs::k_fs_ok);
}

TEST_F(little_fs_test, unmount_reports_close_error)
{
    format_and_mount();

    const std::int32_t h = ops()->open("/dirty.txt", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);
    const char payload[] = "pending-sync";
    ASSERT_EQ(ops()->write(h, reinterpret_cast<const std::uint8_t*>(payload),
                           static_cast<std::uint32_t>(sizeof(payload) - 1)),
              static_cast<std::int32_t>(sizeof(payload) - 1));

    test::g_mock_disk.fail_all_writes = true;
    EXPECT_EQ(ops()->unmount(), fs::k_fs_err_io);
    test::g_mock_disk.fail_all_writes = false;
}

TEST_F(little_fs_test, create_write_read)
{
    format_and_mount();

    const std::int32_t h = ops()->open("/note.txt", fs::k_fs_create | fs::k_fs_write | fs::k_fs_read);
    ASSERT_GE(h, 0);

    const char payload[] = "hello-littlefs";
    EXPECT_EQ(ops()->write(h, reinterpret_cast<const std::uint8_t*>(payload),
                           static_cast<std::uint32_t>(sizeof(payload) - 1)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(ops()->seek(h, 0, fs::k_seek_set), 0);

    char buf[32] = {};
    EXPECT_EQ(ops()->read(h, reinterpret_cast<std::uint8_t*>(buf), sizeof(buf)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_STREQ(buf, payload);
    EXPECT_EQ(ops()->close(h), fs::k_fs_ok);
}

TEST_F(little_fs_test, data_persists_across_remount)
{
    format_and_mount();

    std::int32_t h = ops()->open("/persist.bin", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);
    const std::uint8_t bytes[] = {0x11, 0x22, 0x33, 0x44};
    ASSERT_EQ(ops()->write(h, bytes, sizeof(bytes)), static_cast<std::int32_t>(sizeof(bytes)));
    ASSERT_EQ(ops()->close(h), fs::k_fs_ok);
    ASSERT_EQ(ops()->unmount(), fs::k_fs_ok);

    ASSERT_EQ(ops()->mount(), fs::k_fs_ok);
    h = ops()->open("/persist.bin", fs::k_fs_read);
    ASSERT_GE(h, 0);
    std::uint8_t out[4] = {};
    EXPECT_EQ(ops()->read(h, out, sizeof(out)), 4);
    EXPECT_EQ(std::memcmp(out, bytes, sizeof(bytes)), 0);
    EXPECT_EQ(ops()->close(h), fs::k_fs_ok);
}

TEST_F(little_fs_test, open_missing_without_create_fails)
{
    format_and_mount();
    EXPECT_EQ(ops()->open("/missing.txt", fs::k_fs_read), fs::k_fs_err_not_found);
}

TEST_F(little_fs_test, close_invalid_handle)
{
    format_and_mount();
    EXPECT_EQ(ops()->close(0), fs::k_fs_err_no_handle);
}

TEST_F(little_fs_test, seek_set_cur_end)
{
    format_and_mount();
    const std::int32_t h = ops()->open("/seek.bin", fs::k_fs_create | fs::k_fs_read | fs::k_fs_write);
    ASSERT_GE(h, 0);
    const std::uint8_t data[] = {0, 1, 2, 3, 4, 5, 6, 7};
    ASSERT_EQ(ops()->write(h, data, sizeof(data)), static_cast<std::int32_t>(sizeof(data)));

    EXPECT_EQ(ops()->seek(h, 2, fs::k_seek_set), 2);
    EXPECT_EQ(ops()->seek(h, 2, fs::k_seek_cur), 4);
    EXPECT_EQ(ops()->seek(h, 0, fs::k_seek_end), 8);
    EXPECT_LT(ops()->seek(h, -1, fs::k_seek_set), 0);
    EXPECT_EQ(ops()->close(h), fs::k_fs_ok);
}

TEST_F(little_fs_test, stat_file_and_dir)
{
    format_and_mount();
    ASSERT_EQ(ops()->mkdir("/logs"), fs::k_fs_ok);

    const std::int32_t h = ops()->open("/logs/a.txt", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);
    const std::uint8_t payload[] = {'x', 'y'};
    ASSERT_EQ(ops()->write(h, payload, sizeof(payload)), 2);
    ASSERT_EQ(ops()->close(h), fs::k_fs_ok);

    fs::file_stat st{};
    ASSERT_EQ(ops()->stat("/logs/a.txt", &st), fs::k_fs_ok);
    EXPECT_EQ(st.size, 2u);
    EXPECT_EQ(st.attributes & fs::k_attr_directory, 0);

    ASSERT_EQ(ops()->stat("/logs", &st), fs::k_fs_ok);
    EXPECT_EQ(st.attributes & fs::k_attr_directory, fs::k_attr_directory);
    EXPECT_EQ(st.size, 0u);
}

TEST_F(little_fs_test, mkdir_already_exists)
{
    format_and_mount();
    ASSERT_EQ(ops()->mkdir("/dup"), fs::k_fs_ok);
    EXPECT_EQ(ops()->mkdir("/dup"), fs::k_fs_err_exists);
}

TEST_F(little_fs_test, nested_directories)
{
    format_and_mount();
    ASSERT_EQ(ops()->mkdir("/a"), fs::k_fs_ok);
    ASSERT_EQ(ops()->mkdir("/a/b"), fs::k_fs_ok);
    const std::int32_t h = ops()->open("/a/b/c.txt", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);
    EXPECT_EQ(ops()->close(h), fs::k_fs_ok);
}

TEST_F(little_fs_test, remove_file_and_empty_dir)
{
    format_and_mount();
    ASSERT_EQ(ops()->mkdir("/tmp"), fs::k_fs_ok);
    const std::int32_t h = ops()->open("/tmp/x", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(ops()->close(h), fs::k_fs_ok);

    EXPECT_EQ(ops()->remove("/tmp"), fs::k_fs_err_not_empty);
    EXPECT_EQ(ops()->remove("/tmp/x"), fs::k_fs_ok);
    EXPECT_EQ(ops()->remove("/tmp"), fs::k_fs_ok);
    EXPECT_EQ(ops()->remove("/nope"), fs::k_fs_err_not_found);
}

TEST_F(little_fs_test, truncate_on_open)
{
    format_and_mount();
    std::int32_t h = ops()->open("/t.bin", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);
    const std::uint8_t first[] = {1, 2, 3, 4};
    ASSERT_EQ(ops()->write(h, first, sizeof(first)), 4);
    ASSERT_EQ(ops()->close(h), fs::k_fs_ok);

    h = ops()->open("/t.bin", fs::k_fs_write | fs::k_fs_trunc);
    ASSERT_GE(h, 0);
    const std::uint8_t second[] = {9};
    ASSERT_EQ(ops()->write(h, second, sizeof(second)), 1);
    ASSERT_EQ(ops()->close(h), fs::k_fs_ok);

    fs::file_stat st{};
    ASSERT_EQ(ops()->stat("/t.bin", &st), fs::k_fs_ok);
    EXPECT_EQ(st.size, 1u);
}

TEST_F(little_fs_test, append_to_file)
{
    format_and_mount();
    std::int32_t h = ops()->open("/a.bin", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);
    const std::uint8_t a[] = {1, 2};
    ASSERT_EQ(ops()->write(h, a, sizeof(a)), 2);
    ASSERT_EQ(ops()->close(h), fs::k_fs_ok);

    h = ops()->open("/a.bin", fs::k_fs_write | fs::k_fs_append);
    ASSERT_GE(h, 0);
    const std::uint8_t b[] = {3, 4};
    ASSERT_EQ(ops()->write(h, b, sizeof(b)), 2);
    ASSERT_EQ(ops()->close(h), fs::k_fs_ok);

    fs::file_stat st{};
    ASSERT_EQ(ops()->stat("/a.bin", &st), fs::k_fs_ok);
    EXPECT_EQ(st.size, 4u);
}

TEST_F(little_fs_test, max_open_files_exceeded)
{
    format_and_mount();
    std::int32_t handles[fs::k_max_open_files];
    for (std::uint32_t i = 0; i < fs::k_max_open_files; ++i)
    {
        char name[16];
        std::snprintf(name, sizeof(name), "/f%lu", static_cast<unsigned long>(i));
        handles[i] = ops()->open(name, fs::k_fs_create | fs::k_fs_write);
        ASSERT_GE(handles[i], 0);
    }

    EXPECT_EQ(ops()->open("/overflow", fs::k_fs_create | fs::k_fs_write), fs::k_fs_err_no_handle);

    for (std::uint32_t i = 0; i < fs::k_max_open_files; ++i)
    {
        EXPECT_EQ(ops()->close(handles[i]), fs::k_fs_ok);
    }
}

TEST_F(little_fs_test, operations_when_not_mounted)
{
    EXPECT_EQ(ops()->open("/x", fs::k_fs_read), fs::k_fs_err_not_mounted);
    EXPECT_EQ(ops()->mkdir("/x"), fs::k_fs_err_not_mounted);
}

TEST_F(little_fs_test, open_directory_as_file_fails)
{
    format_and_mount();
    ASSERT_EQ(ops()->mkdir("/dir"), fs::k_fs_ok);
    EXPECT_EQ(ops()->open("/dir", fs::k_fs_read), fs::k_fs_err_is_dir);
}

TEST_F(little_fs_test, free_space_decreases_after_write)
{
    format_and_mount();
    std::uint32_t before = 0;
    ASSERT_EQ(ops()->free_space(&before), fs::k_fs_ok);

    const std::int32_t h = ops()->open("/big.bin", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);
    std::uint8_t chunk[512];
    std::memset(chunk, 0xA5, sizeof(chunk));
    for (int i = 0; i < 8; ++i)
    {
        ASSERT_EQ(ops()->write(h, chunk, sizeof(chunk)), 512);
    }
    ASSERT_EQ(ops()->close(h), fs::k_fs_ok);

    std::uint32_t after = 0;
    ASSERT_EQ(ops()->free_space(&after), fs::k_fs_ok);
    EXPECT_LT(after, before);
}

TEST_F(little_fs_test, bind_rejects_null_device)
{
    EXPECT_EQ(ops()->bind(nullptr), fs::k_fs_err_invalid);
}

TEST_F(little_fs_test, invalid_path)
{
    format_and_mount();
    EXPECT_EQ(ops()->open("", fs::k_fs_create | fs::k_fs_write), fs::k_fs_err_invalid);
    EXPECT_EQ(ops()->mkdir(""), fs::k_fs_err_invalid);
}

TEST_F(little_fs_test, relative_path_rejected)
{
    format_and_mount();
    fs::file_stat st{};
    EXPECT_EQ(ops()->open("rel.txt", fs::k_fs_create | fs::k_fs_write), fs::k_fs_err_invalid);
    EXPECT_EQ(ops()->mkdir("reldir"), fs::k_fs_err_invalid);
    EXPECT_EQ(ops()->stat("rel.txt", &st), fs::k_fs_err_invalid);
    EXPECT_EQ(ops()->remove("rel.txt"), fs::k_fs_err_invalid);
}

TEST_F(little_fs_test, open_without_read_or_write_flags_fails)
{
    format_and_mount();
    EXPECT_EQ(ops()->open("/bad.txt", 0), fs::k_fs_err_invalid);
    EXPECT_EQ(ops()->open("/bad.txt", fs::k_fs_create), fs::k_fs_err_invalid);
}

TEST_F(little_fs_test, truncate_on_read_only_open_does_not_destroy_data)
{
    format_and_mount();
    std::int32_t h = ops()->open("/keep.bin", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);
    const std::uint8_t first[] = {1, 2, 3, 4};
    ASSERT_EQ(ops()->write(h, first, sizeof(first)), 4);
    ASSERT_EQ(ops()->close(h), fs::k_fs_ok);

    h = ops()->open("/keep.bin", fs::k_fs_read | fs::k_fs_trunc);
    ASSERT_GE(h, 0);
    EXPECT_EQ(ops()->close(h), fs::k_fs_ok);

    fs::file_stat st{};
    ASSERT_EQ(ops()->stat("/keep.bin", &st), fs::k_fs_ok);
    EXPECT_EQ(st.size, 4u);
}

TEST_F(little_fs_test, write_with_read_only_flags_fails)
{
    format_and_mount();
    const std::int32_t h = ops()->open("/ro.txt", fs::k_fs_read | fs::k_fs_create);
    ASSERT_GE(h, 0);
    const char msg[] = "no write";
    EXPECT_EQ(ops()->write(h, reinterpret_cast<const std::uint8_t*>(msg), 8), fs::k_fs_err_invalid);
    EXPECT_EQ(ops()->close(h), fs::k_fs_ok);
}

TEST_F(little_fs_test, read_with_write_only_flags_fails)
{
    format_and_mount();
    const std::int32_t h = ops()->open("/wo.txt", fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);
    std::uint8_t buf[16] = {};
    EXPECT_EQ(ops()->read(h, buf, sizeof(buf)), fs::k_fs_err_invalid);
    EXPECT_EQ(ops()->close(h), fs::k_fs_ok);
}
