// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/api/profile.hpp"
#include "atlas/compat/bounded_heap.hpp"
#include "atlas/filesystem.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/posix/fd_table.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string_view>

namespace atlas::api_test
{

namespace
{

// Source-compatibility test: the EXACT SAME template logic compiles and passes
// against BOTH `std::filesystem` AND `atlas::filesystem::context`!
template <typename FsOps, typename PathT, typename EcT>
void run_portable_directory_workflow(FsOps& ops, const PathT& root)
{
    EcT ec{};
    const PathT sub = root / "config";
    EXPECT_TRUE(ops.create_directory(sub, ec));
    EXPECT_FALSE(ec);
    EXPECT_TRUE(ops.exists(sub, ec));
    EXPECT_TRUE(ops.is_directory(sub, ec));

    const PathT renamed = root / "config_v2";
    ops.rename(sub, renamed, ec);
    EXPECT_FALSE(ec);
    EXPECT_FALSE(ops.exists(sub, ec));
    EXPECT_TRUE(ops.exists(renamed, ec));

    EXPECT_TRUE(ops.remove(renamed, ec));
    EXPECT_FALSE(ops.exists(renamed, ec));
}

struct std_fs_ops
{
    bool create_directory(const std::filesystem::path& p, std::error_code& ec)
    {
        return std::filesystem::create_directory(p, ec);
    }
    bool exists(const std::filesystem::path& p, std::error_code& ec)
    {
        return std::filesystem::exists(p, ec);
    }
    bool is_directory(const std::filesystem::path& p, std::error_code& ec)
    {
        return std::filesystem::is_directory(p, ec);
    }
    void rename(const std::filesystem::path& a, const std::filesystem::path& b, std::error_code& ec)
    {
        std::filesystem::rename(a, b, ec);
    }
    bool remove(const std::filesystem::path& p, std::error_code& ec)
    {
        return std::filesystem::remove(p, ec);
    }
};

TEST(ApiSourceCompatibility, SameWorkflowCompilesAndPassesOnStdAndAtlasFilesystem)
{
    // 1. Run against real std::filesystem on /tmp
    const std::filesystem::path tmp_root = "/tmp/atlas_stdfs_compat_test";
    std::error_code ec{};
    std::filesystem::remove_all(tmp_root, ec);
    ASSERT_TRUE(std::filesystem::create_directory(tmp_root, ec));
    std_fs_ops std_ops;
    run_portable_directory_workflow<std_fs_ops, std::filesystem::path, std::error_code>(std_ops,
                                                                                        tmp_root);
    std::filesystem::remove_all(tmp_root, ec);

    // 2. Run identical workflow against zero-alloc atlas::filesystem!
    sim::static_ram_block_device<64U> disk;
    littlefs::littlefs_volume lfs(disk);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);
    vfs::vfs_instance<2U, 8U, 4U> vfs;
    ASSERT_EQ(vfs.mount("/", lfs), core::error::ok);

    atlas::filesystem::context<decltype(vfs)> atlas_ops(vfs);
    run_portable_directory_workflow<decltype(atlas_ops), atlas::filesystem::path,
                                    atlas::filesystem::error_code>(atlas_ops,
                                                                   atlas::filesystem::path("/"));
}

TEST(ApiHybridCoexistence, StrictFileAndPosixFdShareSameVfsVolume)
{
    sim::static_ram_block_device<64U> disk;
    littlefs::littlefs_volume lfs(disk);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);
    vfs::vfs_instance<2U, 8U, 4U> vfs;
    ASSERT_EQ(vfs.mount("/data", lfs), core::error::ok);

    // Write via Strict zero-alloc RAII atlas::filesystem::file
    {
        auto f = atlas::filesystem::file<decltype(vfs)>::open(
            vfs, atlas::filesystem::path("/data") / "shared.txt",
            fs::open_flags::write | fs::open_flags::create, vfs::share_mode::read_write);
        ASSERT_TRUE(f.has_value());
        const std::string_view msg = "hybrid-strict-and-posix";
        ASSERT_TRUE(f.value()
                        .write(std::span<const uint8_t>(
                            reinterpret_cast<const uint8_t*>(msg.data()), msg.size()))
                        .has_value());
        ASSERT_EQ(f.value().sync(), core::error::ok);
    }

    // Read & append via POSIX bounded FD table on the exact same VFS!
    posix::fd_table<decltype(vfs), 8U> fds(vfs);
    int err = 0;
    const int fd = fds.open("/data/shared.txt", posix::k_o_rdwr, err);
    ASSERT_GE(fd, 3);
    EXPECT_EQ(err, 0);

    std::array<char, 64> buf{};
    const int64_t n = fds.read(fd, buf.data(), buf.size(), err);
    ASSERT_EQ(n, 23);
    EXPECT_EQ(std::string_view(buf.data(), static_cast<std::size_t>(n)), "hybrid-strict-and-posix");
    EXPECT_EQ(fds.close(fd, err), 0);
}

TEST(CompatBoundedHeap, AllocationCoalescingAndExplicitExhaustion)
{
    alignas(std::max_align_t) std::array<uint8_t, 512U> arena{};
    compat::bounded_heap heap(arena);

    void* p1 = heap.allocate(128U);
    void* p2 = heap.allocate(128U);
    ASSERT_NE(p1, nullptr);
    ASSERT_NE(p2, nullptr);

    // Exhaust arena cleanly -> returns nullptr, increments failed_allocations
    EXPECT_EQ(heap.allocate(400U), nullptr);
    EXPECT_EQ(heap.stats().failed_allocations, 1U);

    // Free both -> coalescing allows a single 256-byte allocation
    heap.deallocate(p1);
    heap.deallocate(p2);
    EXPECT_EQ(heap.stats().active_allocations, 0U);
    void* p3 = heap.allocate(256U);
    ASSERT_NE(p3, nullptr);
    heap.deallocate(p3);
    EXPECT_EQ(heap.stats().used_bytes, 0U);
}

TEST(ApiProfilePolicy, CompileTimeProfileMatchesBuildConfiguration)
{
#if defined(ATLAS_PROFILE_HYBRID)
    EXPECT_EQ(atlas::k_active_profile, atlas::profile_kind::hybrid);
    EXPECT_TRUE(atlas::k_profile_has_native_api);
    EXPECT_TRUE(atlas::k_profile_has_standard_bridge);
    EXPECT_TRUE(atlas::k_profile_allows_heap);
    EXPECT_EQ(ATLAS_ALLOW_HEAP, 1);
    EXPECT_STREQ(atlas::active_profile_name(), "HYBRID");
#elif defined(ATLAS_PROFILE_STANDARD)
    EXPECT_EQ(atlas::k_active_profile, atlas::profile_kind::standard);
    EXPECT_TRUE(atlas::k_profile_has_native_api);
    EXPECT_TRUE(atlas::k_profile_has_standard_bridge);
    EXPECT_TRUE(atlas::k_profile_allows_heap);
    EXPECT_EQ(ATLAS_ALLOW_HEAP, 1);
    EXPECT_STREQ(atlas::active_profile_name(), "STANDARD");
#else
    EXPECT_EQ(atlas::k_active_profile, atlas::profile_kind::strict);
    EXPECT_TRUE(atlas::k_profile_has_native_api);
    EXPECT_FALSE(atlas::k_profile_has_standard_bridge);
    EXPECT_FALSE(atlas::k_profile_allows_heap);
    EXPECT_EQ(ATLAS_ALLOW_HEAP, 0);
    EXPECT_STREQ(atlas::active_profile_name(), "STRICT");
#endif
}

} // namespace

} // namespace atlas::api_test
