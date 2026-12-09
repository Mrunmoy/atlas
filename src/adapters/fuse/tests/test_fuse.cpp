// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/adapters/fuse_mount.hpp"
#include "atlas/adapters/posix_linux.hpp"
#include "atlas/api/profile.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/filesystem.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace atlas::adapters
{

namespace
{

TEST(FuseStandardHybrid, RealStdFilesystemFstreamLibcAndNativeAtlasOnSameVolume)
{
    // Create a real Atlas-managed LittleFS volume + VFAT LFN volume inside one VFS
    sim::static_ram_block_device<128U> lfs_disk;
    littlefs::littlefs_volume lfs_vol(lfs_disk);
    ASSERT_EQ(lfs_vol.format(partition::destructive_authorization::authorize()), core::error::ok);

    std::vector<uint8_t> fat_mem(16384U * 512U, 0U);
    sim::span_ram_block_device fat_disk(fat_mem);
    fat::fat_volume fat_vol(fat_disk);
    ASSERT_EQ(fat_vol.format(partition::destructive_authorization::authorize()), core::error::ok);

    posix_mutex tbl_mtx;
    posix_mutex lfs_mtx;
    posix_mutex fat_mtx;
    vfs::vfs_instance<4U, 16U, 8U> vfs(&tbl_mtx);
    ASSERT_EQ(vfs.mount("/", lfs_vol, vfs::mount_options{.volume_mutex = &lfs_mtx}),
              core::error::ok);
    ASSERT_EQ(vfs.mount("/sd", fat_vol, vfs::mount_options{.volume_mutex = &fat_mtx}),
              core::error::ok);

    // Prepare mountpoint
    const std::filesystem::path mnt =
        std::filesystem::temp_directory_path() / "atlas_fuse3_hybrid_mnt";
    std::error_code ec;
    std::filesystem::create_directories(mnt, ec);
    ASSERT_FALSE(ec);

    const compat::vfs_bridge bridge = compat::make_vfs_bridge(vfs);
    fuse_mount_session session;
    const core::error start_err = session.start(bridge, mnt.string());
    if (start_err != core::error::ok)
    {
        std::filesystem::remove(mnt, ec);
        GTEST_SKIP() << "Live FUSE3 mount unavailable in this environment (fusermount3/privilege "
                        "restriction); FUSE3 adapter compiled and linked cleanly.";
    }

    // Give the kernel mount a brief moment to become ready
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // 1. Native Atlas API creates a file on the Atlas-managed LittleFS volume
    filesystem::context native(vfs);
    filesystem::error_code aec{};
    ASSERT_TRUE(native.create_directory(filesystem::path("/hybrid"), aec));
    ASSERT_FALSE(aec);
    {
        auto fh =
            vfs.open("/hybrid/from_native.txt", fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(fh.has_value());
        const std::string_view msg = "Written via native Atlas API!";
        ASSERT_TRUE(vfs.write(fh.value(),
                              std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(msg.data()),
                                                       msg.size()))
                        .has_value());
        ASSERT_EQ(vfs.close(fh.value()), core::error::ok);
    }

    // 2. Real std::filesystem & std::ifstream read the EXACT same Atlas-managed file via FUSE3!
    const std::filesystem::path native_file_via_fuse = mnt / "hybrid" / "from_native.txt";
    ASSERT_TRUE(std::filesystem::exists(native_file_via_fuse, ec)) << ec.message();
    {
        std::ifstream ifs(native_file_via_fuse);
        ASSERT_TRUE(ifs.is_open());
        std::string line;
        std::getline(ifs, line);
        EXPECT_EQ(line, "Written via native Atlas API!");
    }

    // 3. Real std::filesystem + std::ofstream write a new file on the Atlas-managed volume
    const std::filesystem::path std_dir = mnt / "from_std";
    ASSERT_TRUE(std::filesystem::create_directory(std_dir, ec)) << ec.message();
    const std::filesystem::path std_file = std_dir / "fstream_data.txt";
    {
        std::ofstream ofs(std_file);
        ASSERT_TRUE(ofs.is_open());
        ofs << "Written via std::ofstream onto Atlas LittleFS!";
        ofs.flush();
    }

    // 4. Native Atlas API reads back what std::ofstream wrote!
    {
        auto fh = vfs.open("/from_std/fstream_data.txt", fs::open_flags::read,
                           vfs::share_mode::read_write);
        ASSERT_TRUE(fh.has_value());
        std::array<uint8_t, 128> buf{};
        auto n = vfs.read(fh.value(), buf);
        ASSERT_TRUE(n.has_value());
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(buf.data()), n.value()),
                  "Written via std::ofstream onto Atlas LittleFS!");
        ASSERT_EQ(vfs.close(fh.value()), core::error::ok);
    }

    // 5. Real libc FILE* (fopen/fwrite/fread) writes a VFAT LFN file on /sd mount via FUSE3!
    const std::filesystem::path vfat_file = mnt / "sd" / "libc_long_filename_report.txt";
    {
        FILE* fp = std::fopen(vfat_file.c_str(), "wb");
        ASSERT_NE(fp, nullptr);
        const char* payload = "Hello VFAT LFN from libc FILE*!";
        EXPECT_EQ(std::fwrite(payload, 1U, std::strlen(payload), fp), std::strlen(payload));
        ASSERT_EQ(std::fclose(fp), 0);
    }
    // Verify via native Atlas API on /sd!
    auto st = native.status(filesystem::path("/sd/libc_long_filename_report.txt"), aec);
    ASSERT_FALSE(aec);
    EXPECT_EQ(st.size, std::strlen("Hello VFAT LFN from libc FILE*!"));

    // 6. Real std::filesystem::directory_iterator enumerates the Atlas-managed directory
    std::vector<std::string> listed;
    for (const auto& entry : std::filesystem::directory_iterator(mnt / "sd", ec))
    {
        listed.push_back(entry.path().filename().string());
    }
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_EQ(listed.size(), 1U);
    EXPECT_EQ(listed[0], "libc_long_filename_report.txt");

    session.stop();
    std::filesystem::remove(mnt, ec);
}

} // namespace

} // namespace atlas::adapters
