// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/fat.hpp"
#include "mock_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

class fat_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        test::init_mock_disk(16384); // 8MB disk, enough for FAT16
        fs::init(&test::g_mock_block_dev);
    }

    void TearDown() override
    {
        fs::unmount();
    }

    // Format and mount for tests that need a working filesystem
    void format_and_mount()
    {
        ASSERT_EQ(fs::format(), fs::k_fs_ok);
        ASSERT_EQ(fs::mount(), fs::k_fs_ok);
    }

    static std::uint16_t read_le16(std::uint32_t offset)
    {
        return static_cast<std::uint16_t>(test::g_mock_disk.storage[offset]) |
               static_cast<std::uint16_t>(test::g_mock_disk.storage[offset + 1]) << 8;
    }

    static std::uint32_t root_dir_start_sector()
    {
        const std::uint16_t reserved_sectors = read_le16(14);
        const std::uint8_t fat_count = test::g_mock_disk.storage[16];
        const std::uint16_t fat_sectors = read_le16(22);
        return reserved_sectors + static_cast<std::uint32_t>(fat_count) * fat_sectors;
    }
};

// ---- Init / Mount tests ----

TEST_F(fat_test, mount_without_format_fails)
{
    // Raw disk has no valid boot sector
    EXPECT_NE(fs::mount(), fs::k_fs_ok);
}

TEST_F(fat_test, format_small_disk)
{
    EXPECT_EQ(fs::format(), fs::k_fs_ok);
}

TEST_F(fat_test, format_and_mount)
{
    EXPECT_EQ(fs::format(), fs::k_fs_ok);
    EXPECT_EQ(fs::mount(), fs::k_fs_ok);
}

TEST_F(fat_test, unmount_without_mount)
{
    EXPECT_EQ(fs::unmount(), fs::k_fs_err_not_mounted);
}

TEST_F(fat_test, mount_then_unmount)
{
    format_and_mount();
    EXPECT_EQ(fs::unmount(), fs::k_fs_ok);
}

TEST_F(fat_test, double_unmount)
{
    format_and_mount();
    EXPECT_EQ(fs::unmount(), fs::k_fs_ok);
    EXPECT_EQ(fs::unmount(), fs::k_fs_err_not_mounted);
}

TEST_F(fat_test, unmount_reports_close_error)
{
    format_and_mount();

    const std::int32_t h = fs::open("/dirty.txt", fs::k_fs_create | fs::k_fs_write);
    ASSERT_GE(h, 0);

    // First write allocates the cluster and updates the dirent successfully.
    const char seed[] = "seed";
    ASSERT_EQ(fs::write(h, reinterpret_cast<const std::uint8_t*>(seed),
                        static_cast<std::uint32_t>(sizeof(seed) - 1)),
              static_cast<std::int32_t>(sizeof(seed) - 1));

    // Second write: data sector succeeds, size flush to the directory fails,
    // leaving the handle dirty so unmount's close reports I/O error.
    test::g_mock_disk.write_error_at = static_cast<std::int32_t>(root_dir_start_sector());
    const char payload[] = "pending-flush";
    ASSERT_GT(fs::write(h, reinterpret_cast<const std::uint8_t*>(payload),
                        static_cast<std::uint32_t>(sizeof(payload) - 1)),
              0);
    EXPECT_EQ(fs::unmount(), fs::k_fs_err_io);
    test::g_mock_disk.write_error_at = -1;
}

// ---- Boot sector validation ----

TEST_F(fat_test, mount_corrupt_signature)
{
    ASSERT_EQ(fs::format(), fs::k_fs_ok);

    // Corrupt the boot sector signature
    test::g_mock_disk.storage[510] = 0x00;
    test::g_mock_disk.storage[511] = 0x00;

    EXPECT_EQ(fs::mount(), fs::k_fs_err_corrupt);
}

TEST_F(fat_test, mount_rejects_non_power_of_two_sectors_per_cluster)
{
    ASSERT_EQ(fs::format(), fs::k_fs_ok);

    test::g_mock_disk.storage[13] = 3;

    EXPECT_EQ(fs::mount(), fs::k_fs_err_corrupt);
}

TEST_F(fat_test, mount_rejects_bpb_larger_than_block_device)
{
    ASSERT_EQ(fs::format(), fs::k_fs_ok);

    test::g_mock_disk.sector_count = 1024;

    EXPECT_EQ(fs::mount(), fs::k_fs_err_corrupt);
}

TEST_F(fat_test, format_large_disk_fat32)
{
    test::init_mock_disk(70000); // ~35MB -> smallest FAT32 (dataClusters >= 65525)
    fs::init(&test::g_mock_block_dev);

    EXPECT_EQ(fs::format(), fs::k_fs_ok);
    EXPECT_EQ(fs::mount(), fs::k_fs_ok);
}

// ---- File creation and open ----

TEST_F(fat_test, open_non_existent_file_without_create)
{
    format_and_mount();

    std::int32_t h = fs::open("/test.txt", fs::k_fs_read);
    EXPECT_EQ(h, fs::k_fs_err_not_found);
}

TEST_F(fat_test, open_without_read_or_write_flags_fails)
{
    format_and_mount();

    EXPECT_EQ(fs::open("/bad.txt", fs::k_fs_create), fs::k_fs_err_invalid);
}

TEST_F(fat_test, create_and_open_file)
{
    format_and_mount();

    std::int32_t h = fs::open("/test.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    EXPECT_GE(h, 0);

    EXPECT_EQ(fs::close(h), fs::k_fs_ok);
}

TEST_F(fat_test, open_existing_file)
{
    format_and_mount();

    std::int32_t h = fs::open("/test.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);
    EXPECT_EQ(fs::close(h), fs::k_fs_ok);

    // Reopen without create flag
    h = fs::open("/test.txt", fs::k_fs_read);
    EXPECT_GE(h, 0);
    EXPECT_EQ(fs::close(h), fs::k_fs_ok);
}

TEST_F(fat_test, close_invalid_handle)
{
    format_and_mount();

    EXPECT_EQ(fs::close(-1), fs::k_fs_err_invalid);
    EXPECT_EQ(fs::close(99), fs::k_fs_err_invalid);
}

TEST_F(fat_test, double_close)
{
    format_and_mount();

    std::int32_t h = fs::open("/test.txt", fs::k_fs_read | fs::k_fs_create);
    ASSERT_GE(h, 0);
    EXPECT_EQ(fs::close(h), fs::k_fs_ok);
    EXPECT_EQ(fs::close(h), fs::k_fs_err_invalid);
}

TEST_F(fat_test, close_keeps_handle_open_when_dirty_flush_fails)
{
    format_and_mount();

    std::int32_t h = fs::open("/flush.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char first = 'x';
    ASSERT_EQ(fs::write(h, reinterpret_cast<const std::uint8_t*>(&first), 1), 1);
    ASSERT_EQ(fs::close(h), fs::k_fs_ok);

    h = fs::open("/flush.txt", fs::k_fs_read | fs::k_fs_write);
    ASSERT_GE(h, 0);
    ASSERT_EQ(fs::seek(h, 0, fs::k_seek_end), 1);

    const char second = 'y';
    const std::uint32_t root_sector = root_dir_start_sector();
    test::g_mock_disk.write_error_at = static_cast<std::int32_t>(root_sector);

    EXPECT_EQ(fs::write(h, reinterpret_cast<const std::uint8_t*>(&second), 1), 1);
    EXPECT_EQ(fs::close(h), fs::k_fs_err_io);

    test::g_mock_disk.write_error_at = -1;
    EXPECT_EQ(fs::close(h), fs::k_fs_ok);
}

// ---- Write and Read ----

TEST_F(fat_test, write_and_read_small)
{
    format_and_mount();

    std::int32_t h = fs::open("/hello.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "Hello, FAT!";
    std::int32_t written = fs::write(h, reinterpret_cast<const std::uint8_t*>(msg),
                                     static_cast<std::uint32_t>(std::strlen(msg)));
    EXPECT_EQ(written, static_cast<std::int32_t>(std::strlen(msg)));

    // Seek back to start
    EXPECT_EQ(fs::seek(h, 0, fs::k_seek_set), 0);

    // Read back
    std::array<std::uint8_t, 64> buf{};
    std::int32_t bytes_read = fs::read(h, buf.data(), 64);
    EXPECT_EQ(bytes_read, static_cast<std::int32_t>(std::strlen(msg)));
    EXPECT_EQ(std::memcmp(buf.data(), msg, std::strlen(msg)), 0);

    EXPECT_EQ(fs::close(h), fs::k_fs_ok);
}

TEST_F(fat_test, read_at_eof)
{
    format_and_mount();

    std::int32_t h = fs::open("/empty.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 16> buf{};
    EXPECT_EQ(fs::read(h, buf.data(), 16), 0);

    EXPECT_EQ(fs::close(h), fs::k_fs_ok);
}

TEST_F(fat_test, write_sector_boundary)
{
    format_and_mount();

    std::int32_t h = fs::open("/big.bin", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    // Write exactly 512 bytes (one sector)
    std::array<std::uint8_t, 512> data;
    for (std::uint32_t i = 0; i < 512; ++i)
    {
        data[i] = static_cast<std::uint8_t>(i & 0xFF);
    }

    EXPECT_EQ(fs::write(h, data.data(), 512), 512);

    // Seek back and read
    EXPECT_EQ(fs::seek(h, 0, fs::k_seek_set), 0);

    std::array<std::uint8_t, 512> read_buf{};
    EXPECT_EQ(fs::read(h, read_buf.data(), 512), 512);
    EXPECT_EQ(std::memcmp(data.data(), read_buf.data(), 512), 0);

    EXPECT_EQ(fs::close(h), fs::k_fs_ok);
}

TEST_F(fat_test, seek_to_exact_cluster_boundary_then_write_extends_chain)
{
    format_and_mount();

    const std::uint32_t cluster_size =
        static_cast<std::uint32_t>(test::g_mock_disk.storage[13]) * fs::k_sector_size;

    std::int32_t h = fs::open("/eof.bin", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    std::vector<std::uint8_t> data(cluster_size, 0x5a);
    ASSERT_EQ(fs::write(h, data.data(), cluster_size), static_cast<std::int32_t>(cluster_size));

    ASSERT_EQ(fs::seek(h, 0, fs::k_seek_end), static_cast<std::int32_t>(cluster_size));
    const std::uint8_t tail = 0xa5;
    EXPECT_EQ(fs::write(h, &tail, 1), 1);

    ASSERT_EQ(fs::seek(h, static_cast<std::int32_t>(cluster_size), fs::k_seek_set),
              static_cast<std::int32_t>(cluster_size));
    std::uint8_t read_back = 0;
    EXPECT_EQ(fs::read(h, &read_back, 1), 1);
    EXPECT_EQ(read_back, tail);

    EXPECT_EQ(fs::close(h), fs::k_fs_ok);
}

TEST_F(fat_test, write_multiple_sectors)
{
    format_and_mount();

    std::int32_t h = fs::open("/multi.bin", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    // Write 2048 bytes (4 sectors worth)
    std::array<std::uint8_t, 2048> data;
    for (std::uint32_t i = 0; i < 2048; ++i)
    {
        data[i] = static_cast<std::uint8_t>((i * 7 + 3) & 0xFF);
    }

    EXPECT_EQ(fs::write(h, data.data(), 2048), 2048);

    // Seek back and read
    EXPECT_EQ(fs::seek(h, 0, fs::k_seek_set), 0);

    std::array<std::uint8_t, 2048> read_buf{};
    EXPECT_EQ(fs::read(h, read_buf.data(), 2048), 2048);
    EXPECT_EQ(std::memcmp(data.data(), read_buf.data(), 2048), 0);

    EXPECT_EQ(fs::close(h), fs::k_fs_ok);
}

TEST_F(fat_test, write_close_reopen_read)
{
    format_and_mount();

    const char* msg = "Persistent data!";
    std::uint32_t len = static_cast<std::uint32_t>(std::strlen(msg));

    // Write and close
    {
        std::int32_t h = fs::open("/persist.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
        ASSERT_GE(h, 0);
        EXPECT_EQ(fs::write(h, reinterpret_cast<const std::uint8_t*>(msg), len),
                  static_cast<std::int32_t>(len));
        EXPECT_EQ(fs::close(h), fs::k_fs_ok);
    }

    // Reopen and read
    {
        std::int32_t h = fs::open("/persist.txt", fs::k_fs_read);
        ASSERT_GE(h, 0);

        std::array<std::uint8_t, 64> buf{};
        EXPECT_EQ(fs::read(h, buf.data(), 64), static_cast<std::int32_t>(len));
        EXPECT_EQ(std::memcmp(buf.data(), msg, len), 0);
        EXPECT_EQ(fs::close(h), fs::k_fs_ok);
    }
}

// ---- Seek tests ----

TEST_F(fat_test, seek_set)
{
    format_and_mount();

    std::int32_t h = fs::open("/seek.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "0123456789";
    fs::write(h, reinterpret_cast<const std::uint8_t*>(msg), 10);

    EXPECT_EQ(fs::seek(h, 5, fs::k_seek_set), 5);

    std::array<std::uint8_t, 5> buf{};
    EXPECT_EQ(fs::read(h, buf.data(), 5), 5);
    EXPECT_EQ(std::memcmp(buf.data(), "56789", 5), 0);

    EXPECT_EQ(fs::close(h), fs::k_fs_ok);
}

TEST_F(fat_test, seek_cur)
{
    format_and_mount();

    std::int32_t h = fs::open("/seek.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "ABCDEFGHIJ";
    fs::write(h, reinterpret_cast<const std::uint8_t*>(msg), 10);
    fs::seek(h, 0, fs::k_seek_set);

    // Read 3 bytes
    std::array<std::uint8_t, 3> buf{};
    fs::read(h, buf.data(), 3);

    // Seek forward 2 from current (skip DE, now at F)
    EXPECT_EQ(fs::seek(h, 2, fs::k_seek_cur), 5);

    std::array<std::uint8_t, 5> buf2{};
    EXPECT_EQ(fs::read(h, buf2.data(), 5), 5);
    EXPECT_EQ(std::memcmp(buf2.data(), "FGHIJ", 5), 0);

    EXPECT_EQ(fs::close(h), fs::k_fs_ok);
}

TEST_F(fat_test, seek_end)
{
    format_and_mount();

    std::int32_t h = fs::open("/seek.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "ABCDE";
    fs::write(h, reinterpret_cast<const std::uint8_t*>(msg), 5);

    // Seek to 2 bytes before end
    EXPECT_EQ(fs::seek(h, -2, fs::k_seek_end), 3);

    std::array<std::uint8_t, 2> buf{};
    EXPECT_EQ(fs::read(h, buf.data(), 2), 2);
    EXPECT_EQ(std::memcmp(buf.data(), "DE", 2), 0);

    EXPECT_EQ(fs::close(h), fs::k_fs_ok);
}

TEST_F(fat_test, seek_before_start_fails)
{
    format_and_mount();

    std::int32_t h = fs::open("/seek.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    EXPECT_LT(fs::seek(h, -1, fs::k_seek_set), 0);

    EXPECT_EQ(fs::close(h), fs::k_fs_ok);
}

// ---- Stat tests ----

TEST_F(fat_test, stat_existing_file)
{
    format_and_mount();

    std::int32_t h = fs::open("/info.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "some data here";
    fs::write(h, reinterpret_cast<const std::uint8_t*>(msg),
              static_cast<std::uint32_t>(std::strlen(msg)));
    fs::close(h);

    fs::file_stat st;
    EXPECT_EQ(fs::stat("/info.txt", &st), fs::k_fs_ok);
    EXPECT_EQ(st.size, std::strlen(msg));
    EXPECT_EQ(st.attributes & fs::k_attr_directory, 0);
}

TEST_F(fat_test, stat_non_existent)
{
    format_and_mount();

    fs::file_stat st;
    EXPECT_EQ(fs::stat("/nope.txt", &st), fs::k_fs_err_not_found);
}

TEST_F(fat_test, stat_root)
{
    format_and_mount();

    fs::file_stat st;
    EXPECT_EQ(fs::stat("/", &st), fs::k_fs_ok);
    EXPECT_NE(st.attributes & fs::k_attr_directory, 0);
}

// ---- Directory tests ----

TEST_F(fat_test, mkdir_and_stat)
{
    format_and_mount();

    EXPECT_EQ(fs::mkdir("/mydir"), fs::k_fs_ok);

    fs::file_stat st;
    EXPECT_EQ(fs::stat("/mydir", &st), fs::k_fs_ok);
    EXPECT_NE(st.attributes & fs::k_attr_directory, 0);
}

TEST_F(fat_test, mkdir_already_exists)
{
    format_and_mount();

    EXPECT_EQ(fs::mkdir("/mydir"), fs::k_fs_ok);
    EXPECT_EQ(fs::mkdir("/mydir"), fs::k_fs_err_exists);
}

TEST_F(fat_test, create_file_in_subdir)
{
    format_and_mount();

    EXPECT_EQ(fs::mkdir("/sub"), fs::k_fs_ok);

    std::int32_t h = fs::open("/sub/test.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "subdir file";
    fs::write(h, reinterpret_cast<const std::uint8_t*>(msg),
              static_cast<std::uint32_t>(std::strlen(msg)));
    fs::close(h);

    // Read back
    h = fs::open("/sub/test.txt", fs::k_fs_read);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 64> buf{};
    std::int32_t n = fs::read(h, buf.data(), 64);
    EXPECT_EQ(n, static_cast<std::int32_t>(std::strlen(msg)));
    EXPECT_EQ(std::memcmp(buf.data(), msg, std::strlen(msg)), 0);

    fs::close(h);
}

TEST_F(fat_test, nested_directories)
{
    format_and_mount();

    EXPECT_EQ(fs::mkdir("/a"), fs::k_fs_ok);
    EXPECT_EQ(fs::mkdir("/a/b"), fs::k_fs_ok);

    std::int32_t h = fs::open("/a/b/deep.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);
    fs::close(h);

    fs::file_stat st;
    EXPECT_EQ(fs::stat("/a/b/deep.txt", &st), fs::k_fs_ok);
}

// ---- Remove tests ----

TEST_F(fat_test, remove_file)
{
    format_and_mount();

    std::int32_t h = fs::open("/rm.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);
    const char* msg = "delete me";
    fs::write(h, reinterpret_cast<const std::uint8_t*>(msg),
              static_cast<std::uint32_t>(std::strlen(msg)));
    fs::close(h);

    EXPECT_EQ(fs::remove("/rm.txt"), fs::k_fs_ok);

    fs::file_stat st;
    EXPECT_EQ(fs::stat("/rm.txt", &st), fs::k_fs_err_not_found);
}

TEST_F(fat_test, remove_open_file_fails)
{
    format_and_mount();

    std::int32_t h = fs::open("/open.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    EXPECT_EQ(fs::remove("/open.txt"), fs::k_fs_err_invalid);
    EXPECT_EQ(fs::close(h), fs::k_fs_ok);
    EXPECT_EQ(fs::remove("/open.txt"), fs::k_fs_ok);
}

TEST_F(fat_test, remove_rejects_cyclic_cluster_chain)
{
    format_and_mount();

    std::int32_t h = fs::open("/cycle.bin", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);
    const std::uint8_t data = 0x42;
    ASSERT_EQ(fs::write(h, &data, 1), 1);
    ASSERT_EQ(fs::close(h), fs::k_fs_ok);

    const std::uint32_t fat_entry_offset = fs::k_sector_size + 2u * sizeof(std::uint16_t);
    test::g_mock_disk.storage[fat_entry_offset] = 2;
    test::g_mock_disk.storage[fat_entry_offset + 1] = 0;

    EXPECT_EQ(fs::remove("/cycle.bin"), fs::k_fs_err_corrupt);
}

TEST_F(fat_test, remove_non_existent)
{
    format_and_mount();

    EXPECT_EQ(fs::remove("/ghost.txt"), fs::k_fs_err_not_found);
}

TEST_F(fat_test, remove_empty_dir)
{
    format_and_mount();

    EXPECT_EQ(fs::mkdir("/rmdir"), fs::k_fs_ok);
    EXPECT_EQ(fs::remove("/rmdir"), fs::k_fs_ok);

    fs::file_stat st;
    EXPECT_EQ(fs::stat("/rmdir", &st), fs::k_fs_err_not_found);
}

TEST_F(fat_test, remove_non_empty_dir_fails)
{
    format_and_mount();

    EXPECT_EQ(fs::mkdir("/full"), fs::k_fs_ok);

    std::int32_t h = fs::open("/full/file.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);
    fs::close(h);

    EXPECT_EQ(fs::remove("/full"), fs::k_fs_err_not_empty);
}

// ---- Truncate tests ----

TEST_F(fat_test, truncate_on_open)
{
    format_and_mount();

    // Write some data
    std::int32_t h = fs::open("/trunc.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);
    const char* msg = "long data here";
    fs::write(h, reinterpret_cast<const std::uint8_t*>(msg),
              static_cast<std::uint32_t>(std::strlen(msg)));
    fs::close(h);

    // Reopen with truncate
    h = fs::open("/trunc.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_trunc);
    ASSERT_GE(h, 0);

    // File should be empty
    std::array<std::uint8_t, 64> buf{};
    EXPECT_EQ(fs::read(h, buf.data(), 64), 0);

    fs::close(h);

    fs::file_stat st;
    EXPECT_EQ(fs::stat("/trunc.txt", &st), fs::k_fs_ok);
    EXPECT_EQ(st.size, 0u);
}

// ---- Append tests ----

TEST_F(fat_test, append_to_file)
{
    format_and_mount();

    // Create and write
    std::int32_t h = fs::open("/app.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);
    const char* part1 = "Hello";
    fs::write(h, reinterpret_cast<const std::uint8_t*>(part1), 5);
    fs::close(h);

    // Reopen with append
    h = fs::open("/app.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_append);
    ASSERT_GE(h, 0);
    const char* part2 = " World";
    fs::write(h, reinterpret_cast<const std::uint8_t*>(part2), 6);

    // Seek to start and read all
    fs::seek(h, 0, fs::k_seek_set);
    std::array<std::uint8_t, 64> buf{};
    std::int32_t n = fs::read(h, buf.data(), 64);
    EXPECT_EQ(n, 11);
    EXPECT_EQ(std::memcmp(buf.data(), "Hello World", 11), 0);

    fs::close(h);
}

// ---- Free space test ----

TEST_F(fat_test, free_space_decreases_after_write)
{
    format_and_mount();

    std::uint32_t free_before = 0;
    ASSERT_EQ(fs::free_space(&free_before), fs::k_fs_ok);
    EXPECT_GT(free_before, 0u);

    // Create a file with some data
    std::int32_t h = fs::open("/space.bin", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 512> data;
    data.fill(0xAA);
    fs::write(h, data.data(), 512);
    fs::close(h);

    std::uint32_t free_after = 0;
    ASSERT_EQ(fs::free_space(&free_after), fs::k_fs_ok);
    EXPECT_LT(free_after, free_before);
}

TEST_F(fat_test, free_space_null_output_fails_invalid)
{
    format_and_mount();

    EXPECT_EQ(fs::free_space(nullptr), fs::k_fs_err_invalid);
}

// ---- Multiple files ----

TEST_F(fat_test, multiple_files_simultaneous)
{
    format_and_mount();

    std::int32_t h1 = fs::open("/f1.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    std::int32_t h2 = fs::open("/f2.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h1, 0);
    ASSERT_GE(h2, 0);
    EXPECT_NE(h1, h2);

    const char* m1 = "file one";
    const char* m2 = "file two";
    fs::write(h1, reinterpret_cast<const std::uint8_t*>(m1), 8);
    fs::write(h2, reinterpret_cast<const std::uint8_t*>(m2), 8);

    // Read back each
    fs::seek(h1, 0, fs::k_seek_set);
    fs::seek(h2, 0, fs::k_seek_set);

    std::array<std::uint8_t, 16> buf1{};
    std::array<std::uint8_t, 16> buf2{};
    EXPECT_EQ(fs::read(h1, buf1.data(), 16), 8);
    EXPECT_EQ(fs::read(h2, buf2.data(), 16), 8);
    EXPECT_EQ(std::memcmp(buf1.data(), m1, 8), 0);
    EXPECT_EQ(std::memcmp(buf2.data(), m2, 8), 0);

    fs::close(h1);
    fs::close(h2);
}

TEST_F(fat_test, max_open_files_exceeded)
{
    format_and_mount();

    std::array<std::int32_t, fs::k_max_open_files> handles;
    for (std::uint32_t i = 0; i < fs::k_max_open_files; ++i)
    {
        char name[16];
        std::snprintf(name, sizeof(name), "/f%u.txt", i);
        handles[i] = fs::open(name, fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
        ASSERT_GE(handles[i], 0) << "Failed to open file " << i;
    }

    // One more should fail
    std::int32_t h = fs::open("/toomany.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    EXPECT_EQ(h, fs::k_fs_err_no_handle);

    // Close all
    for (auto fh : handles)
    {
        fs::close(fh);
    }
}

// ---- Case insensitive ----

TEST_F(fat_test, case_insensitive_names)
{
    format_and_mount();

    std::int32_t h = fs::open("/Test.Txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);
    const char* msg = "case test";
    fs::write(h, reinterpret_cast<const std::uint8_t*>(msg), 9);
    fs::close(h);

    // Should find with different case (FAT stores uppercase)
    fs::file_stat st;
    EXPECT_EQ(fs::stat("/TEST.TXT", &st), fs::k_fs_ok);
    EXPECT_EQ(st.size, 9u);
}

// ---- Error path tests ----

TEST_F(fat_test, read_error_during_mount)
{
    ASSERT_EQ(fs::format(), fs::k_fs_ok);

    // Make sector 0 unreadable
    test::g_mock_disk.read_error_at = 0;

    EXPECT_EQ(fs::mount(), fs::k_fs_err_io);
}

TEST_F(fat_test, write_with_read_only_flags)
{
    format_and_mount();

    std::int32_t h = fs::open("/ro.txt", fs::k_fs_read | fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "no write";
    EXPECT_LT(fs::write(h, reinterpret_cast<const std::uint8_t*>(msg), 8), 0);

    fs::close(h);
}

TEST_F(fat_test, read_with_write_only_flags)
{
    format_and_mount();

    std::int32_t h = fs::open("/wo.txt", fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    std::array<std::uint8_t, 16> buf{};
    EXPECT_LT(fs::read(h, buf.data(), 16), 0);

    fs::close(h);
}

TEST_F(fat_test, operations_when_not_mounted)
{
    EXPECT_LT(fs::open("/file.txt", fs::k_fs_read), 0);

    fs::file_stat st;
    EXPECT_LT(fs::stat("/file.txt", &st), 0);

    EXPECT_LT(fs::mkdir("/dir"), 0);
    EXPECT_LT(fs::remove("/file.txt"), 0);
}

TEST_F(fat_test, invalid_path)
{
    format_and_mount();

    EXPECT_LT(fs::open(nullptr, fs::k_fs_read), 0);
    EXPECT_LT(fs::open("no_slash", fs::k_fs_read), 0);
}

TEST_F(fat_test, mock_block_device_rejects_null_buffer_for_non_zero_transfers)
{
    EXPECT_LT(test::mock_read(0, nullptr, 1), 0);
    EXPECT_LT(test::mock_write(0, nullptr, 1), 0);
}

TEST_F(fat_test, illegal_fat83_characters_fail)
{
    format_and_mount();

    EXPECT_EQ(fs::open("/bad+.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create), fs::k_fs_err_invalid);
    EXPECT_EQ(fs::mkdir("/bad:name"), fs::k_fs_err_invalid);
}

// ---- FAT32 specific tests ----

TEST_F(fat_test, fat32_create_and_read_file)
{
    test::init_mock_disk(70000); // ~35MB -> smallest FAT32 (dataClusters >= 65525)
    fs::init(&test::g_mock_block_dev);

    ASSERT_EQ(fs::format(), fs::k_fs_ok);
    ASSERT_EQ(fs::mount(), fs::k_fs_ok);

    std::int32_t h = fs::open("/fat32.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    const char* msg = "FAT32 works!";
    fs::write(h, reinterpret_cast<const std::uint8_t*>(msg),
              static_cast<std::uint32_t>(std::strlen(msg)));

    fs::seek(h, 0, fs::k_seek_set);

    std::array<std::uint8_t, 64> buf{};
    std::int32_t n = fs::read(h, buf.data(), 64);
    EXPECT_EQ(n, static_cast<std::int32_t>(std::strlen(msg)));
    EXPECT_EQ(std::memcmp(buf.data(), msg, std::strlen(msg)), 0);

    fs::close(h);
    fs::unmount();
}

TEST_F(fat_test, fat32_mkdir_and_file_in_subdir)
{
    test::init_mock_disk(70000); // ~35MB -> smallest FAT32 (dataClusters >= 65525)
    fs::init(&test::g_mock_block_dev);

    ASSERT_EQ(fs::format(), fs::k_fs_ok);
    ASSERT_EQ(fs::mount(), fs::k_fs_ok);

    EXPECT_EQ(fs::mkdir("/logs"), fs::k_fs_ok);

    std::int32_t h = fs::open("/logs/crash.log", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);
    const char* data = "crash data";
    fs::write(h, reinterpret_cast<const std::uint8_t*>(data), 10);
    fs::close(h);

    fs::file_stat st;
    EXPECT_EQ(fs::stat("/logs/crash.log", &st), fs::k_fs_ok);
    EXPECT_EQ(st.size, 10u);

    fs::unmount();
}

// ---- Large file spanning clusters ----

TEST_F(fat_test, large_file_multiple_clusters)
{
    format_and_mount();

    std::int32_t h = fs::open("/large.bin", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
    ASSERT_GE(h, 0);

    // Write 4096 bytes (spans multiple clusters on a small disk)
    std::array<std::uint8_t, 4096> data;
    for (std::uint32_t i = 0; i < 4096; ++i)
    {
        data[i] = static_cast<std::uint8_t>(i & 0xFF);
    }

    std::int32_t written = fs::write(h, data.data(), 4096);
    EXPECT_EQ(written, 4096);

    // Verify
    fs::seek(h, 0, fs::k_seek_set);
    std::array<std::uint8_t, 4096> read_buf{};
    std::int32_t n = fs::read(h, read_buf.data(), 4096);
    EXPECT_EQ(n, 4096);
    EXPECT_EQ(std::memcmp(data.data(), read_buf.data(), 4096), 0);

    fs::close(h);
}

// ---- Remount persistence ----

TEST_F(fat_test, data_persists_across_remount)
{
    format_and_mount();

    // Write a file
    {
        std::int32_t h = fs::open("/keep.txt", fs::k_fs_read | fs::k_fs_write | fs::k_fs_create);
        ASSERT_GE(h, 0);
        const char* msg = "survive remount";
        fs::write(h, reinterpret_cast<const std::uint8_t*>(msg), 15);
        fs::close(h);
    }

    // Unmount and remount (disk image is still in memory)
    ASSERT_EQ(fs::unmount(), fs::k_fs_ok);
    fs::init(&test::g_mock_block_dev);
    ASSERT_EQ(fs::mount(), fs::k_fs_ok);

    // Read back
    {
        std::int32_t h = fs::open("/keep.txt", fs::k_fs_read);
        ASSERT_GE(h, 0);

        std::array<std::uint8_t, 64> buf{};
        std::int32_t n = fs::read(h, buf.data(), 64);
        EXPECT_EQ(n, 15);
        EXPECT_EQ(std::memcmp(buf.data(), "survive remount", 15), 0);
        fs::close(h);
    }
}

// ---- Opening root dir as file should fail ----

TEST_F(fat_test, open_root_dir_as_file_fails)
{
    format_and_mount();

    std::int32_t h = fs::open("/", fs::k_fs_read);
    EXPECT_LT(h, 0);
}

// ---- Opening a directory as a file should fail ----

TEST_F(fat_test, open_directory_as_file_fails)
{
    format_and_mount();

    EXPECT_EQ(fs::mkdir("/adir"), fs::k_fs_ok);

    std::int32_t h = fs::open("/adir", fs::k_fs_read);
    EXPECT_EQ(h, fs::k_fs_err_is_dir);
}
