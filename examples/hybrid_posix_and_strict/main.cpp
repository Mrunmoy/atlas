// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
//
// Hybrid profile example: Strict zero-alloc API + POSIX fd_table + bounded_heap on one VFS.

#include "atlas/compat/bounded_heap.hpp"
#include "atlas/filesystem.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/posix/fd_table.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <array>
#include <cstdio>
#include <string_view>

int main()
{
    atlas::sim::static_ram_block_device<64U> disk;
    atlas::littlefs::littlefs_volume lfs(disk);
    (void)lfs.format(atlas::partition::destructive_authorization::authorize());

    atlas::vfs::vfs_instance<2U, 8U, 4U> vfs;
    (void)vfs.mount("/app", lfs);

    // 1. Time-critical task writes via Strict zero-alloc RAII API
    {
        auto f = atlas::filesystem::file<decltype(vfs)>::open(
            vfs, atlas::filesystem::path("/app/telemetry.csv"),
            atlas::fs::open_flags::write | atlas::fs::open_flags::create,
            atlas::vfs::share_mode::read_write);
        if (!f.has_value())
        {
            return 1;
        }
        const std::string_view line = "ts=100,temp=24.5\n";
        (void)f.value().write(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(line.data()), line.size()));
    }

    // 2. Standard/POSIX component reads the exact same file via bounded fd_table
    atlas::posix::fd_table<decltype(vfs), 8U> fds(vfs);
    int err = 0;
    const int fd = fds.open("/app/telemetry.csv", atlas::posix::k_o_rdonly, err);
    if (fd < 0)
    {
        return 1;
    }
    std::array<char, 64> buf{};
    const int64_t n = fds.read(fd, buf.data(), buf.size(), err);
    (void)fds.close(fd, err);

    // 3. Optional caller-supplied bounded compatibility heap with explicit budget
    alignas(std::max_align_t) std::array<uint8_t, 1024U> heap_arena{};
    atlas::compat::bounded_heap heap(heap_arena);
    void* scratch = heap.allocate(128U);
    const auto hs = heap.stats();
    heap.deallocate(scratch);

    std::printf("[hybrid_posix_and_strict] POSIX read %lld bytes: %.*s",
                static_cast<long long>(n), static_cast<int>(n), buf.data());
    std::printf("[hybrid_posix_and_strict] compat heap high_water=%zu/%zu B\n",
                hs.high_water_bytes, hs.total_bytes);
    return 0;
}
