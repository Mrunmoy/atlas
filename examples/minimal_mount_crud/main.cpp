// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
//
// Minimal filesystem mounting and file/directory CRUD example:
// open, write, read, seek, stat, mkdir, readdir, rename, unlink, rmdir.

#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>

int main()
{
    using atlas::core::error;
    using atlas::fs::open_flags;
    using atlas::fs::seek_origin;

    // 1. Caller-owned block device + filesystem volume + VFS (zero heap)
    atlas::sim::static_ram_block_device<128U> ram_disk;
    atlas::littlefs::littlefs_volume lfs(ram_disk);
    if (lfs.format(atlas::partition::destructive_authorization::authorize()) != error::ok)
    {
        std::fprintf(stderr, "format failed\n");
        return 1;
    }

    atlas::vfs::vfs_instance<2U, 8U, 4U> vfs;
    if (vfs.mount("/data", lfs) != error::ok)
    {
        std::fprintf(stderr, "mount failed\n");
        return 1;
    }

    // 2. Create directory
    if (vfs.mkdir("/data/logs") != error::ok)
    {
        std::fprintf(stderr, "mkdir failed\n");
        return 1;
    }

    // 3. Open, write, seek, and read back a file
    auto fh = vfs.open("/data/logs/boot.txt",
                       open_flags::read | open_flags::write | open_flags::create |
                           open_flags::truncate);
    if (!fh.has_value())
    {
        std::fprintf(stderr, "open failed\n");
        return 1;
    }

    constexpr std::string_view k_initial = "header:0000\nstatus=ok\n";
    auto written = vfs.write(fh.value(),
                             std::span<const uint8_t>(
                                 reinterpret_cast<const uint8_t*>(k_initial.data()),
                                 k_initial.size()));
    if (!written.has_value() || written.value() != k_initial.size())
    {
        std::fprintf(stderr, "write failed\n");
        return 1;
    }

    // Seek to offset 7 and overwrite "0000" with "0042"
    constexpr std::string_view k_patch = "0042";
    auto pos = vfs.seek(fh.value(), 7, seek_origin::set);
    if (!pos.has_value() || pos.value() != 7U)
    {
        std::fprintf(stderr, "seek failed\n");
        return 1;
    }
    auto patched = vfs.write(fh.value(),
                             std::span<const uint8_t>(
                                 reinterpret_cast<const uint8_t*>(k_patch.data()),
                                 k_patch.size()));
    if (!patched.has_value() || patched.value() != k_patch.size())
    {
        std::fprintf(stderr, "patch write failed\n");
        return 1;
    }

    // Seek back to start and read the full file
    if (!vfs.seek(fh.value(), 0, seek_origin::set).has_value())
    {
        std::fprintf(stderr, "rewind seek failed\n");
        return 1;
    }
    std::array<uint8_t, 64U> buf{};
    auto nread = vfs.read(fh.value(), buf);
    if (!nread.has_value() || nread.value() != k_initial.size())
    {
        std::fprintf(stderr, "read failed\n");
        return 1;
    }
    if (vfs.sync(fh.value()) != error::ok || vfs.close(fh.value()) != error::ok)
    {
        std::fprintf(stderr, "sync/close failed\n");
        return 1;
    }

    const std::string_view content(reinterpret_cast<const char*>(buf.data()), nread.value());
    if (content != "header:0042\nstatus=ok\n")
    {
        std::fprintf(stderr, "content mismatch\n");
        return 1;
    }

    // 4. Stat the file
    auto st = vfs.stat("/data/logs/boot.txt");
    if (!st.has_value() || st.value().type != atlas::fs::file_type::regular ||
        st.value().size != k_initial.size())
    {
        std::fprintf(stderr, "stat failed\n");
        return 1;
    }

    // 5. Rename the file
    if (vfs.rename("/data/logs/boot.txt", "/data/logs/boot_v2.txt") != error::ok)
    {
        std::fprintf(stderr, "rename failed\n");
        return 1;
    }

    // 6. Enumerate directory entries with opendir / readdir / closedir
    auto dh = vfs.opendir("/data/logs");
    if (!dh.has_value())
    {
        std::fprintf(stderr, "opendir failed\n");
        return 1;
    }
    atlas::fs::dir_entry entry{};
    std::size_t entry_count = 0U;
    bool found_renamed = false;
    while (true)
    {
        auto has_next = vfs.readdir(dh.value(), entry);
        if (!has_next.has_value())
        {
            std::fprintf(stderr, "readdir failed\n");
            return 1;
        }
        if (!has_next.value())
        {
            break;
        }
        ++entry_count;
        if (entry.name.view() == "boot_v2.txt")
        {
            found_renamed = true;
        }
    }
    if (vfs.closedir(dh.value()) != error::ok || !found_renamed)
    {
        std::fprintf(stderr, "directory verification failed\n");
        return 1;
    }

    // 7. Clean up: unlink file, remove empty directory, unmount
    if (vfs.unlink("/data/logs/boot_v2.txt") != error::ok ||
        vfs.rmdir("/data/logs") != error::ok ||
        vfs.unmount("/data") != error::ok)
    {
        std::fprintf(stderr, "cleanup/unmount failed\n");
        return 1;
    }

    std::printf("[minimal_mount_crud] PASS: open/write/seek/read/stat/mkdir/readdir(%zu)/rename/unlink/rmdir\n",
                entry_count);
    return 0;
}
