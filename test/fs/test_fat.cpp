// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/fat.hpp"
#include "mock_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

// ── fixture ──────────────────────────────────────────────────
class fat_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        elysium::test::init_mock_disk(16384); // 8MB disk, enough for FAT16
        elysium::fs::init(&elysium::test::g_mock_block_dev);
    }

    void TearDown() override
    {
        const std::int32_t unmounted = elysium::fs::unmount();
        EXPECT_TRUE(unmounted == elysium::fs::k_fs_ok ||
                    unmounted == elysium::fs::k_fs_err_not_mounted);
    }

    // Format and mount for tests that need a working filesystem
    void format_and_mount()
    {
        ASSERT_EQ(elysium::fs::format(), elysium::fs::k_fs_ok);
        ASSERT_EQ(elysium::fs::mount(), elysium::fs::k_fs_ok);
    }

    static std::uint16_t read_le16(std::uint32_t offset)
    {
        return static_cast<std::uint16_t>(
            static_cast<std::uint16_t>(elysium::test::g_mock_disk.storage[offset]) |
            (static_cast<std::uint16_t>(elysium::test::g_mock_disk.storage[offset + 1]) << 8));
    }

    static std::uint32_t root_dir_start_sector()
    {
        const std::uint16_t reserved_sectors = read_le16(14);
        const std::uint8_t fat_count = elysium::test::g_mock_disk.storage[16];
        const std::uint16_t fat_sectors = read_le16(22);
        return reserved_sectors + static_cast<std::uint32_t>(fat_count) * fat_sectors;
    }
};

// ---- Init / Mount tests ----

// ── cases ────────────────────────────────────────────────────
TEST_F(fat_test, mount_without_format_fails)
{
    // Raw disk has no valid boot sector
    EXPECT_NE(elysium::fs::mount(), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, format_small_disk)
{
    EXPECT_EQ(elysium::fs::format(), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, format_and_mount)
{
    EXPECT_EQ(elysium::fs::format(), elysium::fs::k_fs_ok);
    EXPECT_EQ(elysium::fs::mount(), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, unmount_without_mount)
{
    EXPECT_EQ(elysium::fs::unmount(), elysium::fs::k_fs_err_not_mounted);
}

TEST_F(fat_test, mount_then_unmount)
{
    format_and_mount();
    EXPECT_EQ(elysium::fs::unmount(), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, double_unmount)
{
    format_and_mount();
    EXPECT_EQ(elysium::fs::unmount(), elysium::fs::k_fs_ok);
    EXPECT_EQ(elysium::fs::unmount(), elysium::fs::k_fs_err_not_mounted);
}

TEST_F(fat_test, unmount_reports_close_error)
{
    format_and_mount();

    const std::int32_t h =
        elysium::fs::open("/dirty.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);

    // First write allocates the cluster and updates the dirent successfully.
    const char seed[] = "seed";
    ASSERT_EQ(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(seed),
                                 static_cast<std::uint32_t>(sizeof(seed) - 1)),
              static_cast<std::int32_t>(sizeof(seed) - 1));

    // Second write: data sector succeeds, size flush to the directory fails,
    // leaving the handle dirty so unmount's close reports I/O error.
    elysium::test::g_mock_disk.write_error_at = static_cast<std::int32_t>(root_dir_start_sector());
    const char payload[] = "pending-flush";
    ASSERT_GT(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(payload),
                                 static_cast<std::uint32_t>(sizeof(payload) - 1)),
              0);
    EXPECT_EQ(elysium::fs::unmount(), elysium::fs::k_fs_err_io);
    elysium::test::g_mock_disk.write_error_at = -1;
}

// ---- Boot sector validation ----

TEST_F(fat_test, mount_corrupt_signature)
{
    ASSERT_EQ(elysium::fs::format(), elysium::fs::k_fs_ok);

    // Corrupt the boot sector signature
    elysium::test::g_mock_disk.storage[510] = 0x00;
    elysium::test::g_mock_disk.storage[511] = 0x00;

    EXPECT_EQ(elysium::fs::mount(), elysium::fs::k_fs_err_corrupt);
}

TEST_F(fat_test, mount_rejects_non_power_of_two_sectors_per_cluster)
{
    ASSERT_EQ(elysium::fs::format(), elysium::fs::k_fs_ok);

    elysium::test::g_mock_disk.storage[13] = 3;

    EXPECT_EQ(elysium::fs::mount(), elysium::fs::k_fs_err_corrupt);
}

TEST_F(fat_test, mount_rejects_bpb_larger_than_block_device)
{
    ASSERT_EQ(elysium::fs::format(), elysium::fs::k_fs_ok);

    elysium::test::g_mock_disk.sector_count = 1024;

    EXPECT_EQ(elysium::fs::mount(), elysium::fs::k_fs_err_corrupt);
}

TEST_F(fat_test, format_large_disk_fat32)
{
    elysium::test::init_mock_disk(70000); // ~35MB -> smallest FAT32 (data_clusters >= 65525)
    elysium::fs::init(&elysium::test::g_mock_block_dev);

    EXPECT_EQ(elysium::fs::format(), elysium::fs::k_fs_ok);
    EXPECT_EQ(elysium::fs::mount(), elysium::fs::k_fs_ok);
}

// ---- File creation and open ----

TEST_F(fat_test, open_non_existent_file_without_create)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open("/test.txt", elysium::fs::k_fs_read);
    EXPECT_EQ(h, elysium::fs::k_fs_err_not_found);
}

TEST_F(fat_test, open_without_read_or_write_flags_fails)
{
    format_and_mount();

    EXPECT_EQ(elysium::fs::open("/bad.txt", elysium::fs::k_fs_create),
              elysium::fs::k_fs_err_invalid);
}

TEST_F(fat_test, create_and_open_file)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/test.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    EXPECT_GE(h, 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, open_existing_file)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/test.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);

    // Reopen without create flag
    h = elysium::fs::open("/test.txt", elysium::fs::k_fs_read);
    EXPECT_GE(h, 0);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, close_invalid_handle)
{
    format_and_mount();

    EXPECT_EQ(elysium::fs::close(-1), elysium::fs::k_fs_err_invalid);
    EXPECT_EQ(elysium::fs::close(99), elysium::fs::k_fs_err_invalid);
}

TEST_F(fat_test, double_close)
{
    format_and_mount();

    std::int32_t h =
        elysium::fs::open("/test.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_err_invalid);
}

TEST_F(fat_test, close_keeps_handle_open_when_dirty_flush_fails)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/flush.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char first = 'x';
    ASSERT_EQ(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(&first), 1), 1);
    ASSERT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);

    h = elysium::fs::open("/flush.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(elysium::fs::seek(h, 0, elysium::fs::k_seek_end), 1);

    const char second = 'y';
    const std::uint32_t root_sector = root_dir_start_sector();
    elysium::test::g_mock_disk.write_error_at = static_cast<std::int32_t>(root_sector);

    EXPECT_EQ(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(&second), 1), 1);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_err_io);

    elysium::test::g_mock_disk.write_error_at = -1;
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

// ---- Write and Read ----

TEST_F(fat_test, write_and_read_small)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/hello.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "Hello, FAT!";
    std::int32_t written = elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(msg),
                                              static_cast<std::uint32_t>(std::strlen(msg)));
    EXPECT_EQ(written, static_cast<std::int32_t>(std::strlen(msg)));

    // Seek back to start
    EXPECT_EQ(elysium::fs::seek(h, 0, elysium::fs::k_seek_set), 0);

    // Read back
    std::array<std::uint8_t, 64> buf{};
    std::int32_t bytes_read = elysium::fs::read(h, buf.data(), 64);
    EXPECT_EQ(bytes_read, static_cast<std::int32_t>(std::strlen(msg)));
    EXPECT_EQ(std::memcmp(buf.data(), msg, std::strlen(msg)), 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, read_at_eof)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/empty.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 16> buf{};
    EXPECT_EQ(elysium::fs::read(h, buf.data(), 16), 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, write_sector_boundary)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/big.bin", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    // Write exactly 512 bytes (one sector)
    std::array<std::uint8_t, 512> data;
    for (std::uint32_t i = 0; i < 512; ++i)
    {
        data[i] = static_cast<std::uint8_t>(i & 0xFF);
    }

    EXPECT_EQ(elysium::fs::write(h, data.data(), 512), 512);

    // Seek back and read
    EXPECT_EQ(elysium::fs::seek(h, 0, elysium::fs::k_seek_set), 0);

    std::array<std::uint8_t, 512> read_buf{};
    EXPECT_EQ(elysium::fs::read(h, read_buf.data(), 512), 512);
    EXPECT_EQ(std::memcmp(data.data(), read_buf.data(), 512), 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, seek_to_exact_cluster_boundary_then_write_extends_chain)
{
    format_and_mount();

    const std::uint32_t cluster_size =
        static_cast<std::uint32_t>(elysium::test::g_mock_disk.storage[13]) *
        elysium::fs::k_sector_size;

    std::int32_t h = elysium::fs::open(
        "/eof.bin", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    std::vector<std::uint8_t> data(cluster_size, 0x5a);
    ASSERT_EQ(elysium::fs::write(h, data.data(), cluster_size),
              static_cast<std::int32_t>(cluster_size));

    ASSERT_EQ(elysium::fs::seek(h, 0, elysium::fs::k_seek_end),
              static_cast<std::int32_t>(cluster_size));
    const std::uint8_t tail = 0xa5;
    EXPECT_EQ(elysium::fs::write(h, &tail, 1), 1);

    ASSERT_EQ(
        elysium::fs::seek(h, static_cast<std::int32_t>(cluster_size), elysium::fs::k_seek_set),
        static_cast<std::int32_t>(cluster_size));
    std::uint8_t read_back = 0;
    EXPECT_EQ(elysium::fs::read(h, &read_back, 1), 1);
    EXPECT_EQ(read_back, tail);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, write_multiple_sectors)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/multi.bin", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    // Write 2048 bytes (4 sectors worth)
    std::array<std::uint8_t, 2048> data;
    for (std::uint32_t i = 0; i < 2048; ++i)
    {
        data[i] = static_cast<std::uint8_t>((i * 7 + 3) & 0xFF);
    }

    EXPECT_EQ(elysium::fs::write(h, data.data(), 2048), 2048);

    // Seek back and read
    EXPECT_EQ(elysium::fs::seek(h, 0, elysium::fs::k_seek_set), 0);

    std::array<std::uint8_t, 2048> read_buf{};
    EXPECT_EQ(elysium::fs::read(h, read_buf.data(), 2048), 2048);
    EXPECT_EQ(std::memcmp(data.data(), read_buf.data(), 2048), 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, write_close_reopen_read)
{
    format_and_mount();

    const char* msg = "Persistent data!";
    std::uint32_t len = static_cast<std::uint32_t>(std::strlen(msg));

    // Write and close
    {
        std::int32_t h =
            elysium::fs::open("/persist.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                                  elysium::fs::k_fs_create);
        ASSERT_GE(h, 0);
        EXPECT_EQ(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(msg), len),
                  static_cast<std::int32_t>(len));
        EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
    }

    // Reopen and read
    {
        std::int32_t h = elysium::fs::open("/persist.txt", elysium::fs::k_fs_read);
        ASSERT_GE(h, 0);

        std::array<std::uint8_t, 64> buf{};
        EXPECT_EQ(elysium::fs::read(h, buf.data(), 64), static_cast<std::int32_t>(len));
        EXPECT_EQ(std::memcmp(buf.data(), msg, len), 0);
        EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
    }
}

// ---- Seek tests ----

TEST_F(fat_test, seek_set)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/seek.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "0123456789";
    EXPECT_GE(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(msg), 10), 0);

    EXPECT_EQ(elysium::fs::seek(h, 5, elysium::fs::k_seek_set), 5);

    std::array<std::uint8_t, 5> buf{};
    EXPECT_EQ(elysium::fs::read(h, buf.data(), 5), 5);
    EXPECT_EQ(std::memcmp(buf.data(), "56789", 5), 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, seek_cur)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/seek.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "ABCDEFGHIJ";
    EXPECT_GE(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(msg), 10), 0);
    EXPECT_EQ(elysium::fs::seek(h, 0, elysium::fs::k_seek_set), elysium::fs::k_fs_ok);

    // Read 3 bytes
    std::array<std::uint8_t, 3> buf{};
    EXPECT_GE(elysium::fs::read(h, buf.data(), 3), 0);

    // Seek forward 2 from current (skip DE, now at F)
    EXPECT_EQ(elysium::fs::seek(h, 2, elysium::fs::k_seek_cur), 5);

    std::array<std::uint8_t, 5> buf2{};
    EXPECT_EQ(elysium::fs::read(h, buf2.data(), 5), 5);
    EXPECT_EQ(std::memcmp(buf2.data(), "FGHIJ", 5), 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, seek_end)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/seek.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "ABCDE";
    EXPECT_GE(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(msg), 5), 0);

    // Seek to 2 bytes before end
    EXPECT_EQ(elysium::fs::seek(h, -2, elysium::fs::k_seek_end), 3);

    std::array<std::uint8_t, 2> buf{};
    EXPECT_EQ(elysium::fs::read(h, buf.data(), 2), 2);
    EXPECT_EQ(std::memcmp(buf.data(), "DE", 2), 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, seek_before_start_fails)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/seek.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    EXPECT_LT(elysium::fs::seek(h, -1, elysium::fs::k_seek_set), 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

// ---- Stat tests ----

TEST_F(fat_test, stat_existing_file)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/info.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "some data here";
    EXPECT_GE(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(msg),
                                 static_cast<std::uint32_t>(std::strlen(msg))),
              0);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);

    elysium::fs::file_stat st;
    EXPECT_EQ(elysium::fs::stat("/info.txt", &st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.size, std::strlen(msg));
    EXPECT_EQ(st.attributes & elysium::fs::k_attr_directory, 0);
}

TEST_F(fat_test, stat_non_existent)
{
    format_and_mount();

    elysium::fs::file_stat st;
    EXPECT_EQ(elysium::fs::stat("/nope.txt", &st), elysium::fs::k_fs_err_not_found);
}

TEST_F(fat_test, stat_root)
{
    format_and_mount();

    elysium::fs::file_stat st;
    EXPECT_EQ(elysium::fs::stat("/", &st), elysium::fs::k_fs_ok);
    EXPECT_NE(st.attributes & elysium::fs::k_attr_directory, 0);
}

// ---- Directory tests ----

TEST_F(fat_test, mkdir_and_stat)
{
    format_and_mount();

    EXPECT_EQ(elysium::fs::mkdir("/mydir"), elysium::fs::k_fs_ok);

    elysium::fs::file_stat st;
    EXPECT_EQ(elysium::fs::stat("/mydir", &st), elysium::fs::k_fs_ok);
    EXPECT_NE(st.attributes & elysium::fs::k_attr_directory, 0);
}

TEST_F(fat_test, mkdir_already_exists)
{
    format_and_mount();

    EXPECT_EQ(elysium::fs::mkdir("/mydir"), elysium::fs::k_fs_ok);
    EXPECT_EQ(elysium::fs::mkdir("/mydir"), elysium::fs::k_fs_err_exists);
}

TEST_F(fat_test, create_file_in_subdir)
{
    format_and_mount();

    EXPECT_EQ(elysium::fs::mkdir("/sub"), elysium::fs::k_fs_ok);

    std::int32_t h =
        elysium::fs::open("/sub/test.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                               elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "subdir file";
    EXPECT_GE(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(msg),
                                 static_cast<std::uint32_t>(std::strlen(msg))),
              0);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);

    // Read back
    h = elysium::fs::open("/sub/test.txt", elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 64> buf{};
    std::int32_t n = elysium::fs::read(h, buf.data(), 64);
    EXPECT_EQ(n, static_cast<std::int32_t>(std::strlen(msg)));
    EXPECT_EQ(std::memcmp(buf.data(), msg, std::strlen(msg)), 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, nested_directories)
{
    format_and_mount();

    EXPECT_EQ(elysium::fs::mkdir("/a"), elysium::fs::k_fs_ok);
    EXPECT_EQ(elysium::fs::mkdir("/a/b"), elysium::fs::k_fs_ok);

    std::int32_t h =
        elysium::fs::open("/a/b/deep.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                               elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);

    elysium::fs::file_stat st;
    EXPECT_EQ(elysium::fs::stat("/a/b/deep.txt", &st), elysium::fs::k_fs_ok);
}

// ---- Remove tests ----

TEST_F(fat_test, remove_file)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open("/rm.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                                      elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);
    const char* msg = "delete me";
    EXPECT_GE(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(msg),
                                 static_cast<std::uint32_t>(std::strlen(msg))),
              0);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);

    EXPECT_EQ(elysium::fs::remove("/rm.txt"), elysium::fs::k_fs_ok);

    elysium::fs::file_stat st;
    EXPECT_EQ(elysium::fs::stat("/rm.txt", &st), elysium::fs::k_fs_err_not_found);
}

TEST_F(fat_test, remove_open_file_fails)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/open.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    EXPECT_EQ(elysium::fs::remove("/open.txt"), elysium::fs::k_fs_err_invalid);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
    EXPECT_EQ(elysium::fs::remove("/open.txt"), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, remove_rejects_cyclic_cluster_chain)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/cycle.bin", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);
    const std::uint8_t data = 0x42;
    ASSERT_EQ(elysium::fs::write(h, &data, 1), 1);
    ASSERT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);

    const std::uint32_t fat_entry_offset = elysium::fs::k_sector_size + 2u * sizeof(std::uint16_t);
    elysium::test::g_mock_disk.storage[fat_entry_offset] = 2;
    elysium::test::g_mock_disk.storage[fat_entry_offset + 1] = 0;

    EXPECT_EQ(elysium::fs::remove("/cycle.bin"), elysium::fs::k_fs_err_corrupt);
}

TEST_F(fat_test, remove_non_existent)
{
    format_and_mount();

    EXPECT_EQ(elysium::fs::remove("/ghost.txt"), elysium::fs::k_fs_err_not_found);
}

TEST_F(fat_test, remove_empty_dir)
{
    format_and_mount();

    EXPECT_EQ(elysium::fs::mkdir("/rmdir"), elysium::fs::k_fs_ok);
    EXPECT_EQ(elysium::fs::remove("/rmdir"), elysium::fs::k_fs_ok);

    elysium::fs::file_stat st;
    EXPECT_EQ(elysium::fs::stat("/rmdir", &st), elysium::fs::k_fs_err_not_found);
}

TEST_F(fat_test, remove_non_empty_dir_fails)
{
    format_and_mount();

    EXPECT_EQ(elysium::fs::mkdir("/full"), elysium::fs::k_fs_ok);

    std::int32_t h =
        elysium::fs::open("/full/file.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                                elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);

    EXPECT_EQ(elysium::fs::remove("/full"), elysium::fs::k_fs_err_not_empty);
}

// ---- Truncate tests ----

TEST_F(fat_test, truncate_on_open)
{
    format_and_mount();

    // Write some data
    std::int32_t h = elysium::fs::open(
        "/trunc.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);
    const char* msg = "long data here";
    EXPECT_GE(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(msg),
                                 static_cast<std::uint32_t>(std::strlen(msg))),
              0);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);

    // Reopen with truncate
    h = elysium::fs::open("/trunc.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                            elysium::fs::k_fs_trunc);
    ASSERT_GE(h, 0);

    // File should be empty
    std::array<std::uint8_t, 64> buf{};
    EXPECT_EQ(elysium::fs::read(h, buf.data(), 64), 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);

    elysium::fs::file_stat st;
    EXPECT_EQ(elysium::fs::stat("/trunc.txt", &st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.size, 0u);
}

// ---- Append tests ----

TEST_F(fat_test, append_to_file)
{
    format_and_mount();

    // Create and write
    std::int32_t h = elysium::fs::open(
        "/app.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);
    const char* part1 = "Hello";
    EXPECT_GE(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(part1), 5), 0);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);

    // Reopen with append
    h = elysium::fs::open("/app.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                          elysium::fs::k_fs_append);
    ASSERT_GE(h, 0);
    const char* part2 = " World";
    EXPECT_GE(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(part2), 6), 0);

    // Seek to start and read all
    EXPECT_EQ(elysium::fs::seek(h, 0, elysium::fs::k_seek_set), elysium::fs::k_fs_ok);
    std::array<std::uint8_t, 64> buf{};
    std::int32_t n = elysium::fs::read(h, buf.data(), 64);
    EXPECT_EQ(n, 11);
    EXPECT_EQ(std::memcmp(buf.data(), "Hello World", 11), 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

// ---- Free space test ----

TEST_F(fat_test, free_space_decreases_after_write)
{
    format_and_mount();

    std::uint32_t free_before = 0;
    ASSERT_EQ(elysium::fs::free_space(&free_before), elysium::fs::k_fs_ok);
    EXPECT_GT(free_before, 0u);

    // Create a file with some data
    std::int32_t h = elysium::fs::open(
        "/space.bin", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 512> data;
    data.fill(0xAA);
    EXPECT_GE(elysium::fs::write(h, data.data(), 512), 0);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);

    std::uint32_t free_after = 0;
    ASSERT_EQ(elysium::fs::free_space(&free_after), elysium::fs::k_fs_ok);
    EXPECT_LT(free_after, free_before);
}

TEST_F(fat_test, free_space_null_output_fails_invalid)
{
    format_and_mount();

    EXPECT_EQ(elysium::fs::free_space(nullptr), elysium::fs::k_fs_err_invalid);
}

// ---- Multiple files ----

TEST_F(fat_test, multiple_files_simultaneous)
{
    format_and_mount();

    std::int32_t h1 = elysium::fs::open(
        "/f1.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    std::int32_t h2 = elysium::fs::open(
        "/f2.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h1, 0);
    ASSERT_GE(h2, 0);
    EXPECT_NE(h1, h2);

    const char* m1 = "file one";
    const char* m2 = "file two";
    EXPECT_GE(elysium::fs::write(h1, reinterpret_cast<const std::uint8_t*>(m1), 8), 0);
    EXPECT_GE(elysium::fs::write(h2, reinterpret_cast<const std::uint8_t*>(m2), 8), 0);

    // Read back each
    EXPECT_EQ(elysium::fs::seek(h1, 0, elysium::fs::k_seek_set), elysium::fs::k_fs_ok);
    EXPECT_EQ(elysium::fs::seek(h2, 0, elysium::fs::k_seek_set), elysium::fs::k_fs_ok);

    std::array<std::uint8_t, 16> buf1{};
    std::array<std::uint8_t, 16> buf2{};
    EXPECT_EQ(elysium::fs::read(h1, buf1.data(), 16), 8);
    EXPECT_EQ(elysium::fs::read(h2, buf2.data(), 16), 8);
    EXPECT_EQ(std::memcmp(buf1.data(), m1, 8), 0);
    EXPECT_EQ(std::memcmp(buf2.data(), m2, 8), 0);

    EXPECT_EQ(elysium::fs::close(h1), elysium::fs::k_fs_ok);
    EXPECT_EQ(elysium::fs::close(h2), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, max_open_files_exceeded)
{
    format_and_mount();

    std::array<std::int32_t, elysium::fs::k_max_open_files> handles;
    for (std::uint32_t i = 0; i < elysium::fs::k_max_open_files; ++i)
    {
        char name[16];
        std::snprintf(name, sizeof(name), "/f%u.txt", i);
        handles[i] = elysium::fs::open(name, elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                                 elysium::fs::k_fs_create);
        ASSERT_GE(handles[i], 0) << "Failed to open file " << i;
    }

    // One more should fail
    std::int32_t h =
        elysium::fs::open("/toomany.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                              elysium::fs::k_fs_create);
    EXPECT_EQ(h, elysium::fs::k_fs_err_no_handle);

    // Close all
    for (auto fh : handles)
    {
        EXPECT_EQ(elysium::fs::close(fh), elysium::fs::k_fs_ok);
    }
}

// ---- Case insensitive ----

TEST_F(fat_test, case_insensitive_names)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/Test.Txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);
    const char* msg = "case test";
    EXPECT_GE(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(msg), 9), 0);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);

    // Should find with different case (FAT stores uppercase)
    elysium::fs::file_stat st;
    EXPECT_EQ(elysium::fs::stat("/TEST.TXT", &st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.size, 9u);
}

// ---- Error path tests ----

TEST_F(fat_test, read_error_during_mount)
{
    ASSERT_EQ(elysium::fs::format(), elysium::fs::k_fs_ok);

    // Make sector 0 unreadable
    elysium::test::g_mock_disk.read_error_at = 0;

    EXPECT_EQ(elysium::fs::mount(), elysium::fs::k_fs_err_io);
}

TEST_F(fat_test, write_with_read_only_flags)
{
    format_and_mount();

    std::int32_t h =
        elysium::fs::open("/ro.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "no write";
    EXPECT_LT(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(msg), 8), 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, read_with_write_only_flags)
{
    format_and_mount();

    std::int32_t h =
        elysium::fs::open("/wo.txt", elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 16> buf{};
    EXPECT_LT(elysium::fs::read(h, buf.data(), 16), 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, operations_when_not_mounted)
{
    EXPECT_LT(elysium::fs::open("/file.txt", elysium::fs::k_fs_read), 0);

    elysium::fs::file_stat st;
    EXPECT_LT(elysium::fs::stat("/file.txt", &st), 0);

    EXPECT_LT(elysium::fs::mkdir("/dir"), 0);
    EXPECT_LT(elysium::fs::remove("/file.txt"), 0);
}

TEST_F(fat_test, invalid_path)
{
    format_and_mount();

    EXPECT_LT(elysium::fs::open(nullptr, elysium::fs::k_fs_read), 0);
    EXPECT_LT(elysium::fs::open("no_slash", elysium::fs::k_fs_read), 0);
}

TEST_F(fat_test, mock_block_device_rejects_null_buffer_for_non_zero_transfers)
{
    EXPECT_LT(elysium::test::mock_read(0, nullptr, 1), 0);
    EXPECT_LT(elysium::test::mock_write(0, nullptr, 1), 0);
}

TEST_F(fat_test, illegal_fat83_characters_fail)
{
    format_and_mount();

    EXPECT_EQ(elysium::fs::open("/bad+.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                                 elysium::fs::k_fs_create),
              elysium::fs::k_fs_err_invalid);
    EXPECT_EQ(elysium::fs::mkdir("/bad:name"), elysium::fs::k_fs_err_invalid);
}

// ---- FAT32 specific tests ----

TEST_F(fat_test, fat32_create_and_read_file)
{
    elysium::test::init_mock_disk(70000); // ~35MB -> smallest FAT32 (data_clusters >= 65525)
    elysium::fs::init(&elysium::test::g_mock_block_dev);

    ASSERT_EQ(elysium::fs::format(), elysium::fs::k_fs_ok);
    ASSERT_EQ(elysium::fs::mount(), elysium::fs::k_fs_ok);

    std::int32_t h = elysium::fs::open(
        "/fat32.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "FAT32 works!";
    EXPECT_GE(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(msg),
                                 static_cast<std::uint32_t>(std::strlen(msg))),
              0);

    EXPECT_EQ(elysium::fs::seek(h, 0, elysium::fs::k_seek_set), elysium::fs::k_fs_ok);

    std::array<std::uint8_t, 64> buf{};
    std::int32_t n = elysium::fs::read(h, buf.data(), 64);
    EXPECT_EQ(n, static_cast<std::int32_t>(std::strlen(msg)));
    EXPECT_EQ(std::memcmp(buf.data(), msg, std::strlen(msg)), 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
    EXPECT_EQ(elysium::fs::unmount(), elysium::fs::k_fs_ok);
}

TEST_F(fat_test, fat32_mkdir_and_file_in_subdir)
{
    elysium::test::init_mock_disk(70000); // ~35MB -> smallest FAT32 (data_clusters >= 65525)
    elysium::fs::init(&elysium::test::g_mock_block_dev);

    ASSERT_EQ(elysium::fs::format(), elysium::fs::k_fs_ok);
    ASSERT_EQ(elysium::fs::mount(), elysium::fs::k_fs_ok);

    EXPECT_EQ(elysium::fs::mkdir("/logs"), elysium::fs::k_fs_ok);

    std::int32_t h =
        elysium::fs::open("/logs/crash.log", elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                                 elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);
    const char* data = "crash data";
    EXPECT_GE(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(data), 10), 0);
    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);

    elysium::fs::file_stat st;
    EXPECT_EQ(elysium::fs::stat("/logs/crash.log", &st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.size, 10u);

    EXPECT_EQ(elysium::fs::unmount(), elysium::fs::k_fs_ok);
}

// ---- Large file spanning clusters ----

TEST_F(fat_test, large_file_multiple_clusters)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open(
        "/large.bin", elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create);
    ASSERT_GE(h, 0);

    // Write 4096 bytes (spans multiple clusters on a small disk)
    std::array<std::uint8_t, 4096> data;
    for (std::uint32_t i = 0; i < 4096; ++i)
    {
        data[i] = static_cast<std::uint8_t>(i & 0xFF);
    }

    std::int32_t written = elysium::fs::write(h, data.data(), 4096);
    EXPECT_EQ(written, 4096);

    // Verify
    EXPECT_EQ(elysium::fs::seek(h, 0, elysium::fs::k_seek_set), elysium::fs::k_fs_ok);
    std::array<std::uint8_t, 4096> read_buf{};
    std::int32_t n = elysium::fs::read(h, read_buf.data(), 4096);
    EXPECT_EQ(n, 4096);
    EXPECT_EQ(std::memcmp(data.data(), read_buf.data(), 4096), 0);

    EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
}

// ---- Remount persistence ----

TEST_F(fat_test, data_persists_across_remount)
{
    format_and_mount();

    // Write a file
    {
        std::int32_t h =
            elysium::fs::open("/keep.txt", elysium::fs::k_fs_read | elysium::fs::k_fs_write |
                                               elysium::fs::k_fs_create);
        ASSERT_GE(h, 0);
        const char* msg = "survive remount";
        EXPECT_GE(elysium::fs::write(h, reinterpret_cast<const std::uint8_t*>(msg), 15), 0);
        EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
    }

    // Unmount and remount (disk image is still in memory)
    ASSERT_EQ(elysium::fs::unmount(), elysium::fs::k_fs_ok);
    elysium::fs::init(&elysium::test::g_mock_block_dev);
    ASSERT_EQ(elysium::fs::mount(), elysium::fs::k_fs_ok);

    // Read back
    {
        std::int32_t h = elysium::fs::open("/keep.txt", elysium::fs::k_fs_read);
        ASSERT_GE(h, 0);

        std::array<std::uint8_t, 64> buf{};
        std::int32_t n = elysium::fs::read(h, buf.data(), 64);
        EXPECT_EQ(n, 15);
        EXPECT_EQ(std::memcmp(buf.data(), "survive remount", 15), 0);
        EXPECT_EQ(elysium::fs::close(h), elysium::fs::k_fs_ok);
    }
}

// ---- Opening root dir as file should fail ----

TEST_F(fat_test, open_root_dir_as_file_fails)
{
    format_and_mount();

    std::int32_t h = elysium::fs::open("/", elysium::fs::k_fs_read);
    EXPECT_LT(h, 0);
}

// ---- Opening a directory as a file should fail ----

TEST_F(fat_test, open_directory_as_file_fails)
{
    format_and_mount();

    EXPECT_EQ(elysium::fs::mkdir("/adir"), elysium::fs::k_fs_ok);

    std::int32_t h = elysium::fs::open("/adir", elysium::fs::k_fs_read);
    EXPECT_EQ(h, elysium::fs::k_fs_err_is_dir);
}
