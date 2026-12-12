// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/ext/ext_types.hpp"
#include "atlas/ext/ext_volume.hpp"
#include "atlas/sim/file_block_device.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace
{

using namespace atlas;

struct TempFile
{
    std::string path;

    explicit TempFile(const char* prefix)
    {
        char tmpl[128]{};
        std::snprintf(tmpl, sizeof(tmpl), "/tmp/%s_XXXXXX", prefix);
        const int fd = ::mkstemp(tmpl);
        if (fd >= 0)
        {
            ::close(fd);
            path = tmpl;
        }
    }

    ~TempFile()
    {
        if (!path.empty())
        {
            ::unlink(path.c_str());
        }
    }
};

struct CmdResult
{
    int exit_code{-1};
    std::string output;
};

CmdResult run_cmd(const std::string& cmd)
{
    CmdResult res{};
    FILE* pipe = ::popen((cmd + " 2>&1").c_str(), "r");
    if (pipe == nullptr)
    {
        return res;
    }
    char buf[512]{};
    while (std::fgets(buf, sizeof(buf), pipe) != nullptr)
    {
        res.output += buf;
    }
    const int status = ::pclose(pipe);
    if (WIFEXITED(status))
    {
        res.exit_code = WEXITSTATUS(status);
    }
    return res;
}

bool has_e2fsprogs()
{
    return (::access("/usr/sbin/mke2fs", X_OK) == 0 && ::access("/usr/sbin/e2fsck", X_OK) == 0 &&
            ::access("/usr/sbin/debugfs", X_OK) == 0);
}

class ExtRamTest : public ::testing::Test
{
protected:
    static constexpr std::size_t k_img_bytes = 2U * 1024U * 1024U; // 2 MiB -> 1 KiB blocks
    std::vector<uint8_t> storage = std::vector<uint8_t>(k_img_bytes, 0U);
    sim::span_ram_block_device dev{storage, 512U, false};
    ext::ext_arena arena{};
    ext::ext_volume vol{dev, arena};

    void format_and_mount()
    {
        ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);
    }
};

TEST_F(ExtRamTest, FormatRequiresAuthorization)
{
    EXPECT_EQ(vol.format(partition::destructive_authorization{}),
              core::error::authorization_required);
    EXPECT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    EXPECT_EQ(vol.mount(false), core::error::ok);
    EXPECT_TRUE(vol.is_mounted());

    const auto caps = vol.capabilities();
    EXPECT_EQ(caps.fs_name, "ext2");
    EXPECT_TRUE(caps.supports_stable_file_id);
    EXPECT_TRUE(caps.supports_symlinks);
    EXPECT_TRUE(caps.supports_hard_links);
    EXPECT_TRUE(caps.supports_rename);
    EXPECT_TRUE(caps.supports_truncate);

    const auto sv = vol.statvfs();
    ASSERT_TRUE(sv.has_value());
    EXPECT_EQ(sv.value().block_size, 1024U);
    EXPECT_GT(sv.value().free_bytes, 1024U * 1024U);
    EXPECT_EQ(vol.unmount(), core::error::ok);
}

TEST_F(ExtRamTest, FileReadWriteSeekTellTruncate)
{
    format_and_mount();

    auto h = vol.open("/hello.txt",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    const char msg[] = "Hello Atlas ext2!";
    const auto w =
        vol.write(h.value(), std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(msg),
                                                      sizeof(msg) - 1U));
    ASSERT_TRUE(w.has_value());
    EXPECT_EQ(w.value(), sizeof(msg) - 1U);

    const auto pos = vol.tell(h.value());
    ASSERT_TRUE(pos.has_value());
    EXPECT_EQ(pos.value(), sizeof(msg) - 1U);

    const auto sp = vol.seek(h.value(), 0, fs::seek_origin::set);
    ASSERT_TRUE(sp.has_value());
    EXPECT_EQ(sp.value(), 0U);

    std::array<uint8_t, 64U> rbuf{};
    const auto r = vol.read(h.value(), rbuf);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r.value(), sizeof(msg) - 1U);
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(rbuf.data()), r.value()),
              "Hello Atlas ext2!");

    // Truncate down
    ASSERT_EQ(vol.truncate(h.value(), 5U), core::error::ok);
    const auto st = vol.stat("/hello.txt");
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st.value().size, 5U);
    EXPECT_EQ(st.value().type, fs::file_type::regular);
    EXPECT_EQ(st.value().link_count, 1U);

    // Stable file_id matches stat().file_id
    const auto fid = vol.file_id(h.value());
    ASSERT_TRUE(fid.has_value());
    EXPECT_EQ(fid.value(), st.value().file_id);
    EXPECT_GE(fid.value(), ext::k_first_non_reserved_inode);

    ASSERT_EQ(vol.sync_file(h.value()), core::error::ok);
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
}

TEST_F(ExtRamTest, SparseFileHolesReadAsZero)
{
    format_and_mount();

    auto h = vol.open("/sparse.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    // Seek 10 KiB past start (10 full hole blocks on 1 KiB fs) and write 4 bytes
    ASSERT_TRUE(vol.seek(h.value(), 10240, fs::seek_origin::set).has_value());
    const uint8_t tag[4]{0xDE, 0xAD, 0xBE, 0xEF};
    ASSERT_TRUE(vol.write(h.value(), tag).has_value());

    // Extend further via truncate (adds another sparse region)
    ASSERT_EQ(vol.truncate(h.value(), 16384U), core::error::ok);

    ASSERT_TRUE(vol.seek(h.value(), 0, fs::seek_origin::set).has_value());
    std::vector<uint8_t> buf(16384U, 0xAAU);
    const auto r = vol.read(h.value(), buf);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r.value(), 16384U);

    for (std::size_t i = 0U; i < 10240U; ++i)
    {
        ASSERT_EQ(buf[i], 0U) << "Non-zero byte in leading hole at " << i;
    }
    EXPECT_EQ(buf[10240U], 0xDEU);
    EXPECT_EQ(buf[10241U], 0xADU);
    EXPECT_EQ(buf[10242U], 0xBEU);
    EXPECT_EQ(buf[10243U], 0xEFU);
    for (std::size_t i = 10244U; i < 16384U; ++i)
    {
        ASSERT_EQ(buf[i], 0U) << "Non-zero byte in trailing hole at " << i;
    }
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
}

TEST_F(ExtRamTest, SingleAndDoubleIndirectBlocksAndReclaim)
{
    format_and_mount();

    const auto free_before = vol.statvfs().value().free_bytes;

    // On 1 KiB blocks: 12 direct + 256 single-indirect = 268 blocks.
    // Write 300 KiB (300 blocks) to exercise direct + single-indirect + double-indirect!
    constexpr std::size_t k_file_sz = 300U * 1024U;
    std::vector<uint8_t> pattern(k_file_sz);
    for (std::size_t i = 0U; i < k_file_sz; ++i)
    {
        pattern[i] = static_cast<uint8_t>((i * 31U + 17U) & 0xFFU);
    }

    auto h = vol.open("/large.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    const auto w = vol.write(h.value(), pattern);
    ASSERT_TRUE(w.has_value());
    EXPECT_EQ(w.value(), k_file_sz);

    ASSERT_TRUE(vol.seek(h.value(), 0, fs::seek_origin::set).has_value());
    std::vector<uint8_t> readback(k_file_sz, 0U);
    const auto r = vol.read(h.value(), readback);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r.value(), k_file_sz);
    EXPECT_EQ(readback, pattern);

    // Truncate to 0 and verify all data + indirect + double-indirect blocks are reclaimed
    ASSERT_EQ(vol.truncate(h.value(), 0U), core::error::ok);
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unlink("/large.bin"), core::error::ok);

    const auto free_after = vol.statvfs().value().free_bytes;
    EXPECT_EQ(free_after, free_before);
}

TEST_F(ExtRamTest, DirectoriesRenameReaddirAndStableFileId)
{
    format_and_mount();

    ASSERT_EQ(vol.mkdir("/dir_a"), core::error::ok);
    ASSERT_EQ(vol.mkdir("/dir_a/sub"), core::error::ok);
    ASSERT_EQ(vol.mkdir("/dir_b"), core::error::ok);

    auto h = vol.open("/dir_a/item.txt",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    const uint64_t orig_id = vol.file_id(h.value()).value();
    const uint8_t data[] = {'A', 'B', 'C', 'D'};
    ASSERT_TRUE(vol.write(h.value(), data).has_value());
    ASSERT_EQ(vol.close(h.value()), core::error::ok);

    // Cannot rmdir non-empty directory
    EXPECT_EQ(vol.rmdir("/dir_a"), core::error::directory_not_empty);

    // Rename file across directories -> file_id MUST stay identical
    ASSERT_EQ(vol.rename("/dir_a/item.txt", "/dir_b/moved.txt"), core::error::ok);
    const auto st_moved = vol.stat("/dir_b/moved.txt");
    ASSERT_TRUE(st_moved.has_value());
    EXPECT_EQ(st_moved.value().file_id, orig_id);

    // Rename subdirectory across parents
    ASSERT_EQ(vol.rename("/dir_a/sub", "/dir_b/sub_moved"), core::error::ok);
    EXPECT_EQ(vol.rmdir("/dir_a"), core::error::ok);

    // Iterate /dir_b
    auto dh = vol.opendir("/dir_b");
    ASSERT_TRUE(dh.has_value());
    std::vector<std::string> names;
    fs::dir_entry de{};
    while (true)
    {
        auto more = vol.readdir(dh.value(), de);
        ASSERT_TRUE(more.has_value());
        if (!more.value())
        {
            break;
        }
        names.emplace_back(de.name.view());
    }
    ASSERT_EQ(vol.closedir(dh.value()), core::error::ok);
    ASSERT_EQ(names.size(), 2U);
    EXPECT_NE(std::find(names.begin(), names.end(), "moved.txt"), names.end());
    EXPECT_NE(std::find(names.begin(), names.end(), "sub_moved"), names.end());
}

TEST_F(ExtRamTest, SymlinksFastAndSlowAndHardLinks)
{
    format_and_mount();

    auto h = vol.open("/target.txt",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    const char payload[] = "link-target-data";
    ASSERT_TRUE(
        vol.write(h.value(), std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(payload),
                                                      sizeof(payload) - 1U))
            .has_value());
    ASSERT_EQ(vol.close(h.value()), core::error::ok);

    // Fast symlink (<= 60 bytes)
    ASSERT_EQ(vol.symlink("/target.txt", "/fast_link"), core::error::ok);
    const auto st_fast = vol.stat("/fast_link");
    ASSERT_TRUE(st_fast.has_value());
    EXPECT_EQ(st_fast.value().type, fs::file_type::symlink);

    std::array<char, 128U> lbuf{};
    const auto l1 = vol.readlink("/fast_link", lbuf);
    ASSERT_TRUE(l1.has_value());
    EXPECT_EQ(std::string_view(lbuf.data(), l1.value()), "/target.txt");

    // Opening via symlink reads target content
    auto hs = vol.open("/fast_link", fs::open_flags::read);
    ASSERT_TRUE(hs.has_value());
    std::array<uint8_t, 32U> rbuf{};
    const auto r = vol.read(hs.value(), rbuf);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(rbuf.data()), r.value()),
              "link-target-data");
    ASSERT_EQ(vol.close(hs.value()), core::error::ok);

    // Slow symlink (> 60 bytes)
    const std::string long_target =
        "/a/very/long/symbolic/link/target/path/that/exceeds/sixty/bytes/easily.txt";
    ASSERT_GT(long_target.size(), ext::k_fast_symlink_max);
    ASSERT_EQ(vol.symlink(long_target, "/slow_link"), core::error::ok);
    const auto l2 = vol.readlink("/slow_link", lbuf);
    ASSERT_TRUE(l2.has_value());
    EXPECT_EQ(std::string_view(lbuf.data(), l2.value()), long_target);

    // Hard link
    ASSERT_EQ(vol.link("/target.txt", "/hard_link"), core::error::ok);
    const auto st_orig = vol.stat("/target.txt");
    const auto st_hard = vol.stat("/hard_link");
    ASSERT_TRUE(st_orig.has_value());
    ASSERT_TRUE(st_hard.has_value());
    EXPECT_EQ(st_orig.value().file_id, st_hard.value().file_id);
    EXPECT_EQ(st_orig.value().link_count, 2U);
    EXPECT_EQ(st_hard.value().link_count, 2U);

    // Unlink original -> hard link still intact with link_count == 1
    ASSERT_EQ(vol.unlink("/target.txt"), core::error::ok);
    const auto st_after = vol.stat("/hard_link");
    ASSERT_TRUE(st_after.has_value());
    EXPECT_EQ(st_after.value().link_count, 1U);
    EXPECT_EQ(st_after.value().size, sizeof(payload) - 1U);
}

TEST_F(ExtRamTest, FeatureFlagsAndMalformedMediaRejection)
{
    format_and_mount();
    ASSERT_EQ(vol.unmount(), core::error::ok);

    // 1. Unknown INCOMPAT flag -> reject BOTH RO and RW with error::unsupported
    {
        auto copy = storage;
        uint32_t incompat = core::read_le32_unchecked(copy.data() + 1024U + 0x60U);
        incompat |= ext::incompat_flags::encrypt;
        (void)core::store_le32(copy, 1024U + 0x60U, incompat);

        sim::span_ram_block_device d(copy, 512U, false);
        ext::ext_arena a{};
        ext::ext_volume v(d, a);
        EXPECT_EQ(v.mount(true), core::error::unsupported);
        EXPECT_EQ(v.mount(false), core::error::unsupported);
    }

    // 2. Unsupported RO_COMPAT flag -> refuse RW (read_only), allow RO
    {
        auto copy = storage;
        uint32_t ro_compat = core::read_le32_unchecked(copy.data() + 1024U + 0x64U);
        ro_compat |= ext::ro_compat_flags::verity;
        (void)core::store_le32(copy, 1024U + 0x64U, ro_compat);

        sim::span_ram_block_device d(copy, 512U, false);
        ext::ext_arena a{};
        ext::ext_volume v(d, a);
        EXPECT_EQ(v.mount(false), core::error::read_only);
        EXPECT_EQ(v.mount(true), core::error::ok);
        EXPECT_EQ(v.unmount(), core::error::ok);
    }

    // 3. Corrupt superblock magic -> corrupt_metadata
    {
        auto copy = storage;
        (void)core::store_le16(copy, 1024U + 0x38U, 0x1234U);
        sim::span_ram_block_device d(copy, 512U, false);
        ext::ext_arena a{};
        ext::ext_volume v(d, a);
        EXPECT_EQ(v.mount(true), core::error::corrupt_metadata);
    }

    // 4. Invalid log_block_size -> unsupported
    {
        auto copy = storage;
        (void)core::store_le32(copy, 1024U + 0x18U, 9U);
        sim::span_ram_block_device d(copy, 512U, false);
        ext::ext_arena a{};
        ext::ext_volume v(d, a);
        EXPECT_EQ(v.mount(true), core::error::unsupported);
    }
}

// ── REAL Bidirectional Interop Tests with mke2fs / e2fsck / debugfs ──────────

TEST(ExtInteropTest, AtlasFormattedExt2PassesE2fsckAndDebugfs)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    // Test both 1 KiB block (2 MiB) and 4 KiB block (16 MiB) images
    for (const uint64_t img_mb : {uint64_t{2U}, uint64_t{16U}})
    {
        TempFile img("atlas_ext2_out");
        ASSERT_FALSE(img.path.empty());

        sim::file_block_device fdev;
        ASSERT_EQ(fdev.open_or_create(img.path.c_str(), (img_mb * 1024U * 1024U) / 512U, 512U),
                  core::error::ok);

        ext::ext_arena arena{};
        ext::ext_volume vol(fdev, arena);
        ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);

        // Populate files, dirs, indirect file, sparse file, symlinks, hardlink
        ASSERT_EQ(vol.mkdir("/docs"), core::error::ok);
        ASSERT_EQ(vol.mkdir("/docs/nested"), core::error::ok);

        auto h1 = vol.open("/docs/readme.txt",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h1.has_value());
        const std::string text = "Atlas Native ext2 Interop Verified!";
        ASSERT_TRUE(
            vol.write(h1.value(), std::span<const uint8_t>(
                                      reinterpret_cast<const uint8_t*>(text.data()), text.size()))
                .has_value());
        ASSERT_EQ(vol.close(h1.value()), core::error::ok);

        // Indirect-block file (80 KiB)
        auto h2 = vol.open("/docs/nested/big.bin",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h2.has_value());
        std::vector<uint8_t> big(80U * 1024U, 0x5AU);
        ASSERT_TRUE(vol.write(h2.value(), big).has_value());
        ASSERT_EQ(vol.close(h2.value()), core::error::ok);

        // Symlinks (fast + slow) and hardlink
        ASSERT_EQ(vol.symlink("/docs/readme.txt", "/link_readme"), core::error::ok);
        ASSERT_EQ(vol.symlink(
                      "/docs/nested/"
                      "very_long_symlink_target_name_exceeding_60_bytes_for_slow_symlink_test.txt",
                      "/slow_sym"),
                  core::error::ok);
        ASSERT_EQ(vol.link("/docs/readme.txt", "/hard_readme"), core::error::ok);

        ASSERT_EQ(vol.unmount(), core::error::ok);
        fdev.close();

        // Verify with e2fsck -f -n (0 errors required!)
        const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
        EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed for " << img_mb << " MiB image:\n"
                                     << fsck.output;

        // Verify debugfs reads file content, symlink, and hardlink
        const auto cat_res = run_cmd("/usr/sbin/debugfs -R 'cat /docs/readme.txt' " + img.path);
        EXPECT_EQ(cat_res.exit_code, 0);
        EXPECT_NE(cat_res.output.find(text), std::string::npos) << cat_res.output;

        const auto stat_hard = run_cmd("/usr/sbin/debugfs -R 'stat /hard_readme' " + img.path);
        EXPECT_EQ(stat_hard.exit_code, 0);
        EXPECT_NE(stat_hard.output.find("Links: 2"), std::string::npos) << stat_hard.output;
    }
}

TEST(ExtInteropTest, Mke2fsExt2ReadModifyAndVerifyWithE2fsck)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    TempFile img("mke2fs_ext2");
    TempFile src("mke2fs_payload");
    ASSERT_FALSE(img.path.empty());
    ASSERT_FALSE(src.path.empty());

    // Create 16 MiB image and format with Linux mke2fs -t ext2
    ASSERT_EQ(::truncate(img.path.c_str(), 16 * 1024 * 1024), 0);
    const auto mk = run_cmd("/usr/sbin/mke2fs -q -F -t ext2 " + img.path);
    ASSERT_EQ(mk.exit_code, 0) << mk.output;

    const std::string linux_payload = "Created by Linux mke2fs + debugfs!";
    {
        std::ofstream ofs(src.path, std::ios::binary);
        ofs.write(linux_payload.data(), static_cast<std::streamsize>(linux_payload.size()));
    }

    ASSERT_EQ(run_cmd("/usr/sbin/debugfs -w -R 'mkdir /from_linux' " + img.path).exit_code, 0);
    ASSERT_EQ(run_cmd("/usr/sbin/debugfs -w -R 'write " + src.path + " /from_linux/hello.txt' " +
                      img.path)
                  .exit_code,
              0);
    ASSERT_EQ(run_cmd("/usr/sbin/debugfs -w -R 'symlink /from_linux/sym /from_linux/hello.txt' " +
                      img.path)
                  .exit_code,
              0);

    // Mount RW with Atlas, verify reading Linux-created data, then mutate
    {
        sim::file_block_device fdev;
        ASSERT_EQ(fdev.open_or_create(img.path.c_str(), 0U, 512U, false), core::error::ok);
        ext::ext_arena arena{};
        ext::ext_volume vol(fdev, arena);
        ASSERT_EQ(vol.mount(false), core::error::ok);

        auto h = vol.open("/from_linux/hello.txt", fs::open_flags::read);
        ASSERT_TRUE(h.has_value());
        std::array<uint8_t, 128U> buf{};
        const auto r = vol.read(h.value(), buf);
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(buf.data()), r.value()),
                  linux_payload);
        ASSERT_EQ(vol.close(h.value()), core::error::ok);

        std::array<char, 128U> sbuf{};
        const auto rl = vol.readlink("/from_linux/sym", sbuf);
        ASSERT_TRUE(rl.has_value());
        EXPECT_EQ(std::string_view(sbuf.data(), rl.value()), "/from_linux/hello.txt");

        // Mutate from Atlas
        ASSERT_EQ(vol.mkdir("/from_atlas"), core::error::ok);
        auto hw = vol.open("/from_atlas/note.txt",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(hw.has_value());
        const char msg[] = "Written by Atlas onto mke2fs ext2";
        ASSERT_TRUE(
            vol.write(hw.value(), std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(msg),
                                                           sizeof(msg) - 1U))
                .has_value());
        ASSERT_EQ(vol.close(hw.value()), core::error::ok);
        ASSERT_EQ(vol.link("/from_linux/hello.txt", "/from_atlas/hard_hello.txt"), core::error::ok);

        ASSERT_EQ(vol.unmount(), core::error::ok);
    }

    // Verify with e2fsck -f -n
    const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
    EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed after Atlas RW mutation:\n" << fsck.output;
}

TEST(ExtInteropTest, Mke2fsExt4ReadOnlyExtentsCrc32cAndJbd2)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    TempFile img("mke2fs_ext4");
    TempFile src_small("ext4_small");
    TempFile src_large("ext4_large");
    ASSERT_FALSE(img.path.empty());

    // Create 16 MiB ext4 image (defaults: has_journal, extent, 64bit, flex_bg, metadata_csum)
    ASSERT_EQ(::truncate(img.path.c_str(), 16 * 1024 * 1024), 0);
    const auto mk = run_cmd("/usr/sbin/mke2fs -q -F -t ext4 " + img.path);
    ASSERT_EQ(mk.exit_code, 0) << mk.output;

    const std::string small_text = "ext4 extent + crc32c verified!";
    {
        std::ofstream ofs(src_small.path, std::ios::binary);
        ofs.write(small_text.data(), static_cast<std::streamsize>(small_text.size()));
    }

    std::vector<uint8_t> large_data(200U * 1024U);
    for (std::size_t i = 0U; i < large_data.size(); ++i)
    {
        large_data[i] = static_cast<uint8_t>((i * 13U + 7U) & 0xFFU);
    }
    {
        std::ofstream ofs(src_large.path, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(large_data.data()),
                  static_cast<std::streamsize>(large_data.size()));
    }

    ASSERT_EQ(run_cmd("/usr/sbin/debugfs -w -R 'mkdir /ext4dir' " + img.path).exit_code, 0);
    ASSERT_EQ(run_cmd("/usr/sbin/debugfs -w -R 'write " + src_small.path + " /ext4dir/small.txt' " +
                      img.path)
                  .exit_code,
              0);
    ASSERT_EQ(run_cmd("/usr/sbin/debugfs -w -R 'write " + src_large.path + " /ext4dir/large.bin' " +
                      img.path)
                  .exit_code,
              0);
    ASSERT_EQ(
        run_cmd("/usr/sbin/debugfs -w -R 'symlink /ext4dir/sym /ext4dir/small.txt' " + img.path)
            .exit_code,
        0);

    // 1. Verify RO mount succeeds with CRC32c + JBD2 + extents and refuses mutations
    {
        sim::file_block_device fdev;
        ASSERT_EQ(fdev.open_or_create(img.path.c_str(), 0U, 512U, false), core::error::ok);
        ext::ext_arena arena{};
        ext::ext_volume vol(fdev, arena);

        ASSERT_EQ(vol.mount(true), core::error::ok);

        EXPECT_EQ(vol.capabilities().fs_name, "ext4");
        EXPECT_TRUE(vol.get_superblock().has_extents());
        EXPECT_TRUE(vol.get_superblock().is_64bit());
        EXPECT_TRUE(vol.get_superblock().has_metadata_csum());
        EXPECT_TRUE(vol.journal_status().present);
        EXPECT_TRUE(vol.journal_status().valid);
        EXPECT_FALSE(vol.journal_status().dirty);

        // Read small extent-based file
        auto h1 = vol.open("/ext4dir/small.txt", fs::open_flags::read);
        ASSERT_TRUE(h1.has_value());
        std::array<uint8_t, 64U> sbuf{};
        const auto r1 = vol.read(h1.value(), sbuf);
        ASSERT_TRUE(r1.has_value());
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(sbuf.data()), r1.value()),
                  small_text);
        ASSERT_EQ(vol.close(h1.value()), core::error::ok);

        // Read 200 KiB extent-based file
        auto h2 = vol.open("/ext4dir/large.bin", fs::open_flags::read);
        ASSERT_TRUE(h2.has_value());
        std::vector<uint8_t> rbuf(large_data.size(), 0U);
        const auto r2 = vol.read(h2.value(), rbuf);
        ASSERT_TRUE(r2.has_value());
        EXPECT_EQ(r2.value(), large_data.size());
        EXPECT_EQ(rbuf, large_data);
        ASSERT_EQ(vol.close(h2.value()), core::error::ok);

        // Read symlink
        std::array<char, 64U> lbuf{};
        const auto rl = vol.readlink("/ext4dir/sym", lbuf);
        ASSERT_TRUE(rl.has_value());
        EXPECT_EQ(std::string_view(lbuf.data(), rl.value()), "/ext4dir/small.txt");

        // Mutations refused on RO mount
        EXPECT_EQ(vol.mkdir("/nope"), core::error::read_only);
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }

    // 2. Corrupt superblock CRC32c -> mount MUST fail with corrupt_metadata
    {
        sim::file_block_device fdev;
        ASSERT_EQ(fdev.open_or_create(img.path.c_str(), 0U, 512U, false), core::error::ok);
        std::array<uint8_t, 1024U> sb_sec{};
        ASSERT_EQ(fdev.read_sectors(2U, 2U, sb_sec), core::error::ok);
        sb_sec[0x3FCU] ^= 0xFFU; // Flip checksum bits
        ASSERT_EQ(fdev.write_sectors(2U, 2U, sb_sec), core::error::ok);

        ext::ext_arena arena{};
        ext::ext_volume vol(fdev, arena);
        EXPECT_EQ(vol.mount(true), core::error::corrupt_metadata);
    }
}

TEST(ExtInteropTest, DirtyJbd2JournalRoInspectionAndRwReplay)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    TempFile img("mke2fs_ext3_dirty");
    ASSERT_FALSE(img.path.empty());
    ASSERT_EQ(::truncate(img.path.c_str(), 8 * 1024 * 1024), 0);
    // Create ext3-style image (has_journal)
    const auto mk = run_cmd("/usr/sbin/mke2fs -q -F -t ext2 -j " + img.path);
    ASSERT_EQ(mk.exit_code, 0) << mk.output;

    // Locate journal block 0 via debugfs (parse last non-empty line to skip debugfs banner)
    const auto jb_out = run_cmd("/usr/sbin/debugfs -R 'bmap <8> 0' " + img.path);
    ASSERT_EQ(jb_out.exit_code, 0) << jb_out.output;
    uint64_t j_blk0 = 0U;
    {
        std::size_t end = jb_out.output.size();
        while (end > 0U && (jb_out.output[end - 1U] == '\n' || jb_out.output[end - 1U] == '\r' ||
                            jb_out.output[end - 1U] == ' '))
        {
            --end;
        }
        std::size_t start = end;
        while (start > 0U && jb_out.output[start - 1U] != '\n')
        {
            --start;
        }
        j_blk0 = std::strtoull(jb_out.output.substr(start, end - start).c_str(), nullptr, 10);
    }
    ASSERT_GT(j_blk0, 10U) << "Could not find journal block 0: " << jb_out.output;

    sim::file_block_device fdev;
    ASSERT_EQ(fdev.open_or_create(img.path.c_str(), 0U, 512U, false), core::error::ok);

    // Read block size from superblock
    std::array<uint8_t, 1024U> sb_raw{};
    ASSERT_EQ(fdev.read_sectors(2U, 2U, sb_raw), core::error::ok);
    const uint32_t bsz = 1024U << core::read_le32_unchecked(sb_raw.data() + 0x18U);
    const uint32_t spb = bsz / 512U;

    std::vector<uint8_t> jbuf(bsz, 0U);
    ASSERT_EQ(fdev.read_sectors(j_blk0 * spb, spb, jbuf), core::error::ok);
    // Set JBD2 s_start (offset 0x1C, big-endian) to 1 -> dirty journal!
    (void)core::store_be32(jbuf, 0x1CU, 1U);
    ASSERT_EQ(fdev.write_sectors(j_blk0 * spb, spb, jbuf), core::error::ok);

    ext::ext_arena arena{};
    ext::ext_volume vol(fdev, arena);
    // RO mount succeeds and reports dirty journal without mutating disk
    ASSERT_EQ(vol.mount(true), core::error::ok);
    EXPECT_TRUE(vol.journal_status().present);
    EXPECT_TRUE(vol.journal_status().valid);
    EXPECT_TRUE(vol.journal_status().dirty);
    ASSERT_EQ(vol.unmount(), core::error::ok);

    // RW mount replays empty dirty journal and clears s_start
    ASSERT_EQ(vol.mount(false), core::error::ok);
    EXPECT_TRUE(vol.journal_status().present);
    EXPECT_TRUE(vol.journal_status().valid);
    EXPECT_FALSE(vol.journal_status().dirty);
    EXPECT_EQ(vol.journal_status().start, 0U);
    ASSERT_EQ(vol.unmount(), core::error::ok);
}

TEST_F(ExtRamTest, UnlinkWhileOpenDefersFreeUntilClose)
{
    format_and_mount();
    const auto free_before = vol.statvfs().value().free_bytes;

    auto h = vol.open("/ephemeral.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    std::array<uint8_t, 4096U> data{};
    data.fill(0x7CU);
    ASSERT_TRUE(vol.write(h.value(), data).has_value());

    // Unlink while handle is still open
    ASSERT_EQ(vol.unlink("/ephemeral.bin"), core::error::ok);
    EXPECT_EQ(vol.stat("/ephemeral.bin").err(), core::error::not_found);

    // Handle remains readable until closed
    ASSERT_TRUE(vol.seek(h.value(), 0, fs::seek_origin::set).has_value());
    std::array<uint8_t, 4096U> rb{};
    const auto r = vol.read(h.value(), rb);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r.value(), data.size());
    EXPECT_EQ(rb, data);

    // Closing releases inode and data blocks
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    EXPECT_EQ(vol.statvfs().value().free_bytes, free_before);
}

TEST_F(ExtRamTest, SparseTripleIndirectBlockWriteReadAndReclaim)
{
    format_and_mount();
    const auto free_before = vol.statvfs().value().free_bytes;

    auto h = vol.open("/tind_sparse.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    // On 1 KiB blocks: P = 256 -> direct(12) + single(256) + double(65536) = 65804 blocks.
    // Seek to logical block 65810 (inside triple-indirect range!) and write 8 bytes.
    const int64_t tind_off = static_cast<int64_t>(65810U) * 1024;
    ASSERT_TRUE(vol.seek(h.value(), tind_off, fs::seek_origin::set).has_value());
    const uint8_t magic[8]{'T', 'I', 'N', 'D', '2', '0', '2', '6'};
    ASSERT_TRUE(vol.write(h.value(), magic).has_value());

    // Read back from triple-indirect block
    ASSERT_TRUE(vol.seek(h.value(), tind_off, fs::seek_origin::set).has_value());
    std::array<uint8_t, 8U> rb{};
    const auto r = vol.read(h.value(), rb);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r.value(), 8U);
    EXPECT_EQ(std::memcmp(rb.data(), magic, 8U), 0);

    // Read a sparse hole before it -> zeros
    ASSERT_TRUE(vol.seek(h.value(), tind_off - 1024, fs::seek_origin::set).has_value());
    std::array<uint8_t, 16U> hole{};
    hole.fill(0xFFU);
    const auto rh = vol.read(h.value(), hole);
    ASSERT_TRUE(rh.has_value());
    EXPECT_EQ(rh.value(), 16U);
    for (uint8_t b : hole)
    {
        EXPECT_EQ(b, 0U);
    }

    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unlink("/tind_sparse.bin"), core::error::ok);
    EXPECT_EQ(vol.statvfs().value().free_bytes, free_before);
}

TEST(ExtMultiGroupTest, BackupSuperblockValidationDetectsCorruption)
{
    // 10 MiB with 1 KiB blocks? No, >= 4 MiB uses 4 KiB blocks (32768 blocks/group = 128
    // MiB/group). Use 3.5 MiB (< 4 MiB) -> 1 KiB blocks (8192 blocks/group = 8 MiB/group), so let's
    // use file_block_device with 140 MiB sparse file -> 2 block groups with 4 KiB blocks!
    TempFile img("atlas_multigroup");
    ASSERT_FALSE(img.path.empty());

    sim::file_block_device fdev;
    ASSERT_EQ(fdev.open_or_create(img.path.c_str(), (140ULL * 1024ULL * 1024ULL) / 512U, 512U),
              core::error::ok);
    ext::ext_arena arena{};
    ext::ext_volume vol(fdev, arena);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);
    EXPECT_GE(vol.block_group_count(), 2U);
    const uint64_t backup_blk = static_cast<uint64_t>(vol.get_superblock().first_data_block) +
                                static_cast<uint64_t>(vol.get_superblock().blocks_per_group);
    const uint32_t bsz = vol.get_superblock().block_size();
    ASSERT_EQ(vol.unmount(), core::error::ok);

    // Corrupt backup superblock magic in group 1
    std::array<uint8_t, 512U> sec{};
    const uint64_t backup_lba = (backup_blk * bsz) / 512U;
    ASSERT_EQ(fdev.read_sectors(backup_lba, 1U, sec), core::error::ok);
    sec[0x38U] ^= 0xFFU;
    ASSERT_EQ(fdev.write_sectors(backup_lba, 1U, sec), core::error::ok);

    EXPECT_EQ(vol.mount(true), core::error::corrupt_metadata);
}

TEST(ExtInteropTest, Ext4Depth1ExtentTreeTraversal)
{
    // Build a minimal ext4-incompat-extents image (no metadata_csum) with a depth-1 extent tree
    // to directly verify multi-level extent index -> leaf traversal.
    constexpr std::size_t k_img = 2U * 1024U * 1024U;
    std::vector<uint8_t> storage(k_img, 0U);
    sim::span_ram_block_device dev(storage, 512U, false);
    ext::ext_arena arena{};
    ext::ext_volume vol(dev, arena);

    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol.mount(false), core::error::ok);

    // Create a file and allocate 3 blocks via normal ext2 write so we get 3 valid physical blocks
    auto h = vol.open("/ext_tree.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());
    std::vector<uint8_t> dummy(3U * 1024U, 0U);
    ASSERT_TRUE(vol.write(h.value(), dummy).has_value());
    const uint32_t file_ino = static_cast<uint32_t>(vol.file_id(h.value()).value());
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);

    // Inspect inode location in group 0 inode table (block size = 1024, inode size = 128)
    const uint32_t it_block = core::read_le32_unchecked(storage.data() + 2U * 1024U + 8U);
    const std::size_t ino_off =
        static_cast<std::size_t>(it_block) * 1024U + static_cast<std::size_t>(file_ino - 1U) * 128U;

    const uint32_t blk_idx_node = core::read_le32_unchecked(storage.data() + ino_off + 0x28U);
    const uint32_t blk_data_0 = core::read_le32_unchecked(storage.data() + ino_off + 0x2CU);
    const uint32_t blk_data_1 = core::read_le32_unchecked(storage.data() + ino_off + 0x30U);
    ASSERT_GT(blk_idx_node, 0U);
    ASSERT_GT(blk_data_0, 0U);
    ASSERT_GT(blk_data_1, 0U);

    // Write known patterns into blk_data_0 (logical block 0) and blk_data_1 (logical block 2; block
    // 1 is a hole!)
    std::memset(storage.data() + static_cast<std::size_t>(blk_data_0) * 1024U, 0xA1, 1024U);
    std::memset(storage.data() + static_cast<std::size_t>(blk_data_1) * 1024U, 0xB2, 1024U);

    // Build depth-0 leaf extent block in blk_idx_node with 2 extents: [lblock 0 -> blk_data_0],
    // [lblock 2 -> blk_data_1]
    uint8_t* leaf_blk = storage.data() + static_cast<std::size_t>(blk_idx_node) * 1024U;
    std::memset(leaf_blk, 0, 1024U);
    (void)core::store_le16(std::span<uint8_t>(leaf_blk, 1024U), 0U, ext::k_extent_magic);
    (void)core::store_le16(std::span<uint8_t>(leaf_blk, 1024U), 2U, 2U);  // eh_entries = 2
    (void)core::store_le16(std::span<uint8_t>(leaf_blk, 1024U), 4U, 84U); // eh_max
    (void)core::store_le16(std::span<uint8_t>(leaf_blk, 1024U), 6U, 0U);  // eh_depth = 0
    // Leaf 0: lblock 0, len 1, phys blk_data_0
    (void)core::store_le32(std::span<uint8_t>(leaf_blk, 1024U), 12U, 0U);
    (void)core::store_le16(std::span<uint8_t>(leaf_blk, 1024U), 16U, 1U);
    (void)core::store_le16(std::span<uint8_t>(leaf_blk, 1024U), 18U, 0U);
    (void)core::store_le32(std::span<uint8_t>(leaf_blk, 1024U), 20U, blk_data_0);
    // Leaf 1: lblock 2, len 1, phys blk_data_1
    (void)core::store_le32(std::span<uint8_t>(leaf_blk, 1024U), 24U, 2U);
    (void)core::store_le16(std::span<uint8_t>(leaf_blk, 1024U), 28U, 1U);
    (void)core::store_le16(std::span<uint8_t>(leaf_blk, 1024U), 30U, 0U);
    (void)core::store_le32(std::span<uint8_t>(leaf_blk, 1024U), 32U, blk_data_1);

    // Build depth-1 root extent header + 1 index entry in inode.i_block[0..14]
    std::span<uint8_t> root_ext(storage.data() + ino_off + 0x28U, 60U);
    std::memset(root_ext.data(), 0, 60U);
    (void)core::store_le16(root_ext, 0U, ext::k_extent_magic);
    (void)core::store_le16(root_ext, 2U, 1U); // eh_entries = 1
    (void)core::store_le16(root_ext, 4U, 4U); // eh_max = 4
    (void)core::store_le16(root_ext, 6U, 1U); // eh_depth = 1!
    // Index 0: ei_block = 0, ei_leaf = blk_idx_node
    (void)core::store_le32(root_ext, 12U, 0U);
    (void)core::store_le32(root_ext, 16U, blk_idx_node);
    (void)core::store_le16(root_ext, 20U, 0U);

    // Set EXT4_EXTENTS_FL on inode and EXT4_FEATURE_INCOMPAT_EXTENTS in superblock
    (void)core::store_le32(storage, ino_off + 0x20U, ext::inode_flags::extents);
    uint32_t incompat = core::read_le32_unchecked(storage.data() + 1024U + 0x60U);
    incompat |= ext::incompat_flags::extents;
    (void)core::store_le32(storage, 1024U + 0x60U, incompat);

    // Mount RO and read all 3 KiB: block 0 = 0xA1, block 1 = 0x00 (hole), block 2 = 0xB2
    ASSERT_EQ(vol.mount(true), core::error::ok);
    auto hr = vol.open("/ext_tree.bin", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::vector<uint8_t> out(3U * 1024U, 0xFFU);
    const auto rr = vol.read(hr.value(), out);
    ASSERT_TRUE(rr.has_value());
    EXPECT_EQ(rr.value(), 3U * 1024U);
    for (std::size_t i = 0U; i < 1024U; ++i)
    {
        EXPECT_EQ(out[i], 0xA1U);
        EXPECT_EQ(out[1024U + i], 0x00U);
        EXPECT_EQ(out[2048U + i], 0xB2U);
    }
    ASSERT_EQ(vol.close(hr.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);
}

// ── Native ext4 RW Unit & RAM Tests ──────────────────────────────────────────

class Ext4RamTest : public ::testing::Test
{
protected:
    static constexpr std::size_t k_img_bytes = 2U * 1024U * 1024U; // 2 MiB -> 1 KiB blocks
    std::vector<uint8_t> storage = std::vector<uint8_t>(k_img_bytes, 0U);
    sim::span_ram_block_device dev{storage, 512U, false};
    ext::ext_arena arena{};
    ext::ext_volume vol{dev, arena};

    void format_and_mount_ext4()
    {
        ASSERT_EQ(vol.format_ext4(partition::destructive_authorization::authorize()),
                  core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);
    }
};

TEST_F(Ext4RamTest, FormatExt4AndExtentCoalescing)
{
    format_and_mount_ext4();

    EXPECT_EQ(vol.capabilities().fs_name, "ext4");
    EXPECT_TRUE(vol.get_superblock().has_extents());
    EXPECT_TRUE(vol.get_superblock().is_64bit());
    EXPECT_TRUE(vol.get_superblock().has_metadata_csum());
    EXPECT_EQ(vol.get_superblock().inode_size, ext::k_inode_size_ext4);

    auto h = vol.open("/contig.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    // Write 32 KiB sequentially (32 contiguous 1 KiB blocks -> should coalesce into 1 extent!)
    std::vector<uint8_t> payload(32U * 1024U);
    for (std::size_t i = 0U; i < payload.size(); ++i)
    {
        payload[i] = static_cast<uint8_t>((i * 29U + 11U) & 0xFFU);
    }
    const auto w = vol.write(h.value(), payload);
    ASSERT_TRUE(w.has_value());
    EXPECT_EQ(w.value(), payload.size());

    ASSERT_TRUE(vol.seek(h.value(), 0, fs::seek_origin::set).has_value());
    std::vector<uint8_t> rb(payload.size(), 0U);
    const auto r = vol.read(h.value(), rb);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r.value(), payload.size());
    EXPECT_EQ(rb, payload);

    const uint32_t ino_num = static_cast<uint32_t>(vol.file_id(h.value()).value());
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unmount(), core::error::ok);

    // Inspect on-disk inode extent header: depth == 0, entries == 1, len == 32 (coalesced!)
    const uint32_t it_block = core::read_le32_unchecked(storage.data() + 2U * 1024U + 8U);
    const std::size_t ino_off = static_cast<std::size_t>(it_block) * 1024U +
                                static_cast<std::size_t>(ino_num - 1U) * ext::k_inode_size_ext4;
    ext::extent_header eh{};
    ASSERT_TRUE(ext::parse_extent_header(
        std::span<const uint8_t>(storage.data() + ino_off + 0x28U, 12U), eh));
    EXPECT_EQ(eh.magic, ext::k_extent_magic);
    EXPECT_EQ(eh.depth, 0U);
    EXPECT_EQ(eh.entries, 1U);
    ext::extent_leaf leaf{};
    ASSERT_TRUE(ext::parse_extent_leaf(
        std::span<const uint8_t>(storage.data() + ino_off + 0x34U, 12U), leaf));
    EXPECT_EQ(leaf.block, 0U);
    EXPECT_EQ(leaf.len, 32U);
}

TEST_F(Ext4RamTest, ExtentTreeDepth1GrowthLeafSplitAndFullReclaim)
{
    format_and_mount_ext4();
    const auto free_before = vol.statvfs().value().free_bytes;

    auto h = vol.open("/fragmented.bin",
                      fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h.has_value());

    // On 1 KiB blocks with metadata_csum, leaf max_entries = 84.
    // Writing 100 non-contiguous sparse blocks (lblock = 0, 2, 4, ..., 198) forces:
    //   1) Depth-0 (4 inline) -> Depth-1 growth at 5th extent
    //   2) Depth-1 leaf block split at 85th extent (2 external leaf blocks!)
    constexpr uint32_t k_num_extents = 100U;
    for (uint32_t i = 0U; i < k_num_extents; ++i)
    {
        const int64_t off = static_cast<int64_t>(i * 2U) * 1024;
        ASSERT_TRUE(vol.seek(h.value(), off, fs::seek_origin::set).has_value());
        std::array<uint8_t, 16U> tag{};
        tag.fill(static_cast<uint8_t>((i + 1U) & 0xFFU));
        ASSERT_TRUE(vol.write(h.value(), tag).has_value());
    }

    // Verify all 100 written blocks and intervening sparse holes
    for (uint32_t i = 0U; i < k_num_extents; ++i)
    {
        const int64_t off = static_cast<int64_t>(i * 2U) * 1024;
        ASSERT_TRUE(vol.seek(h.value(), off, fs::seek_origin::set).has_value());
        std::array<uint8_t, 16U> rb{};
        const auto r = vol.read(h.value(), rb);
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(r.value(), 16U);
        EXPECT_EQ(rb[0], static_cast<uint8_t>((i + 1U) & 0xFFU));

        if (i + 1U < k_num_extents)
        {
            const int64_t hole_off = static_cast<int64_t>(i * 2U + 1U) * 1024;
            ASSERT_TRUE(vol.seek(h.value(), hole_off, fs::seek_origin::set).has_value());
            std::array<uint8_t, 16U> hb{};
            hb.fill(0xEEU);
            const auto rh = vol.read(h.value(), hb);
            ASSERT_TRUE(rh.has_value());
            EXPECT_EQ(rh.value(), 16U);
            EXPECT_EQ(hb[0], 0U);
        }
    }

    // Partial truncate to half (keeps first 50 extents, frees second leaf block!)
    ASSERT_EQ(vol.truncate(h.value(), static_cast<uint64_t>(100U) * 1024U), core::error::ok);
    ASSERT_TRUE(
        vol.seek(h.value(), static_cast<int64_t>(98U) * 1024, fs::seek_origin::set).has_value());
    std::array<uint8_t, 16U> check_kept{};
    ASSERT_TRUE(vol.read(h.value(), check_kept).has_value());
    EXPECT_EQ(check_kept[0], 50U);

    // Full truncate to 0 and unlink -> 100% of data + extent leaf blocks reclaimed!
    ASSERT_EQ(vol.truncate(h.value(), 0U), core::error::ok);
    ASSERT_EQ(vol.close(h.value()), core::error::ok);
    ASSERT_EQ(vol.unlink("/fragmented.bin"), core::error::ok);

    EXPECT_EQ(vol.statvfs().value().free_bytes, free_before);
}

// ── Real Bidirectional ext4 + JBD2 e2fsprogs Verification ────────────────────

namespace
{

uint64_t debugfs_bmap(const std::string& img_path, const std::string& spec, uint32_t lblock)
{
    const auto out = run_cmd("/usr/sbin/debugfs -R 'bmap " + spec + " " + std::to_string(lblock) +
                             "' " + img_path);
    if (out.exit_code != 0)
    {
        return 0U;
    }
    std::size_t end = out.output.size();
    while (end > 0U && (out.output[end - 1U] == '\n' || out.output[end - 1U] == '\r' ||
                        out.output[end - 1U] == ' '))
    {
        --end;
    }
    std::size_t start = end;
    while (start > 0U && out.output[start - 1U] != '\n')
    {
        --start;
    }
    return std::strtoull(out.output.substr(start, end - start).c_str(), nullptr, 10);
}

} // namespace

TEST(ExtInteropTest, AtlasFormattedExt4PassesE2fsckAndDebugfs)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    // Test both 1 KiB block (2 MiB) and 4 KiB block (16 MiB) ext4 images
    for (const uint64_t img_mb : {uint64_t{2U}, uint64_t{16U}})
    {
        TempFile img("atlas_ext4_out");
        ASSERT_FALSE(img.path.empty());

        sim::file_block_device fdev;
        ASSERT_EQ(fdev.open_or_create(img.path.c_str(), (img_mb * 1024U * 1024U) / 512U, 512U),
                  core::error::ok);

        ext::ext_arena arena{};
        ext::ext_volume vol(fdev, arena);
        ASSERT_EQ(vol.format_ext4(partition::destructive_authorization::authorize()),
                  core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);
        const uint32_t bsz = vol.get_superblock().block_size();

        // Directories, files, symlinks, hard links
        ASSERT_EQ(vol.mkdir("/docs"), core::error::ok);
        ASSERT_EQ(vol.mkdir("/docs/nested"), core::error::ok);

        auto h1 = vol.open("/docs/readme.txt",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h1.has_value());
        const std::string text = "Atlas Native ext4 RW Interop Verified!";
        ASSERT_TRUE(
            vol.write(h1.value(), std::span<const uint8_t>(
                                      reinterpret_cast<const uint8_t*>(text.data()), text.size()))
                .has_value());
        ASSERT_EQ(vol.close(h1.value()), core::error::ok);

        // Multi-extent file (>4 non-contiguous extents forcing depth-1 extent tree + CRC32c tail!)
        auto h2 = vol.open("/docs/nested/multi_ext.bin",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h2.has_value());
        for (uint32_t e = 0U; e < 12U; ++e)
        {
            const int64_t off = static_cast<int64_t>(e * 2U) * static_cast<int64_t>(bsz);
            ASSERT_TRUE(vol.seek(h2.value(), off, fs::seek_origin::set).has_value());
            std::vector<uint8_t> blk(bsz, static_cast<uint8_t>(0x30U + e));
            ASSERT_TRUE(vol.write(h2.value(), blk).has_value());
        }
        // Truncate slightly down to exercise extent trimming + checksum update
        ASSERT_EQ(vol.truncate(h2.value(), static_cast<uint64_t>(18U) * bsz + 123U),
                  core::error::ok);
        ASSERT_EQ(vol.close(h2.value()), core::error::ok);

        // Ephemeral file created and unlinked
        auto h3 = vol.open("/docs/temp.bin",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h3.has_value());
        std::vector<uint8_t> tmp_data(6U * bsz, 0xABU);
        ASSERT_TRUE(vol.write(h3.value(), tmp_data).has_value());
        ASSERT_EQ(vol.close(h3.value()), core::error::ok);
        ASSERT_EQ(vol.unlink("/docs/temp.bin"), core::error::ok);

        // Symlinks (fast + slow) and hardlink
        ASSERT_EQ(vol.symlink("/docs/readme.txt", "/link_readme"), core::error::ok);
        ASSERT_EQ(
            vol.symlink(
                "/docs/nested/"
                "very_long_ext4_symlink_target_exceeding_60_bytes_for_extent_symlink_test.txt",
                "/slow_sym"),
            core::error::ok);
        ASSERT_EQ(vol.link("/docs/readme.txt", "/hard_readme"), core::error::ok);

        ASSERT_EQ(vol.unmount(), core::error::ok);
        fdev.close();

        // Verify with real e2fsck -f -n (0 errors required!)
        const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
        EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed for " << img_mb << " MiB ext4 image:\n"
                                     << fsck.output;

        const auto cat_res = run_cmd("/usr/sbin/debugfs -R 'cat /docs/readme.txt' " + img.path);
        EXPECT_EQ(cat_res.exit_code, 0);
        EXPECT_NE(cat_res.output.find(text), std::string::npos) << cat_res.output;

        const auto stat_hard = run_cmd("/usr/sbin/debugfs -R 'stat /hard_readme' " + img.path);
        EXPECT_EQ(stat_hard.exit_code, 0);
        EXPECT_NE(stat_hard.output.find("Links: 2"), std::string::npos) << stat_hard.output;
    }
}

TEST(ExtInteropTest, Mke2fsExt4ReadModifyTruncateUnlinkAndVerifyWithE2fsck)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    TempFile img("mke2fs_ext4_rw");
    TempFile src("mke2fs_ext4_payload");
    ASSERT_FALSE(img.path.empty());
    ASSERT_FALSE(src.path.empty());

    ASSERT_EQ(::truncate(img.path.c_str(), 16 * 1024 * 1024), 0);
    const auto mk = run_cmd("/usr/sbin/mke2fs -q -F -t ext4 " + img.path);
    ASSERT_EQ(mk.exit_code, 0) << mk.output;

    const std::string linux_payload(12U * 1024U, 'L');
    {
        std::ofstream ofs(src.path, std::ios::binary);
        ofs.write(linux_payload.data(), static_cast<std::streamsize>(linux_payload.size()));
    }
    ASSERT_EQ(run_cmd("/usr/sbin/debugfs -w -R 'mkdir /linux_dir' " + img.path).exit_code, 0);
    ASSERT_EQ(run_cmd("/usr/sbin/debugfs -w -R 'write " + src.path + " /linux_dir/to_trunc.bin' " +
                      img.path)
                  .exit_code,
              0);
    ASSERT_EQ(run_cmd("/usr/sbin/debugfs -w -R 'write " + src.path + " /linux_dir/to_unlink.bin' " +
                      img.path)
                  .exit_code,
              0);

    // Mount RW in Atlas, create/modify/truncate/unlink files including depth-1 extent tree
    {
        sim::file_block_device fdev;
        ASSERT_EQ(fdev.open_or_create(img.path.c_str(), 0U, 512U, false), core::error::ok);
        ext::ext_arena arena{};
        ext::ext_volume vol(fdev, arena);
        ASSERT_EQ(vol.mount(false), core::error::ok);

        // Truncate Linux-created file from 12 KiB down to 5000 bytes
        auto ht = vol.open("/linux_dir/to_trunc.bin", fs::open_flags::read | fs::open_flags::write);
        ASSERT_TRUE(ht.has_value());
        ASSERT_EQ(vol.truncate(ht.value(), 5000U), core::error::ok);
        ASSERT_EQ(vol.close(ht.value()), core::error::ok);

        // Unlink Linux-created file
        ASSERT_EQ(vol.unlink("/linux_dir/to_unlink.bin"), core::error::ok);

        // Create new dir + multi-extent file (>4 non-contiguous extents) + symlink + hardlink
        ASSERT_EQ(vol.mkdir("/atlas_ext4"), core::error::ok);
        auto hm = vol.open("/atlas_ext4/depth1.bin",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(hm.has_value());
        for (uint32_t e = 0U; e < 8U; ++e)
        {
            ASSERT_TRUE(
                vol.seek(hm.value(), static_cast<int64_t>(e * 2U) * 4096, fs::seek_origin::set)
                    .has_value());
            std::array<uint8_t, 64U> blk{};
            blk.fill(static_cast<uint8_t>(0x40U + e));
            ASSERT_TRUE(vol.write(hm.value(), blk).has_value());
        }
        ASSERT_EQ(vol.close(hm.value()), core::error::ok);

        ASSERT_EQ(vol.link("/linux_dir/to_trunc.bin", "/atlas_ext4/hard_trunc.bin"),
                  core::error::ok);
        ASSERT_EQ(vol.symlink("/atlas_ext4/depth1.bin", "/atlas_ext4/sym_depth1"), core::error::ok);

        ASSERT_EQ(vol.unmount(), core::error::ok);
    }

    // Verify with real e2fsck -f -n (0 errors required!)
    const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
    EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed after Atlas ext4 RW mutations:\n" << fsck.output;
}

TEST(ExtInteropTest, Jbd2JournalReplayCommitsSkipsRevokedAndPassesE2fsck)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    TempFile img("mke2fs_ext4_jbd2_replay");
    ASSERT_FALSE(img.path.empty());
    ASSERT_EQ(::truncate(img.path.c_str(), 16 * 1024 * 1024), 0);
    const auto mk = run_cmd("/usr/sbin/mke2fs -q -F -t ext4 " + img.path);
    ASSERT_EQ(mk.exit_code, 0) << mk.output;

    // 1. Create 3 files on the real ext4 image using Atlas RW
    {
        sim::file_block_device fdev;
        ASSERT_EQ(fdev.open_or_create(img.path.c_str(), 0U, 512U, false), core::error::ok);
        ext::ext_arena arena{};
        ext::ext_volume vol(fdev, arena);
        ASSERT_EQ(vol.mount(false), core::error::ok);

        auto write_file = [&](const char* path, std::string_view content)
        {
            auto h = vol.open(path, fs::open_flags::read | fs::open_flags::write |
                                        fs::open_flags::create);
            ASSERT_TRUE(h.has_value());
            ASSERT_TRUE(vol.write(h.value(), std::span<const uint8_t>(
                                                 reinterpret_cast<const uint8_t*>(content.data()),
                                                 content.size()))
                            .has_value());
            ASSERT_EQ(vol.close(h.value()), core::error::ok);
        };

        write_file("/journaled.txt", "OLD_CONTENT_BEFORE_REPLAY");
        write_file("/revoked.txt", "MUST_STAY_UNTOUCHED_REVOKED");
        write_file("/escaped.bin", "0123456789ABCDEF_ORIGINAL");
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }

    // 2. Locate physical data blocks and journal blocks via debugfs
    const uint64_t blk_journaled = debugfs_bmap(img.path, "/journaled.txt", 0U);
    const uint64_t blk_revoked = debugfs_bmap(img.path, "/revoked.txt", 0U);
    const uint64_t blk_escaped = debugfs_bmap(img.path, "/escaped.bin", 0U);
    ASSERT_GT(blk_journaled, 0U);
    ASSERT_GT(blk_revoked, 0U);
    ASSERT_GT(blk_escaped, 0U);

    std::array<uint64_t, 7U> jblks{};
    for (uint32_t i = 0U; i < jblks.size(); ++i)
    {
        jblks[i] = debugfs_bmap(img.path, "<8>", i);
        ASSERT_GT(jblks[i], 0U) << "Missing journal block " << i;
    }

    // 3. Synthesize a complete CSUM_V3 + 64BIT + REVOKE dirty JBD2 transaction!
    //    jblk 0: JBD2 superblock (s_start = 1, s_sequence = 1, incompat = REVOKE|64BIT|CSUM_V3)
    //    jblk 1: DESCRIPTOR (3 tags: blk_journaled, blk_revoked, blk_escaped w/ ESCAPE)
    //    jblk 2: data for blk_journaled ("REPLAYED_BY_ATLAS_JBD2!!!")
    //    jblk 3: data for blk_revoked ("SHOULD_NOT_BE_WRITTEN!!!!")
    //    jblk 4: data for blk_escaped (0x00000000 + "ESCAPED_OK!" -> restores 0xC03B3998)
    //    jblk 5: REVOKE (revokes blk_revoked)
    //    jblk 6: COMMIT (seq = 1)
    {
        sim::file_block_device fdev;
        ASSERT_EQ(fdev.open_or_create(img.path.c_str(), 0U, 512U, false), core::error::ok);

        constexpr uint32_t bsz = 4096U;
        constexpr uint32_t spb = bsz / 512U;
        constexpr uint32_t tx_seq = 1U;

        auto read_fs_blk = [&](uint64_t blk, std::vector<uint8_t>& out)
        {
            out.assign(bsz, 0U);
            ASSERT_EQ(fdev.read_sectors(blk * spb, spb, out), core::error::ok);
        };
        auto write_fs_blk = [&](uint64_t blk, const std::vector<uint8_t>& data)
        { ASSERT_EQ(fdev.write_sectors(blk * spb, spb, data), core::error::ok); };

        std::vector<uint8_t> jsb;
        read_fs_blk(jblks[0], jsb);
        const uint32_t j_incompat =
            ext::jbd2::incompat_revoke | ext::jbd2::incompat_64bit | ext::jbd2::incompat_csum_v3;
        (void)core::store_be32(jsb, 0x18U, tx_seq);
        (void)core::store_be32(jsb, 0x1CU, 1U); // s_start = 1 (dirty!)
        (void)core::store_be32(jsb, 0x28U, j_incompat);
        jsb[0x50U] = ext::jbd2::csum_type_crc32c;
        const uint32_t jsb_csum = ext::compute_jbd2_superblock_checksum(jsb);
        (void)core::store_be32(jsb, 0xFCU, jsb_csum);
        write_fs_blk(jblks[0], jsb);

        const uint32_t j_seed =
            ext::crc32c_raw(~uint32_t{0U}, std::span<const uint8_t>(jsb.data() + 0x30U, 16U));

        auto calc_data_csum = [&](const std::vector<uint8_t>& dblk) -> uint32_t
        {
            uint8_t be_seq[4]{};
            (void)core::store_be32(be_seq, 0U, tx_seq);
            uint32_t c = ext::crc32c_raw(j_seed, be_seq);
            return ext::crc32c_raw(c, dblk);
        };

        // Prepare 3 journal data blocks
        std::vector<uint8_t> d_journaled(bsz, 0U);
        const std::string new_j_str = "REPLAYED_BY_ATLAS_JBD2!!!";
        std::memcpy(d_journaled.data(), new_j_str.data(), new_j_str.size());

        std::vector<uint8_t> d_revoked(bsz, 0U);
        const std::string bad_r_str = "SHOULD_NOT_BE_WRITTEN!!!!";
        std::memcpy(d_revoked.data(), bad_r_str.data(), bad_r_str.size());

        std::vector<uint8_t> d_escaped(bsz, 0U);
        // First 4 bytes zeroed because JBD2_FLAG_ESCAPE is set; bytes [4..25) carry payload
        const std::string esc_tail = "ESCAPED_MAGIC_RESTORE";
        std::memcpy(d_escaped.data() + 4U, esc_tail.data(), esc_tail.size());

        write_fs_blk(jblks[2], d_journaled);
        write_fs_blk(jblks[3], d_revoked);
        write_fs_blk(jblks[4], d_escaped);

        // Build DESCRIPTOR block (jblks[1]) with CSUM_V3 16-byte tags
        std::vector<uint8_t> desc(bsz, 0U);
        (void)core::store_be32(desc, 0U, ext::k_jbd2_magic);
        (void)core::store_be32(desc, 4U, ext::jbd2::blocktype_descriptor);
        (void)core::store_be32(desc, 8U, tx_seq);
        auto write_tag3 = [&](std::size_t off, uint64_t fs_blk, uint32_t flags, uint32_t csum)
        {
            (void)core::store_be32(desc, off + 0U, static_cast<uint32_t>(fs_blk & 0xFFFFFFFFU));
            (void)core::store_be32(desc, off + 4U, flags);
            (void)core::store_be32(desc, off + 8U, static_cast<uint32_t>(fs_blk >> 32U));
            (void)core::store_be32(desc, off + 12U, csum);
        };
        write_tag3(12U, blk_journaled, ext::jbd2::flag_same_uuid, calc_data_csum(d_journaled));
        write_tag3(28U, blk_revoked, ext::jbd2::flag_same_uuid, calc_data_csum(d_revoked));
        write_tag3(44U, blk_escaped,
                   ext::jbd2::flag_same_uuid | ext::jbd2::flag_escape | ext::jbd2::flag_last_tag,
                   calc_data_csum(d_escaped));
        const uint32_t desc_tail_csum = ext::crc32c_raw(j_seed, desc);
        (void)core::store_be32(desc, bsz - 4U, desc_tail_csum);
        write_fs_blk(jblks[1], desc);

        // Build REVOKE block (jblks[5]) revoking blk_revoked (64-bit entry = 8 bytes)
        std::vector<uint8_t> rev(bsz, 0U);
        (void)core::store_be32(rev, 0U, ext::k_jbd2_magic);
        (void)core::store_be32(rev, 4U, ext::jbd2::blocktype_revoke);
        (void)core::store_be32(rev, 8U, tx_seq);
        (void)core::store_be32(rev, 12U, 24U); // r_count = 16 + 8
        (void)core::store_be64(rev, 16U, blk_revoked);
        const uint32_t rev_tail_csum = ext::crc32c_raw(j_seed, rev);
        (void)core::store_be32(rev, bsz - 4U, rev_tail_csum);
        write_fs_blk(jblks[5], rev);

        // Build COMMIT block (jblks[6])
        std::vector<uint8_t> com(bsz, 0U);
        (void)core::store_be32(com, 0U, ext::k_jbd2_magic);
        (void)core::store_be32(com, 4U, ext::jbd2::blocktype_commit);
        (void)core::store_be32(com, 8U, tx_seq);
        const uint32_t com_csum = ext::crc32c_raw(j_seed, com);
        (void)core::store_be32(com, 0x10U, com_csum);
        write_fs_blk(jblks[6], com);

        // Set INCOMPAT_RECOVER on ext4 superblock and update its CRC32c
        std::array<uint8_t, 1024U> sb_raw{};
        ASSERT_EQ(fdev.read_sectors(2U, 2U, sb_raw), core::error::ok);
        uint32_t incompat = core::read_le32_unchecked(sb_raw.data() + 0x60U);
        incompat |= ext::incompat_flags::recover;
        (void)core::store_le32(sb_raw, 0x60U, incompat);
        const uint32_t sb_csum = ext::compute_superblock_checksum(sb_raw);
        (void)core::store_le32(sb_raw, 0x3FCU, sb_csum);
        ASSERT_EQ(fdev.write_sectors(2U, 2U, sb_raw), core::error::ok);
        ASSERT_EQ(fdev.sync(), core::error::ok);
    }

    // 4. Mount RW in Atlas -> MUST replay journal, skip revoked, restore escape magic, clear flags!
    {
        sim::file_block_device fdev;
        ASSERT_EQ(fdev.open_or_create(img.path.c_str(), 0U, 512U, false), core::error::ok);
        ext::ext_arena arena{};
        ext::ext_volume vol(fdev, arena);

        ASSERT_EQ(vol.mount(false), core::error::ok);
        EXPECT_FALSE(vol.journal_status().dirty);
        EXPECT_EQ(vol.journal_status().start, 0U);
        EXPECT_EQ(vol.get_superblock().feature_incompat & ext::incompat_flags::recover, 0U);

        auto read_file_str = [&](const char* path) -> std::string
        {
            auto h = vol.open(path, fs::open_flags::read);
            EXPECT_TRUE(h.has_value());
            if (!h.has_value())
            {
                return {};
            }
            std::array<uint8_t, 64U> buf{};
            const auto r = vol.read(h.value(), buf);
            EXPECT_TRUE(r.has_value());
            (void)vol.close(h.value());
            return std::string(reinterpret_cast<const char*>(buf.data()),
                               r.has_value() ? r.value() : 0U);
        };

        EXPECT_EQ(read_file_str("/journaled.txt"), "REPLAYED_BY_ATLAS_JBD2!!!");
        EXPECT_EQ(read_file_str("/revoked.txt"), "MUST_STAY_UNTOUCHED_REVOKED");

        const std::string esc = read_file_str("/escaped.bin");
        ASSERT_EQ(esc.size(), 25U);
        EXPECT_EQ(static_cast<uint8_t>(esc[0]), 0xC0U);
        EXPECT_EQ(static_cast<uint8_t>(esc[1]), 0x3BU);
        EXPECT_EQ(static_cast<uint8_t>(esc[2]), 0x39U);
        EXPECT_EQ(static_cast<uint8_t>(esc[3]), 0x98U);
        EXPECT_EQ(esc.substr(4U), "ESCAPED_MAGIC_RESTORE");

        ASSERT_EQ(vol.unmount(), core::error::ok);
    }

    // 5. Verify with real e2fsck -f -n (0 errors required!)
    const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
    EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed after JBD2 replay:\n" << fsck.output;
}

TEST(ExtInteropTest, Jbd2RejectsUnsupportedIncompatAndCorruptChecksum)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    TempFile img("mke2fs_ext4_jbd2_reject");
    ASSERT_FALSE(img.path.empty());
    ASSERT_EQ(::truncate(img.path.c_str(), 16 * 1024 * 1024), 0);
    ASSERT_EQ(run_cmd("/usr/sbin/mke2fs -q -F -t ext4 " + img.path).exit_code, 0);

    const uint64_t jblk0 = debugfs_bmap(img.path, "<8>", 0U);
    ASSERT_GT(jblk0, 0U);

    sim::file_block_device fdev;
    ASSERT_EQ(fdev.open_or_create(img.path.c_str(), 0U, 512U, false), core::error::ok);
    constexpr uint32_t bsz = 4096U;
    constexpr uint32_t spb = bsz / 512U;

    std::vector<uint8_t> orig_jsb(bsz, 0U);
    ASSERT_EQ(fdev.read_sectors(jblk0 * spb, spb, orig_jsb), core::error::ok);

    // 1. Unsupported JBD2 incompat flag (fast_commit) -> error::unsupported
    {
        auto jsb = orig_jsb;
        (void)core::store_be32(jsb, 0x28U, ext::jbd2::incompat_fast_commit);
        ASSERT_EQ(fdev.write_sectors(jblk0 * spb, spb, jsb), core::error::ok);
        ext::ext_arena arena{};
        ext::ext_volume vol(fdev, arena);
        EXPECT_EQ(vol.mount(false), core::error::unsupported);
    }

    // 2. Corrupt JBD2 superblock CRC32c under CSUM_V3 -> error::corrupt_metadata
    {
        auto jsb = orig_jsb;
        (void)core::store_be32(jsb, 0x28U, ext::jbd2::incompat_csum_v3);
        jsb[0x50U] = ext::jbd2::csum_type_crc32c;
        (void)core::store_be32(jsb, 0xFCU, 0xDEADBEEFU); // Bad checksum
        ASSERT_EQ(fdev.write_sectors(jblk0 * spb, spb, jsb), core::error::ok);
        ext::ext_arena arena{};
        ext::ext_volume vol(fdev, arena);
        EXPECT_EQ(vol.mount(false), core::error::corrupt_metadata);
    }
}

// ── JBD2 Write-Transaction & Power-Loss Crash-Consistency Qualification ──────

namespace
{

class PowerCutBlockDevice final : public block::block_device
{
public:
    enum class cut_mode : uint8_t
    {
        none = 0U,
        /// Allow JBD2_COMMIT_BLOCK (and its sync) to hit disk, then cut power before home
        /// checkpoint.
        after_jbd2_commit = 1U,
        /// Allow JBD2_DESCRIPTOR_BLOCK + 1 journaled block, then cut power before commit.
        after_jbd2_descriptor_and_one_block = 2U,
        /// Write only the first 512B sector of JBD2_DESCRIPTOR_BLOCK (torn write), then cut power.
        torn_jbd2_descriptor = 3U,
    };

    explicit PowerCutBlockDevice(block::block_device& inner) noexcept
        : m_inner(inner)
    {
    }

    ~PowerCutBlockDevice() = default;

    void arm(cut_mode mode) noexcept
    {
        m_mode = mode;
        m_power_cut = false;
        m_cut_pending_after_sync = false;
        m_seen_descriptor = false;
        m_blocks_after_descriptor = 0U;
        m_commit_blocks_written = 0U;
    }

    void restore_power() noexcept
    {
        m_mode = cut_mode::none;
        m_power_cut = false;
        m_cut_pending_after_sync = false;
        m_seen_descriptor = false;
        m_blocks_after_descriptor = 0U;
    }

    [[nodiscard]] bool power_was_cut() const noexcept
    {
        return m_power_cut;
    }
    [[nodiscard]] uint32_t commit_blocks_written() const noexcept
    {
        return m_commit_blocks_written;
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        return m_inner.info();
    }
    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_inner.is_present();
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba, uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        return m_inner.read_sectors(lba, count, out);
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba, uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        if (m_power_cut)
        {
            return core::error::io_error;
        }

        const bool is_jbd2_hdr =
            (data.size() >= 12U) && (core::read_be32_unchecked(data.data()) == ext::k_jbd2_magic);
        const uint32_t btype = is_jbd2_hdr ? core::read_be32_unchecked(data.data() + 4U) : 0U;

        if (m_mode == cut_mode::torn_jbd2_descriptor && is_jbd2_hdr &&
            btype == ext::jbd2::blocktype_descriptor)
        {
            // Simulate torn write: only first sector hits disk, tail CRC32c is missing!
            const uint32_t sec_sz = m_inner.info().sector_size;
            (void)m_inner.write_sectors(lba, 1U, data.subspan(0U, sec_sz));
            (void)m_inner.sync();
            m_power_cut = true;
            return core::error::io_error;
        }

        if (m_mode == cut_mode::after_jbd2_descriptor_and_one_block)
        {
            if (is_jbd2_hdr && btype == ext::jbd2::blocktype_descriptor)
            {
                m_seen_descriptor = true;
                m_blocks_after_descriptor = 0U;
            }
            else if (m_seen_descriptor)
            {
                ++m_blocks_after_descriptor;
                if (m_blocks_after_descriptor >= 2U)
                {
                    m_power_cut = true;
                    return core::error::io_error;
                }
            }
        }

        const core::error err = m_inner.write_sectors(lba, count, data);
        if (err != core::error::ok)
        {
            return err;
        }

        if (is_jbd2_hdr && btype == ext::jbd2::blocktype_commit)
        {
            ++m_commit_blocks_written;
            if (m_mode == cut_mode::after_jbd2_commit)
            {
                // Allow the commit sync() to succeed, then cut power before home checkpoint writes!
                m_cut_pending_after_sync = true;
            }
        }

        return core::error::ok;
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        if (m_power_cut)
        {
            return core::error::io_error;
        }
        const core::error err = m_inner.sync();
        if (m_cut_pending_after_sync)
        {
            m_cut_pending_after_sync = false;
            m_power_cut = true;
        }
        return err;
    }

private:
    block::block_device& m_inner;
    cut_mode m_mode{cut_mode::none};
    bool m_power_cut{false};
    bool m_cut_pending_after_sync{false};
    bool m_seen_descriptor{false};
    uint32_t m_blocks_after_descriptor{0U};
    uint32_t m_commit_blocks_written{0U};
};

} // namespace

// Case C: Normal clean journaled ext4 format + multi-file CRUD + sync + unmount -> e2fsck 0 errors
TEST(ExtJbd2WriteTest, FormatExt4WithJournalMultiFileCrudPassesE2fsck)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    for (const uint64_t img_mb : {uint64_t{2U}, uint64_t{16U}})
    {
        TempFile img("atlas_ext4_jbd2_clean");
        ASSERT_FALSE(img.path.empty());

        sim::file_block_device fdev;
        ASSERT_EQ(fdev.open_or_create(img.path.c_str(), (img_mb * 1024U * 1024U) / 512U, 512U),
                  core::error::ok);
        PowerCutBlockDevice pcdev(fdev);

        ext::ext_arena arena{};
        ext::ext_volume vol(pcdev, arena);
        ASSERT_EQ(vol.format_ext4(partition::destructive_authorization::authorize(), true),
                  core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);

        // Verify journaled metadata & durability capability
        EXPECT_TRUE(vol.get_superblock().has_journal());
        EXPECT_EQ(vol.get_superblock().journal_inum, ext::k_journal_inode);
        EXPECT_TRUE(vol.journal_status().present);
        EXPECT_TRUE(vol.journal_status().valid);
        EXPECT_FALSE(vol.journal_status().dirty);
        EXPECT_TRUE(vol.journal_status().has_csum_v3());
        EXPECT_TRUE(vol.journal_status().is_64bit());
        EXPECT_EQ(vol.journal_status().uuid, vol.get_superblock().uuid);
        EXPECT_EQ(vol.capabilities().durability, fs::durability_model::power_loss_atomic);

        const uint32_t bsz = vol.get_superblock().block_size();
        const uint32_t seq_start = vol.journal_status().sequence;

        // Multi-file CRUD: mkdir, create, write, rename, truncate, unlink, symlink, hardlink, sync
        ASSERT_EQ(vol.mkdir("/app"), core::error::ok);
        ASSERT_EQ(vol.mkdir("/app/logs"), core::error::ok);

        auto h1 = vol.open("/app/config.txt",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h1.has_value());
        const std::string cfg = "journaled=true\nmode=metadata_ordered\n";
        ASSERT_TRUE(vol.write(h1.value(),
                              std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cfg.data()),
                                                       cfg.size()))
                        .has_value());
        ASSERT_EQ(vol.sync_file(h1.value()), core::error::ok);
        ASSERT_EQ(vol.close(h1.value()), core::error::ok);

        // Multi-block file + truncate
        auto h2 = vol.open("/app/logs/data.bin",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h2.has_value());
        std::vector<uint8_t> payload(6U * bsz, 0x5AU);
        ASSERT_TRUE(vol.write(h2.value(), payload).has_value());
        ASSERT_EQ(vol.truncate(h2.value(), 2U * bsz + 77U), core::error::ok);
        ASSERT_EQ(vol.close(h2.value()), core::error::ok);

        // Rename + unlink + symlink + hardlink
        ASSERT_EQ(vol.rename("/app/logs/data.bin", "/app/logs/data_renamed.bin"), core::error::ok);
        auto h3 = vol.open("/app/ephemeral.tmp",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h3.has_value());
        ASSERT_TRUE(
            vol.write(h3.value(), std::span<const uint8_t>(payload.data(), bsz)).has_value());
        ASSERT_EQ(vol.close(h3.value()), core::error::ok);
        ASSERT_EQ(vol.unlink("/app/ephemeral.tmp"), core::error::ok);

        ASSERT_EQ(vol.symlink("/app/config.txt", "/app/cfg_link"), core::error::ok);
        ASSERT_EQ(vol.link("/app/config.txt", "/app/config_hard.txt"), core::error::ok);
        ASSERT_EQ(vol.sync_volume(), core::error::ok);

        // Confirm real JBD2 transactions were committed and sequence advanced
        EXPECT_GT(pcdev.commit_blocks_written(), 5U);
        EXPECT_GT(vol.journal_status().sequence, seq_start);
        EXPECT_FALSE(vol.journal_status().dirty);
        EXPECT_EQ(vol.journal_status().start, 0U);
        EXPECT_EQ(vol.get_superblock().feature_incompat & ext::incompat_flags::recover, 0U);

        ASSERT_EQ(vol.unmount(), core::error::ok);
        fdev.close();

        // Verify with real e2fsck -f -n (0 errors required!)
        const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
        EXPECT_EQ(fsck.exit_code, 0)
            << "e2fsck failed for " << img_mb << " MiB journaled ext4 image:\n"
            << fsck.output;
    }
}

// Case A: Crash AFTER JBD2 commit, BEFORE home-block checkpoint -> replay restores exact state!
TEST(ExtJbd2WriteTest, CrashAfterJbd2CommitBeforeCheckpointRecoversAndPassesE2fsck)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    TempFile img("atlas_ext4_jbd2_case_a");
    ASSERT_FALSE(img.path.empty());

    sim::file_block_device fdev;
    ASSERT_EQ(fdev.open_or_create(img.path.c_str(), (16ULL * 1024ULL * 1024ULL) / 512U, 512U),
              core::error::ok);
    PowerCutBlockDevice pcdev(fdev);

    // 1. Format journaled ext4 and create a baseline file cleanly
    {
        ext::ext_arena arena{};
        ext::ext_volume vol(pcdev, arena);
        ASSERT_EQ(vol.format_ext4(partition::destructive_authorization::authorize(), true),
                  core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);

        auto h = vol.open("/baseline.txt",
                          fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h.has_value());
        const std::string base = "BASELINE_CONTENT_OK";
        ASSERT_TRUE(
            vol.write(h.value(), std::span<const uint8_t>(
                                     reinterpret_cast<const uint8_t*>(base.data()), base.size()))
                .has_value());
        ASSERT_EQ(vol.close(h.value()), core::error::ok);

        // Pre-create target file, then arm power cut AFTER JBD2 commit on write()!
        auto h2 = vol.open("/committed_after_crash.txt",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h2.has_value());

        const std::string committed_payload =
            "DURABLY_COMMITTED_IN_JBD2_BEFORE_CHECKPOINT_POWER_LOSS!";
        pcdev.arm(PowerCutBlockDevice::cut_mode::after_jbd2_commit);
        const auto wres = vol.write(
            h2.value(),
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(committed_payload.data()),
                                     committed_payload.size()));
        EXPECT_FALSE(wres.has_value());
        EXPECT_EQ(wres.err(), core::error::io_error);
        EXPECT_TRUE(pcdev.power_was_cut());
        EXPECT_EQ(pcdev.commit_blocks_written(), 1U);
        // Simulate abrupt power loss (unmount fails due to cut power; volume dropped)
        (void)vol.unmount();
    }

    // 2. Restore power and verify RO inspection sees dirty journal (home checkpoint never ran!)
    pcdev.restore_power();
    {
        ext::ext_arena arena{};
        ext::ext_volume vol(pcdev, arena);
        ASSERT_EQ(vol.mount(true), core::error::ok);
        EXPECT_TRUE(vol.journal_status().dirty);
        EXPECT_NE(vol.journal_status().start, 0U);
        EXPECT_NE(vol.get_superblock().feature_incompat & ext::incompat_flags::recover, 0U);
        // Before replay, home inode size is still 0!
        const auto st = vol.stat("/committed_after_crash.txt");
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st.value().size, 0U);
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }

    // 3. Remount RW in Atlas -> replay_journal() replays committed transaction & restores exact
    // state!
    {
        ext::ext_arena arena{};
        ext::ext_volume vol(pcdev, arena);
        ASSERT_EQ(vol.mount(false), core::error::ok);
        EXPECT_FALSE(vol.journal_status().dirty);
        EXPECT_EQ(vol.journal_status().start, 0U);
        EXPECT_EQ(vol.get_superblock().feature_incompat & ext::incompat_flags::recover, 0U);

        const std::string expected = "DURABLY_COMMITTED_IN_JBD2_BEFORE_CHECKPOINT_POWER_LOSS!";
        auto h = vol.open("/committed_after_crash.txt", fs::open_flags::read);
        ASSERT_TRUE(h.has_value());
        std::array<uint8_t, 128U> buf{};
        const auto r = vol.read(h.value(), buf);
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(std::string(reinterpret_cast<const char*>(buf.data()), r.value()), expected);
        ASSERT_EQ(vol.close(h.value()), core::error::ok);

        // Baseline file also intact
        auto hb = vol.open("/baseline.txt", fs::open_flags::read);
        ASSERT_TRUE(hb.has_value());
        const auto rb = vol.read(hb.value(), buf);
        ASSERT_TRUE(rb.has_value());
        EXPECT_EQ(std::string(reinterpret_cast<const char*>(buf.data()), rb.value()),
                  "BASELINE_CONTENT_OK");
        ASSERT_EQ(vol.close(hb.value()), core::error::ok);

        ASSERT_EQ(vol.unmount(), core::error::ok);
    }
    fdev.close();

    // 4. Verify with real e2fsck -f -n (0 errors required!)
    const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
    EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed after Case A recovery:\n" << fsck.output;
}

// Case B: Crash MID-TRANSACTION before JBD2 commit -> uncommitted tx ignored & e2fsck 0 errors!
TEST(ExtJbd2WriteTest, CrashMidTransactionBeforeCommitDiscardsTxAndPassesE2fsck)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    for (const auto mode : {PowerCutBlockDevice::cut_mode::after_jbd2_descriptor_and_one_block,
                            PowerCutBlockDevice::cut_mode::torn_jbd2_descriptor})
    {
        TempFile img("atlas_ext4_jbd2_case_b");
        ASSERT_FALSE(img.path.empty());

        sim::file_block_device fdev;
        ASSERT_EQ(fdev.open_or_create(img.path.c_str(), (16ULL * 1024ULL * 1024ULL) / 512U, 512U),
                  core::error::ok);
        PowerCutBlockDevice pcdev(fdev);

        // 1. Format journaled ext4 and write baseline file cleanly
        {
            ext::ext_arena arena{};
            ext::ext_volume vol(pcdev, arena);
            ASSERT_EQ(vol.format_ext4(partition::destructive_authorization::authorize(), true),
                      core::error::ok);
            ASSERT_EQ(vol.mount(false), core::error::ok);

            auto h = vol.open("/keep_me.txt", fs::open_flags::read | fs::open_flags::write |
                                                  fs::open_flags::create);
            ASSERT_TRUE(h.has_value());
            const std::string base = "MUST_SURVIVE_UNCOMMITTED_CRASH";
            ASSERT_TRUE(vol.write(h.value(),
                                  std::span<const uint8_t>(
                                      reinterpret_cast<const uint8_t*>(base.data()), base.size()))
                            .has_value());
            ASSERT_EQ(vol.close(h.value()), core::error::ok);

            // Arm mid-transaction power cut BEFORE commit block hits disk!
            pcdev.arm(mode);
            const core::error rerr = vol.rename("/keep_me.txt", "/should_not_exist.txt");
            EXPECT_EQ(rerr, core::error::io_error);
            EXPECT_TRUE(pcdev.power_was_cut());
            EXPECT_EQ(pcdev.commit_blocks_written(), 0U);
            (void)vol.unmount();
        }

        // 2. Restore power and remount RW -> uncommitted tx cleanly ignored!
        pcdev.restore_power();
        {
            ext::ext_arena arena{};
            ext::ext_volume vol(pcdev, arena);
            ASSERT_EQ(vol.mount(false), core::error::ok);
            EXPECT_FALSE(vol.journal_status().dirty);
            EXPECT_EQ(vol.journal_status().start, 0U);
            EXPECT_EQ(vol.get_superblock().feature_incompat & ext::incompat_flags::recover, 0U);

            // Original file still exists with exact content; uncommitted rename did not take effect
            EXPECT_EQ(vol.stat("/should_not_exist.txt").err(), core::error::not_found);
            auto h = vol.open("/keep_me.txt", fs::open_flags::read);
            ASSERT_TRUE(h.has_value());
            std::array<uint8_t, 64U> buf{};
            const auto r = vol.read(h.value(), buf);
            ASSERT_TRUE(r.has_value());
            EXPECT_EQ(std::string(reinterpret_cast<const char*>(buf.data()), r.value()),
                      "MUST_SURVIVE_UNCOMMITTED_CRASH");
            ASSERT_EQ(vol.close(h.value()), core::error::ok);

            ASSERT_EQ(vol.unmount(), core::error::ok);
        }
        fdev.close();

        // 3. Verify with real e2fsck -f -n (0 errors required!)
        const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
        EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed after Case B recovery:\n" << fsck.output;
    }
}

// Case D: Journaled metadata block starting with JBD2 magic (0xC03B3998) escaped & recovered!
TEST(ExtJbd2WriteTest, CrashAfterCommitWithEscapeMagicBlockRestoresMagicAndPassesE2fsck)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    TempFile img("atlas_ext4_jbd2_escape");
    ASSERT_FALSE(img.path.empty());

    sim::file_block_device fdev;
    ASSERT_EQ(fdev.open_or_create(img.path.c_str(), (16ULL * 1024ULL * 1024ULL) / 512U, 512U),
              core::error::ok);
    PowerCutBlockDevice pcdev(fdev);

    // Slow symlink target (>60 bytes) starting with JBD2 magic bytes 0xC0 0x3B 0x39 0x98
    std::string escape_target;
    escape_target.push_back(static_cast<char>(0xC0));
    escape_target.push_back(static_cast<char>(0x3B));
    escape_target.push_back(static_cast<char>(0x39));
    escape_target.push_back(static_cast<char>(0x98));
    escape_target += "_slow_symlink_target_exceeding_60_bytes_to_trigger_jbd2_flag_escape_in_tx";
    ASSERT_GT(escape_target.size(), ext::k_fast_symlink_max);

    {
        ext::ext_arena arena{};
        ext::ext_volume vol(pcdev, arena);
        ASSERT_EQ(vol.format_ext4(partition::destructive_authorization::authorize(), true),
                  core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);

        pcdev.arm(PowerCutBlockDevice::cut_mode::after_jbd2_commit);
        EXPECT_EQ(vol.symlink(escape_target, "/escape_sym"), core::error::io_error);
        EXPECT_TRUE(pcdev.power_was_cut());
        EXPECT_EQ(pcdev.commit_blocks_written(), 1U);
        (void)vol.unmount();
    }

    pcdev.restore_power();
    {
        ext::ext_arena arena{};
        ext::ext_volume vol(pcdev, arena);
        ASSERT_EQ(vol.mount(false), core::error::ok);

        std::array<char, 256U> out{};
        const auto rl = vol.readlink("/escape_sym", out);
        ASSERT_TRUE(rl.has_value());
        EXPECT_EQ(std::string(out.data(), rl.value()), escape_target);

        ASSERT_EQ(vol.unmount(), core::error::ok);
    }
    fdev.close();

    const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
    EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed after JBD2 escape-magic recovery:\n"
                                 << fsck.output;
}

// ── Configurable JBD2 Staging & Revoke Capacities ────────────────────────────

TEST(ExtJbd2ConfigTest, SmallMcuAndLargeArenaCapacitiesAndFloorEnforcement)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    // 1. Small MCU workspace (8 tx blocks, 64 revokes)
    {
        TempFile img("atlas_ext4_mcu_arena");
        ASSERT_FALSE(img.path.empty());
        sim::file_block_device fdev;
        ASSERT_EQ(fdev.open_or_create(img.path.c_str(), (2ULL * 1024ULL * 1024ULL) / 512U, 512U),
                  core::error::ok);

        ext::ext_arena_storage<8U, 64U> small_arena{};
        ext::ext_volume vol(fdev, small_arena);
        EXPECT_EQ(vol.tx_capacity(), 8U);
        EXPECT_EQ(vol.tx_flush_threshold(), 4U);
        EXPECT_EQ(vol.revoke_capacity(), 64U);

        ASSERT_EQ(vol.format_ext4(partition::destructive_authorization::authorize(), true),
                  core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);
        ASSERT_EQ(vol.mkdir("/mcu"), core::error::ok);
        auto h = vol.open("/mcu/log.bin",
                          fs::open_flags::create | fs::open_flags::write | fs::open_flags::read);
        ASSERT_TRUE(h.has_value());
        std::vector<uint8_t> payload(12U * 1024U, 0x5AU);
        const auto w = vol.write(h.value(), payload);
        ASSERT_TRUE(w.has_value());
        EXPECT_EQ(w.value(), payload.size());
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
        ASSERT_EQ(vol.unmount(), core::error::ok);
        fdev.close();

        const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
        EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed on MCU arena image:\n" << fsck.output;
    }

    // 2. Large workspace (64 tx blocks, 512 revokes)
    {
        TempFile img("atlas_ext4_large_arena");
        ASSERT_FALSE(img.path.empty());
        sim::file_block_device fdev;
        ASSERT_EQ(fdev.open_or_create(img.path.c_str(), (16ULL * 1024ULL * 1024ULL) / 512U, 512U),
                  core::error::ok);

        ext::ext_arena_storage<64U, 512U> large_arena{};
        ext::ext_volume vol(fdev, large_arena);
        EXPECT_EQ(vol.tx_capacity(), 64U);
        EXPECT_EQ(vol.tx_flush_threshold(), 58U);
        EXPECT_EQ(vol.revoke_capacity(), 512U);

        ASSERT_EQ(vol.format_ext4(partition::destructive_authorization::authorize(), true),
                  core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);
        ASSERT_EQ(vol.mkdir("/big"), core::error::ok);
        auto h = vol.open("/big/data.bin", fs::open_flags::create | fs::open_flags::write);
        ASSERT_TRUE(h.has_value());
        std::vector<uint8_t> payload(32U * 1024U, 0xA5U);
        const auto w = vol.write(h.value(), payload);
        ASSERT_TRUE(w.has_value());
        EXPECT_EQ(w.value(), payload.size());
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
        ASSERT_EQ(vol.unmount(), core::error::ok);
        fdev.close();

        const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
        EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed on large arena image:\n" << fsck.output;
    }

    // 3. Minimum viable floor enforcement (< 8 tx blocks rejected cleanly by mount())
    {
        std::vector<uint8_t> storage(2ULL * 1024ULL * 1024ULL, 0U);
        sim::span_ram_block_device rdev(storage, 512U, false);
        ext::ext_arena_storage<8U, 64U> backing{};
        {
            ext::ext_volume fmt_vol(rdev, backing);
            ASSERT_EQ(fmt_vol.format_ext4(partition::destructive_authorization::authorize(), true),
                      core::error::ok);
        }

        ext::ext_arena_view undersized_view(backing);
        undersized_view.jbd2_tx_fs_blocks = undersized_view.jbd2_tx_fs_blocks.subspan(0U, 4U);
        undersized_view.jbd2_tx_data = undersized_view.jbd2_tx_data.subspan(0U, 4U);

        ext::ext_volume vol(rdev, undersized_view);
        EXPECT_EQ(vol.tx_capacity(), 4U);
        EXPECT_EQ(vol.mount(false), core::error::invalid_argument);
        EXPECT_FALSE(vol.is_mounted());
    }
}

TEST(ExtJbd2ConfigTest, RevokeTableExhaustionFailsCleanlyBeforePass3)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    TempFile img("atlas_ext4_revoke_exhaust");
    ASSERT_FALSE(img.path.empty());

    sim::file_block_device fdev;
    ASSERT_EQ(fdev.open_or_create(img.path.c_str(), (16ULL * 1024ULL * 1024ULL) / 512U, 512U),
              core::error::ok);

    // Format a clean journaled 4 KiB-block ext4 image and create a target file
    uint32_t j_ino_phys0 = 0U;
    uint32_t target_blk = 0U;
    std::array<uint8_t, 16U> j_uuid{};
    uint32_t j_seq = 1U;
    uint32_t j_first = 1U;
    uint32_t bsz = 4096U;
    {
        ext::ext_arena arena{};
        ext::ext_volume vol(fdev, arena);
        ASSERT_EQ(vol.format_ext4(partition::destructive_authorization::authorize(), true),
                  core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);
        bsz = vol.get_superblock().block_size();
        j_uuid = vol.journal_status().uuid;
        j_seq = vol.journal_status().sequence;
        j_first = vol.journal_status().first;

        auto h = vol.open("/sentinel.bin", fs::open_flags::create | fs::open_flags::write);
        ASSERT_TRUE(h.has_value());
        std::vector<uint8_t> init_data(bsz, 0x11U);
        ASSERT_TRUE(vol.write(h.value(), init_data).has_value());
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }

    // Locate journal inode block 0 and sentinel file block 0 on raw image
    const uint32_t spb = bsz / 512U;
    auto read_raw_blk = [&](uint64_t blk, std::vector<uint8_t>& out)
    {
        out.assign(bsz, 0U);
        ASSERT_EQ(fdev.read_sectors(blk * spb, spb, std::span<uint8_t>(out.data(), out.size())),
                  core::error::ok);
    };
    auto write_raw_blk = [&](uint64_t blk, const std::vector<uint8_t>& in)
    {
        ASSERT_EQ(
            fdev.write_sectors(blk * spb, spb, std::span<const uint8_t>(in.data(), in.size())),
            core::error::ok);
    };

    // Read superblock + BGD 0 to find inode table
    std::vector<uint8_t> blk0;
    read_raw_blk(0U, blk0);
    ext::superblock sb{};
    ASSERT_TRUE(ext::parse_superblock(std::span<const uint8_t>(blk0.data() + 1024U, 1024U), sb));
    std::vector<uint8_t> gdt_blk;
    read_raw_blk(1U, gdt_blk);
    ext::block_group_desc bgd0{};
    ASSERT_TRUE(ext::parse_bgd(gdt_blk, true, bgd0));

    auto read_inode_first_extent = [&](uint32_t ino_num) -> uint32_t
    {
        const uint64_t idx = ino_num - 1U;
        const uint64_t iblk = bgd0.inode_table + (idx * sb.inode_size) / bsz;
        const std::size_t ioff = static_cast<std::size_t>((idx * sb.inode_size) % bsz);
        std::vector<uint8_t> buf;
        read_raw_blk(iblk, buf);
        ext::inode ino{};
        EXPECT_TRUE(
            ext::parse_inode(std::span<const uint8_t>(buf.data() + ioff, sb.inode_size), ino));
        ext::extent_leaf leaf{};
        EXPECT_TRUE(ext::parse_extent_leaf(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(ino.block.data()) + 12U, 12U),
            leaf));
        return static_cast<uint32_t>(leaf.start);
    };

    j_ino_phys0 = read_inode_first_extent(ext::k_journal_inode);
    target_blk = read_inode_first_extent(11U); // first created file inode
    ASSERT_GT(j_ino_phys0, 0U);
    ASSERT_GT(target_blk, 0U);

    // Synthesize a dirty CSUM_V3 + 64BIT + REVOKE transaction in the journal:
    //   j_first + 0: descriptor block tagging target_blk (payload = 0xEE)
    //   j_first + 1: data block (0xEE)
    //   j_first + 2: revoke block with 5 distinct revoked block numbers (exceeds MaxRevokes=4!)
    //   j_first + 3: commit block
    const uint32_t j_csum_seed =
        ext::crc32c_raw(~uint32_t{0U}, std::span<const uint8_t>(j_uuid.data(), 16U));
    std::vector<uint8_t> new_payload(bsz, 0xEEU);

    // Descriptor block
    std::vector<uint8_t> desc(bsz, 0U);
    (void)core::store_be32(desc, 0U, ext::k_jbd2_magic);
    (void)core::store_be32(desc, 4U, ext::jbd2::blocktype_descriptor);
    (void)core::store_be32(desc, 8U, j_seq);
    uint8_t be_seq[4]{};
    (void)core::store_be32(be_seq, 0U, j_seq);
    uint32_t tag_crc = ext::crc32c_raw(j_csum_seed, be_seq);
    tag_crc = ext::crc32c_raw(tag_crc, new_payload);
    (void)core::store_be32(desc, 12U, target_blk);
    (void)core::store_be32(desc, 16U, ext::jbd2::flag_same_uuid | ext::jbd2::flag_last_tag);
    (void)core::store_be32(desc, 20U, 0U);
    (void)core::store_be32(desc, 24U, tag_crc);
    const uint32_t desc_tail = ext::crc32c_raw(j_csum_seed, desc);
    (void)core::store_be32(desc, bsz - 4U, desc_tail);

    // Revoke block with 5 distinct unused block numbers
    std::vector<uint8_t> rev(bsz, 0U);
    (void)core::store_be32(rev, 0U, ext::k_jbd2_magic);
    (void)core::store_be32(rev, 4U, ext::jbd2::blocktype_revoke);
    (void)core::store_be32(rev, 8U, j_seq);
    (void)core::store_be32(rev, 12U, 16U + 5U * 8U);
    for (uint32_t i = 0U; i < 5U; ++i)
    {
        (void)core::store_be64(rev, 16U + i * 8U, 3000ULL + i);
    }
    const uint32_t rev_tail = ext::crc32c_raw(j_csum_seed, rev);
    (void)core::store_be32(rev, bsz - 4U, rev_tail);

    // Commit block
    std::vector<uint8_t> com(bsz, 0U);
    (void)core::store_be32(com, 0U, ext::k_jbd2_magic);
    (void)core::store_be32(com, 4U, ext::jbd2::blocktype_commit);
    (void)core::store_be32(com, 8U, j_seq);
    const uint32_t com_csum = ext::crc32c_raw(j_csum_seed, com);
    (void)core::store_be32(com, 0x10U, com_csum);

    write_raw_blk(j_ino_phys0 + j_first + 0U, desc);
    write_raw_blk(j_ino_phys0 + j_first + 1U, new_payload);
    write_raw_blk(j_ino_phys0 + j_first + 2U, rev);
    write_raw_blk(j_ino_phys0 + j_first + 3U, com);

    // Mark journal superblock dirty (s_start = j_first) and set INCOMPAT_RECOVER on ext4 sb
    std::vector<uint8_t> jsb;
    read_raw_blk(j_ino_phys0, jsb);
    (void)core::store_be32(jsb, 0x18U, j_seq);
    (void)core::store_be32(jsb, 0x1CU, j_first);
    const uint32_t jsb_csum = ext::compute_jbd2_superblock_checksum(jsb);
    (void)core::store_be32(jsb, 0xFCU, jsb_csum);
    write_raw_blk(j_ino_phys0, jsb);

    sb.feature_incompat |= ext::incompat_flags::recover;
    ext::serialize_superblock(sb, std::span<uint8_t>(blk0.data() + 1024U, 1024U));
    write_raw_blk(0U, blk0);

    // 1. Mount with MaxRevokes = 4 -> MUST fail in Pass 2 with no_space BEFORE Pass 3!
    {
        ext::ext_arena_storage<8U, 4U> tiny_revoke_arena{};
        ext::ext_volume vol(fdev, tiny_revoke_arena);
        EXPECT_EQ(vol.mount(false), core::error::no_space);
        EXPECT_FALSE(vol.is_mounted());
    }

    // Verify target_blk was NOT modified by Pass 3!
    std::vector<uint8_t> after_fail;
    read_raw_blk(target_blk, after_fail);
    EXPECT_EQ(after_fail[0], 0x11U);
    EXPECT_EQ(after_fail[bsz - 1U], 0x11U);

    // 2. Mount the SAME image with MaxRevokes = 16 -> succeeds cleanly and replays target_blk!
    {
        ext::ext_arena_storage<8U, 16U> ok_arena{};
        ext::ext_volume vol(fdev, ok_arena);
        ASSERT_EQ(vol.mount(false), core::error::ok);
        auto h = vol.open("/sentinel.bin", fs::open_flags::read);
        ASSERT_TRUE(h.has_value());
        std::vector<uint8_t> check(bsz, 0U);
        const auto r = vol.read(h.value(), check);
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(check[0], 0xEEU);
        EXPECT_EQ(check[bsz - 1U], 0xEEU);
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }
    fdev.close();

    const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
    EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed after revoke exhaustion recovery:\n"
                                 << fsck.output;
}

TEST(ExtJbd2ConfigTest, StagingOverflowAbortsCleanlyAndRestoresSuperblock)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    TempFile img("atlas_ext4_tx_overflow");
    ASSERT_FALSE(img.path.empty());

    sim::file_block_device fdev;
    ASSERT_EQ(fdev.open_or_create(img.path.c_str(), (16ULL * 1024ULL * 1024ULL) / 512U, 512U),
              core::error::ok);

    // Format and populate a directory with 180 files (HTree-indexed) using a large arena
    {
        ext::ext_arena_storage<24U, 64U> setup_arena{};
        ext::ext_volume vol(fdev, setup_arena);
        ASSERT_EQ(vol.format_ext4(partition::destructive_authorization::authorize(), true),
                  core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);
        ASSERT_EQ(vol.mkdir("/dirA"), core::error::ok);
        ASSERT_EQ(vol.mkdir("/dirB"), core::error::ok);
        ASSERT_EQ(vol.set_compound_batching(true), core::error::ok);
        for (int i = 0; i < 64; ++i)
        {
            char name[64]{};
            std::snprintf(name, sizeof(name), "/dirA/item_%03d.txt", i);
            auto h = vol.open(name, fs::open_flags::create | fs::open_flags::write);
            ASSERT_TRUE(h.has_value());
            ASSERT_EQ(vol.close(h.value()), core::error::ok);
        }
        ASSERT_EQ(vol.commit_compound_tx(), core::error::ok);
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }

    // Mount with an 8-block arena (threshold = 4) and deterministically trigger staging overflow
    // (>8 distinct metadata blocks in a single tx) to verify clean no_space + m_sb restore!
    {
        ext::ext_arena_storage<8U, 64U> tiny_arena{};
        ext::ext_volume vol(fdev, tiny_arena);
        ASSERT_EQ(vol.mount(false), core::error::ok);
        ASSERT_EQ(vol.tx_capacity(), 8U);
        ASSERT_EQ(vol.tx_flush_threshold(), 4U);

        // Create a multi-block file first so truncate(0) or a compound step can touch many blocks
        auto h = vol.open("/dirB/big.bin", fs::open_flags::create | fs::open_flags::write);
        ASSERT_TRUE(h.has_value());
        std::vector<uint8_t> data(64U * 1024U, 0x3CU);
        const auto w = vol.write(h.value(), data);
        ASSERT_TRUE(w.has_value());
        EXPECT_EQ(w.value(), data.size());
        ASSERT_EQ(vol.close(h.value()), core::error::ok);
        EXPECT_EQ(vol.tx_staged_count(), 0U);

        // Create 5 separate directories so each has its own dir block; then stage a compound tx
        // with 3 distinct blocks (< threshold 4) followed by a rename/mkdir across distinct blocks
        // that pushes past 8 blocks, OR directly verify overflow during a multi-block op.
        for (int i = 0; i < 6; ++i)
        {
            char dname[32]{};
            std::snprintf(dname, sizeof(dname), "/d_%d", i);
            ASSERT_EQ(vol.mkdir(dname), core::error::ok);
        }

        const uint64_t sb_free_blocks_before = vol.get_superblock().free_blocks_count;
        const uint32_t sb_free_inodes_before = vol.get_superblock().free_inodes_count;

        // Open a compound tx, stage a symlink in /d_0 (slow symlink -> allocates block + inode +
        // dir block + bitmap + bgd + sb), and verify that if staging overflows it aborts cleanly
        // and restores m_sb.
        // Force a guaranteed >8-block single transaction by creating a 9-block slow symlink? No,
        // create 3 separate files in /d_0../d_2, then try staging until no_space or auto-flush.
        // To guarantee exact >8 distinct blocks in ONE single op:
        // Use an 8-block arena where we first stage 3 blocks in compound mode (by updating
        // /d_0/f0 -> inode + dir + sb? Actually unlink in /d_0 touches 3 blocks: dir, inode,
        // inode_bm), then do a slow symlink in /d_1 (needs 6 MORE distinct blocks: d_1 dir,
        // sym block, block_bm, BGD, sb, sym inode -> total 9 > 8!).
        auto hf0 = vol.open("/d_0/seed.txt", fs::open_flags::create | fs::open_flags::write);
        ASSERT_TRUE(hf0.has_value());
        ASSERT_EQ(vol.close(hf0.value()), core::error::ok);
        const uint64_t free_blks_snap = vol.get_superblock().free_blocks_count;
        const uint32_t free_inos_snap = vol.get_superblock().free_inodes_count;
        (void)sb_free_blocks_before;
        (void)sb_free_inodes_before;

        // Rename /d_0/seed.txt -> /d_1/seed.txt in compound mode touches only 2 blocks (d_0 dir,
        // d_1 dir) -> stays below threshold 4!
        ASSERT_EQ(vol.begin_compound_tx(), core::error::ok);
        ASSERT_EQ(vol.rename("/d_0/seed.txt", "/d_1/seed.txt"), core::error::ok);
        EXPECT_GT(vol.tx_staged_count(), 0U);
        EXPECT_LT(vol.tx_staged_count(), vol.tx_flush_threshold());

        // Rename /d_1/seed.txt -> /d_2/seed.txt adds d_2 dir (total 3 blocks < threshold 4!)
        ASSERT_EQ(vol.rename("/d_1/seed.txt", "/d_2/seed.txt"), core::error::ok);
        EXPECT_EQ(vol.tx_staged_count(), 3U);

        // Now a slow symlink in /d_3 allocates a data block + inode + writes /d_3 dir + BGD + sb
        // + block_bm + inode_bm + inode_tbl -> >= 6 new distinct blocks -> 3 + 6 = 9 > 8 ->
        // MUST return core::error::no_space, abort cleanly, and restore m_sb!
        const std::string long_target(100U, 'Z');
        const core::error serr = vol.symlink(long_target, "/d_3/overflow_sym");
        EXPECT_EQ(serr, core::error::no_space);
        EXPECT_EQ(vol.tx_staged_count(), 0U);
        EXPECT_EQ(vol.get_superblock().free_blocks_count, free_blks_snap);
        EXPECT_EQ(vol.get_superblock().free_inodes_count, free_inos_snap);

        // Previous uncommitted renames were also cleanly rolled back!
        EXPECT_TRUE(vol.stat("/d_0/seed.txt").has_value());
        EXPECT_EQ(vol.stat("/d_3/overflow_sym").err(), core::error::not_found);

        ASSERT_EQ(vol.commit_compound_tx(), core::error::ok);
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }
    fdev.close();

    const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
    EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed on 8-block arena test:\n" << fsck.output;
}

// ── Compound JBD2 Transaction Batching & Circular Journal Ring ───────────────

TEST(ExtJbd2CompoundTest, CircularJournalRingAdvancesAndWrapsCleanly)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    TempFile img("atlas_ext4_jbd2_ring_wrap");
    ASSERT_FALSE(img.path.empty());

    sim::file_block_device fdev;
    // 2 MiB -> 1 KiB blocks, 1024-block JBD2 journal (first = 1, maxlen = 1024)
    ASSERT_EQ(fdev.open_or_create(img.path.c_str(), (2ULL * 1024ULL * 1024ULL) / 512U, 512U),
              core::error::ok);

    {
        ext::ext_arena arena{};
        ext::ext_volume vol(fdev, arena);
        ASSERT_EQ(vol.format_ext4(partition::destructive_authorization::authorize(), true),
                  core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);

        const uint32_t j_first = vol.journal_status().first;
        const uint32_t j_maxlen = vol.journal_status().maxlen;
        ASSERT_EQ(vol.journal_head(), j_first);
        ASSERT_EQ(vol.journal_tail(), j_first);

        uint32_t prev_head = vol.journal_head();
        bool saw_advance = false;
        bool saw_wrap = false;

        // Perform enough single-op transactions (~180 * ~6-7 jblks > 1024) to wrap the ring!
        for (int i = 0; i < 200; ++i)
        {
            char name[64]{};
            std::snprintf(name, sizeof(name), "/ring_%03d.txt", i);
            auto h = vol.open(name, fs::open_flags::create | fs::open_flags::write);
            ASSERT_TRUE(h.has_value());
            ASSERT_EQ(vol.close(h.value()), core::error::ok);

            const uint32_t cur_head = vol.journal_head();
            EXPECT_GE(cur_head, j_first);
            EXPECT_LT(cur_head, j_maxlen);
            EXPECT_EQ(vol.journal_tail(), cur_head);

            if (cur_head > prev_head)
            {
                saw_advance = true;
            }
            if (cur_head < prev_head)
            {
                saw_wrap = true;
            }
            prev_head = cur_head;

            // Remove every second file to keep inode count comfortably within 2 MiB image
            if ((i & 1) == 1)
            {
                ASSERT_EQ(vol.unlink(name), core::error::ok);
                const uint32_t after_unlink_head = vol.journal_head();
                if (after_unlink_head < prev_head)
                {
                    saw_wrap = true;
                }
                prev_head = after_unlink_head;
            }
        }

        EXPECT_TRUE(saw_advance) << "JBD2 journal head never advanced past first block";
        EXPECT_TRUE(saw_wrap) << "JBD2 journal head never wrapped around circular ring";
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }
    fdev.close();

    const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
    EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed after circular journal ring wrap:\n"
                                 << fsck.output;
}

TEST(ExtJbd2CompoundTest, CompoundBatchingAccumulatesAutoFlushesAndPassesE2fsck)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    TempFile img("atlas_ext4_compound_batch");
    ASSERT_FALSE(img.path.empty());

    sim::file_block_device fdev;
    ASSERT_EQ(fdev.open_or_create(img.path.c_str(), (16ULL * 1024ULL * 1024ULL) / 512U, 512U),
              core::error::ok);

    {
        ext::ext_arena_storage<32U, 256U> arena{};
        ext::ext_volume vol(fdev, arena);
        ASSERT_EQ(vol.format_ext4(partition::destructive_authorization::authorize(), true),
                  core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);

        const uint32_t seq_before = vol.journal_status().sequence;
        ASSERT_EQ(vol.begin_compound_tx(), core::error::ok);
        EXPECT_TRUE(vol.is_compound_batching());

        // Accumulate mkdir + create + write + rename + create into ONE compound transaction
        ASSERT_EQ(vol.mkdir("/batched"), core::error::ok);
        auto h1 = vol.open("/batched/a.txt", fs::open_flags::create | fs::open_flags::write);
        ASSERT_TRUE(h1.has_value());
        const std::string msg1 = "compound_tx_payload_alpha";
        ASSERT_TRUE(
            vol.write(h1.value(), std::span<const uint8_t>(
                                      reinterpret_cast<const uint8_t*>(msg1.data()), msg1.size()))
                .has_value());
        ASSERT_EQ(vol.close(h1.value()), core::error::ok);
        ASSERT_EQ(vol.rename("/batched/a.txt", "/batched/a_renamed.txt"), core::error::ok);

        // Must still be staged in the single open compound tx (sequence did NOT advance!)
        EXPECT_GT(vol.tx_staged_count(), 0U);
        EXPECT_EQ(vol.journal_status().sequence, seq_before);

        // Explicit commit_compound_tx() commits all accumulated ops as a SINGLE JBD2 transaction
        ASSERT_EQ(vol.commit_compound_tx(), core::error::ok);
        EXPECT_FALSE(vol.is_compound_batching());
        EXPECT_EQ(vol.tx_staged_count(), 0U);
        EXPECT_EQ(vol.journal_status().sequence, seq_before + 1U);

        // Test force-commit on truncate() while compound batching is enabled
        ASSERT_EQ(vol.set_compound_batching(true), core::error::ok);
        auto h2 = vol.open("/batched/a_renamed.txt", fs::open_flags::write);
        ASSERT_TRUE(h2.has_value());
        const uint32_t seq_pre_trunc = vol.journal_status().sequence;
        ASSERT_EQ(vol.truncate(h2.value(), 8U), core::error::ok);
        EXPECT_EQ(vol.tx_staged_count(), 0U);
        EXPECT_EQ(vol.journal_status().sequence, seq_pre_trunc + 1U);
        ASSERT_EQ(vol.close(h2.value()), core::error::ok);

        // Verify auto-flush on sync_volume() and unmount()
        auto h3 = vol.open("/batched/b.txt", fs::open_flags::create | fs::open_flags::write);
        ASSERT_TRUE(h3.has_value());
        ASSERT_EQ(vol.close(h3.value()), core::error::ok);
        EXPECT_GT(vol.tx_staged_count(), 0U);
        ASSERT_EQ(vol.sync_volume(), core::error::ok);
        EXPECT_EQ(vol.tx_staged_count(), 0U);

        ASSERT_EQ(vol.unmount(), core::error::ok);
    }
    fdev.close();

    const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
    EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed after compound transaction batching:\n"
                                 << fsck.output;
}

TEST(ExtJbd2CompoundTest, CompoundTxPowerCutPostCommitAndMidBatchRecoverCleanly)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    TempFile img("atlas_ext4_compound_powercut");
    ASSERT_FALSE(img.path.empty());

    sim::file_block_device fdev;
    ASSERT_EQ(fdev.open_or_create(img.path.c_str(), (16ULL * 1024ULL * 1024ULL) / 512U, 512U),
              core::error::ok);
    PowerCutBlockDevice pcdev(fdev);

    // 1. Format and commit a baseline file, then batch multiple ops and cut power POST-COMMIT
    {
        ext::ext_arena_storage<32U, 256U> arena{};
        ext::ext_volume vol(pcdev, arena);
        ASSERT_EQ(vol.format_ext4(partition::destructive_authorization::authorize(), true),
                  core::error::ok);
        ASSERT_EQ(vol.mount(false), core::error::ok);

        ASSERT_EQ(vol.begin_compound_tx(), core::error::ok);
        ASSERT_EQ(vol.mkdir("/cdir"), core::error::ok);

        auto h1 = vol.open("/cdir/f1.txt", fs::open_flags::create | fs::open_flags::write);
        ASSERT_TRUE(h1.has_value());
        const std::string p1 = "COMPOUND_POST_COMMIT_FILE_1";
        ASSERT_TRUE(vol.write(h1.value(),
                              std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(p1.data()),
                                                       p1.size()))
                        .has_value());
        ASSERT_EQ(vol.close(h1.value()), core::error::ok);

        auto h2 = vol.open("/cdir/f2.txt", fs::open_flags::create | fs::open_flags::write);
        ASSERT_TRUE(h2.has_value());
        const std::string p2 = "COMPOUND_POST_COMMIT_FILE_2";
        ASSERT_TRUE(vol.write(h2.value(),
                              std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(p2.data()),
                                                       p2.size()))
                        .has_value());
        ASSERT_EQ(vol.close(h2.value()), core::error::ok);

        // Cut power right after JBD2_COMMIT_BLOCK syncs (zero home-block checkpoint writes!)
        pcdev.arm(PowerCutBlockDevice::cut_mode::after_jbd2_commit);
        EXPECT_EQ(vol.commit_compound_tx(), core::error::io_error);
        EXPECT_TRUE(pcdev.power_was_cut());
        EXPECT_EQ(pcdev.commit_blocks_written(), 1U);
        (void)vol.unmount();
    }

    // 2. Restore power, remount RW -> BOTH batched files must recover atomically!
    pcdev.restore_power();
    {
        ext::ext_arena_storage<32U, 256U> arena{};
        ext::ext_volume vol(pcdev, arena);
        ASSERT_EQ(vol.mount(false), core::error::ok);

        auto verify_file = [&](const char* path, const std::string& expected)
        {
            auto h = vol.open(path, fs::open_flags::read);
            ASSERT_TRUE(h.has_value()) << "Missing recovered file: " << path;
            std::array<uint8_t, 64U> buf{};
            const auto r = vol.read(h.value(), buf);
            ASSERT_TRUE(r.has_value());
            EXPECT_EQ(std::string(reinterpret_cast<const char*>(buf.data()), r.value()), expected);
            ASSERT_EQ(vol.close(h.value()), core::error::ok);
        };

        verify_file("/cdir/f1.txt", "COMPOUND_POST_COMMIT_FILE_1");
        verify_file("/cdir/f2.txt", "COMPOUND_POST_COMMIT_FILE_2");

        // 3. Now simulate MID-BATCH power cut (operations staged in RAM, never committed)
        ASSERT_EQ(vol.begin_compound_tx(), core::error::ok);
        auto h3 = vol.open("/cdir/uncommitted.txt", fs::open_flags::create | fs::open_flags::write);
        ASSERT_TRUE(h3.has_value());
        const std::string p3 = "NEVER_COMMITTED";
        ASSERT_TRUE(vol.write(h3.value(),
                              std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(p3.data()),
                                                       p3.size()))
                        .has_value());
        ASSERT_EQ(vol.close(h3.value()), core::error::ok);
        EXPECT_GT(vol.tx_staged_count(), 0U);

        // Sudden power loss before commit! (arm to cut before JBD2 commit hits disk)
        pcdev.arm(PowerCutBlockDevice::cut_mode::after_jbd2_descriptor_and_one_block);
        (void)vol.unmount();
    }

    // 4. Restore power, remount RW -> uncommitted file must NOT exist; committed files intact!
    pcdev.restore_power();
    {
        ext::ext_arena_storage<32U, 256U> arena{};
        ext::ext_volume vol(pcdev, arena);
        ASSERT_EQ(vol.mount(false), core::error::ok);
        EXPECT_EQ(vol.stat("/cdir/uncommitted.txt").err(), core::error::not_found);
        EXPECT_TRUE(vol.stat("/cdir/f1.txt").has_value());
        EXPECT_TRUE(vol.stat("/cdir/f2.txt").has_value());
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }
    fdev.close();

    const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
    EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed after compound power-cut recovery:\n"
                                 << fsck.output;
}

// ── HTree Indexed Directories ────────────────────────────────────────────────

TEST(Ext4HtreeTest, HalfMd4AndDxTailChecksumUnit)
{
    const std::array<uint32_t, 4U> seed = {0x41544C41U, 0x53455854U, 0x34485452U, 0x45455344U};
    const auto h1 = ext::dx_hash_half_md4("file_001.dat", seed, false);
    const auto h2 = ext::dx_hash_half_md4("file_001.dat", seed, false);
    const auto h3 = ext::dx_hash_half_md4("file_002.dat", seed, false);
    EXPECT_EQ(h1.major, h2.major);
    EXPECT_EQ(h1.minor, h2.minor);
    EXPECT_EQ(h1.major & 1U, 0U);
    EXPECT_NE(h1.major, h3.major);

    std::array<uint8_t, 1024U> dx_blk{};
    const uint16_t limit = static_cast<uint16_t>(
        (1024U - ext::k_dx_root_entries_offset - ext::k_dx_tail_size) / ext::k_dx_entry_size);
    (void)core::store_le16(dx_blk, ext::k_dx_root_entries_offset, limit);
    (void)core::store_le16(dx_blk, ext::k_dx_root_entries_offset + 2U, 2U);
    (void)core::store_le32(dx_blk, ext::k_dx_root_entries_offset + 4U, 1U);
    (void)core::store_le32(dx_blk, ext::k_dx_root_entries_offset + 8U, 0x40000000U);
    (void)core::store_le32(dx_blk, ext::k_dx_root_entries_offset + 12U, 2U);

    ext::update_dx_block_checksum(0x12345678U, 12U, 7U, dx_blk, ext::k_dx_root_entries_offset, 2U,
                                  limit);
    EXPECT_TRUE(ext::verify_dx_block_checksum(0x12345678U, 12U, 7U, dx_blk,
                                              ext::k_dx_root_entries_offset, 2U, limit));
    dx_blk[ext::k_dx_root_entries_offset + 8U] ^= 0xFFU;
    EXPECT_FALSE(ext::verify_dx_block_checksum(0x12345678U, 12U, 7U, dx_blk,
                                               ext::k_dx_root_entries_offset, 2U, limit));
}

TEST(Ext4HtreeTest, TwoHundredPlusFilesPromotionLeafSplitsLookupReaddirUnlinkRenameAndE2fsck)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    // Test BOTH 1 KiB-block journaled ext4 (~6+ leaf splits) and 4 KiB-block ext4 (~2+ leaf splits)
    const std::array<uint64_t, 2U> image_sizes = {4ULL * 1024ULL * 1024ULL,
                                                  16ULL * 1024ULL * 1024ULL};
    for (const uint64_t img_bytes : image_sizes)
    {
        TempFile img("atlas_ext4_htree_250");
        ASSERT_FALSE(img.path.empty());

        sim::file_block_device fdev;
        ASSERT_EQ(fdev.open_or_create(img.path.c_str(), img_bytes / 512U, 512U), core::error::ok);

        ext::ext_arena_storage<32U, 256U> arena{};
        {
            ext::ext_volume vol(fdev, arena);
            ASSERT_EQ(vol.format_ext4(partition::destructive_authorization::authorize(), true),
                      core::error::ok);
            ASSERT_EQ(vol.mount(false), core::error::ok);

            // Verify superblock HTree fields
            const auto& sb = vol.get_superblock();
            EXPECT_TRUE(sb.has_dir_index());
            EXPECT_EQ(sb.def_hash_version, ext::dx_hash_version::half_md4);
            EXPECT_NE(sb.hash_seed[0] | sb.hash_seed[1] | sb.hash_seed[2] | sb.hash_seed[3], 0U);

            ASSERT_EQ(vol.mkdir("/htree"), core::error::ok);
            ASSERT_EQ(vol.mkdir("/dest"), core::error::ok);

            // Batch creation of 240 files to trigger dx_root promotion + multiple leaf splits
            constexpr int k_num_files = 240;
            ASSERT_EQ(vol.set_compound_batching(true), core::error::ok);
            for (int i = 0; i < k_num_files; ++i)
            {
                char path[64]{};
                std::snprintf(path, sizeof(path), "/htree/entry_%03d_payload.dat", i);
                auto h = vol.open(path, fs::open_flags::create | fs::open_flags::write);
                ASSERT_TRUE(h.has_value()) << "Failed to create " << path;
                char content[32]{};
                const int clen = std::snprintf(content, sizeof(content), "val_%03d", i);
                const auto w = vol.write(
                    h.value(), std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(content),
                                                        static_cast<std::size_t>(clen)));
                ASSERT_TRUE(w.has_value());
                ASSERT_EQ(vol.close(h.value()), core::error::ok);
            }
            ASSERT_EQ(vol.commit_compound_tx(), core::error::ok);

            // Verify HTree lookup & content for all 240 files
            for (int i = 0; i < k_num_files; ++i)
            {
                char path[64]{};
                std::snprintf(path, sizeof(path), "/htree/entry_%03d_payload.dat", i);
                auto h = vol.open(path, fs::open_flags::read);
                ASSERT_TRUE(h.has_value()) << "HTree lookup failed for " << path;
                std::array<uint8_t, 32U> rbuf{};
                const auto r = vol.read(h.value(), rbuf);
                ASSERT_TRUE(r.has_value());
                char expected[32]{};
                std::snprintf(expected, sizeof(expected), "val_%03d", i);
                EXPECT_EQ(std::string(reinterpret_cast<const char*>(rbuf.data()), r.value()),
                          expected);
                ASSERT_EQ(vol.close(h.value()), core::error::ok);
            }
            EXPECT_EQ(vol.stat("/htree/does_not_exist.dat").err(), core::error::not_found);

            // Verify readdir() enumerates all 240 files with zero duplicates
            auto dh = vol.opendir("/htree");
            ASSERT_TRUE(dh.has_value());
            std::vector<std::string> seen;
            fs::dir_entry de{};
            for (;;)
            {
                const auto next = vol.readdir(dh.value(), de);
                ASSERT_TRUE(next.has_value());
                if (!next.value())
                {
                    break;
                }
                seen.emplace_back(de.name.view());
            }
            ASSERT_EQ(vol.closedir(dh.value()), core::error::ok);
            std::sort(seen.begin(), seen.end());
            seen.erase(std::unique(seen.begin(), seen.end()), seen.end());
            EXPECT_EQ(seen.size(), static_cast<std::size_t>(k_num_files));

            // Unlink 50 files and verify remaining 190 files are intact
            ASSERT_EQ(vol.set_compound_batching(true), core::error::ok);
            for (int i = 0; i < 50; ++i)
            {
                char path[64]{};
                std::snprintf(path, sizeof(path), "/htree/entry_%03d_payload.dat", i);
                ASSERT_EQ(vol.unlink(path), core::error::ok);
            }
            // Rename within HTree directory & across directories
            ASSERT_EQ(vol.rename("/htree/entry_050_payload.dat", "/htree/renamed_050.dat"),
                      core::error::ok);
            ASSERT_EQ(vol.rename("/htree/entry_051_payload.dat", "/dest/moved_051.dat"),
                      core::error::ok);
            // Rename the HTree directory itself (updates ".." inside dx_root with dx_tail CRC32c!)
            ASSERT_EQ(vol.rename("/htree", "/dest/htree_moved"), core::error::ok);
            ASSERT_EQ(vol.commit_compound_tx(), core::error::ok);

            EXPECT_EQ(vol.stat("/dest/htree_moved/entry_000_payload.dat").err(),
                      core::error::not_found);
            EXPECT_TRUE(vol.stat("/dest/htree_moved/renamed_050.dat").has_value());
            EXPECT_TRUE(vol.stat("/dest/moved_051.dat").has_value());
            EXPECT_TRUE(vol.stat("/dest/htree_moved/entry_239_payload.dat").has_value());

            ASSERT_EQ(vol.unmount(), core::error::ok);
        }
        fdev.close();

        // Verify with Linux e2fsck -f -n (validates EVERY half_md4 hash, dx_root, dx_tail CRC32c,
        // and leaf block dir_entry_tail CRC32c!)
        const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
        EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed on HTree (" << img_bytes << " B) image:\n"
                                     << fsck.output;

        // Also verify inode_flags::dir_index was preserved (not cleared by unlink/rename!)
        const auto dbg = run_cmd("/usr/sbin/debugfs -R \"stat /dest/htree_moved\" " + img.path);
        EXPECT_EQ(dbg.exit_code, 0);
        EXPECT_NE(dbg.output.find("0x81000"), std::string::npos)
            << "Expected EXT4_EXTENTS_FL | EXT2_INDEX_FL (0x81000) to remain set on HTree dir:\n"
            << dbg.output;
    }
}

TEST(Ext4HtreeTest, LinuxMke2fsHtreeDirectoryReadModifyAndE2fsck)
{
    if (!has_e2fsprogs())
    {
        GTEST_SKIP() << "e2fsprogs not available";
    }

    TempFile img("atlas_mke2fs_htree");
    ASSERT_FALSE(img.path.empty());

    // Create a 4 MiB 1 KiB-block ext4 image with Linux mke2fs and populate 120 files via debugfs
    // so Linux itself creates an HTree directory!
    {
        std::ofstream ofs(img.path, std::ios::binary | std::ios::trunc);
        std::vector<char> zeros(4096U, 0);
        for (int i = 0; i < 1024; ++i)
        {
            ofs.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
        }
    }
    const auto mk = run_cmd("/usr/sbin/mke2fs -q -t ext4 -b 1024 -F " + img.path);
    ASSERT_EQ(mk.exit_code, 0) << mk.output;

    TempFile script("atlas_debugfs_htree_cmds");
    TempFile sample("atlas_debugfs_sample");
    {
        std::ofstream sf(sample.path, std::ios::binary | std::ios::trunc);
        sf << "linux_htree_data";
    }
    {
        std::ofstream cf(script.path, std::ios::trunc);
        cf << "mkdir /lxdir\n";
        for (int i = 0; i < 120; ++i)
        {
            char line[256]{};
            std::snprintf(line, sizeof(line), "write %s /lxdir/lx_file_%03d.txt\n",
                          sample.path.c_str(), i);
            cf << line;
        }
    }
    const auto pop = run_cmd("/usr/sbin/debugfs -w -f " + script.path + " " + img.path);
    ASSERT_EQ(pop.exit_code, 0) << pop.output;

    // Mount RW in Atlas, verify lookups, add 60 more files, unlink 20 files, and unmount
    sim::file_block_device fdev;
    ASSERT_EQ(fdev.open_or_create(img.path.c_str(), (4ULL * 1024ULL * 1024ULL) / 512U, 512U),
              core::error::ok);
    {
        ext::ext_arena_storage<32U, 256U> arena{};
        ext::ext_volume vol(fdev, arena);
        ASSERT_EQ(vol.mount(false), core::error::ok);
        EXPECT_TRUE(vol.get_superblock().has_dir_index());

        for (int i = 0; i < 120; ++i)
        {
            char path[64]{};
            std::snprintf(path, sizeof(path), "/lxdir/lx_file_%03d.txt", i);
            EXPECT_TRUE(vol.stat(path).has_value()) << "Missing Linux file: " << path;
        }

        ASSERT_EQ(vol.set_compound_batching(true), core::error::ok);
        for (int i = 0; i < 60; ++i)
        {
            char path[64]{};
            std::snprintf(path, sizeof(path), "/lxdir/atlas_added_%03d.txt", i);
            auto h = vol.open(path, fs::open_flags::create | fs::open_flags::write);
            ASSERT_TRUE(h.has_value());
            ASSERT_EQ(vol.close(h.value()), core::error::ok);
        }
        for (int i = 0; i < 20; ++i)
        {
            char path[64]{};
            std::snprintf(path, sizeof(path), "/lxdir/lx_file_%03d.txt", i);
            ASSERT_EQ(vol.unlink(path), core::error::ok);
        }
        ASSERT_EQ(vol.commit_compound_tx(), core::error::ok);
        ASSERT_EQ(vol.unmount(), core::error::ok);
    }
    fdev.close();

    const auto fsck = run_cmd("/usr/sbin/e2fsck -f -n " + img.path);
    EXPECT_EQ(fsck.exit_code, 0) << "e2fsck failed on Linux->Atlas HTree interop image:\n"
                                 << fsck.output;
}

} // namespace
