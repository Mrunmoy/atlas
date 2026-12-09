// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
//
// Hybrid profile example: Strict zero-alloc API + POSIX fd_table + C/Newlib syscall bridge +
// Standard C FILE* interop + bounded_heap on one VFS.

#include "atlas/compat/bounded_heap.hpp"
#include "atlas/compat/newlib_syscalls.hpp"
#include "atlas/filesystem.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/posix/fd_table.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <array>
#include <cstdio>
#include <cstring>
#include <string_view>

int main()
{
    atlas::sim::static_ram_block_device<64U> disk;
    atlas::littlefs::littlefs_volume lfs(disk);
    if (lfs.format(atlas::partition::destructive_authorization::authorize()) !=
        atlas::core::error::ok)
    {
        return 1;
    }

    atlas::vfs::vfs_instance<2U, 8U, 4U> vfs;
    if (vfs.mount("/app", lfs) != atlas::core::error::ok)
    {
        return 1;
    }

    // 1. Time-critical task writes via Strict zero-alloc RAII API
    constexpr std::string_view k_line = "ts=100,temp=24.5\n";
    {
        auto f = atlas::filesystem::file<decltype(vfs)>::open(
            vfs, atlas::filesystem::path("/app/telemetry.csv"),
            atlas::fs::open_flags::write | atlas::fs::open_flags::create,
            atlas::vfs::share_mode::read_write);
        if (!f.has_value())
        {
            return 1;
        }
        (void)f.value().write(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(k_line.data()), k_line.size()));
    }

    // 2. Standard/POSIX component reads the exact same file via bounded fd_table
    atlas::posix::fd_table<decltype(vfs), 8U> fds(vfs);
    int err = 0;
    const int fd = fds.open("/app/telemetry.csv", atlas::posix::k_o_rdonly, err);
    if (fd < 0)
    {
        return 1;
    }
    std::array<char, 64U> buf{};
    const int64_t n = fds.read(fd, buf.data(), buf.size(), err);
    (void)fds.close(fd, err);
    if (n != static_cast<int64_t>(k_line.size()) ||
        std::string_view(buf.data(), static_cast<std::size_t>(n)) != k_line)
    {
        return 1;
    }

    // 3. C/Newlib syscall bridge (backs fopen/fread/open/read on Newlib bare-metal targets)
#if defined(ATLAS_EXAMPLE_HAS_COMPAT_SYSCALLS)
    const atlas::compat::vfs_bridge bridge = atlas::compat::make_vfs_bridge(vfs);
    atlas::compat::register_syscall_bridge(&bridge);
    int sys_err = 0;
    const int sfd = atlas::compat::atlas_sys_open("/app/telemetry.csv", 0, &sys_err);
    std::array<char, 64U> sbuf{};
    const std::ptrdiff_t sn =
        (sfd >= 0) ? atlas::compat::atlas_sys_read(sfd, sbuf.data(), sbuf.size(), &sys_err) : -1;
    if (sfd >= 0)
    {
        (void)atlas::compat::atlas_sys_close(sfd, &sys_err);
    }
    atlas::compat::unregister_syscall_bridge();
    if (sn != static_cast<std::ptrdiff_t>(k_line.size()) ||
        std::string_view(sbuf.data(), static_cast<std::size_t>(sn)) != k_line)
    {
        return 1;
    }
#endif

    // 4. Standard C FILE* mirror (identical payload via stdio on host or Newlib/FUSE target)
    const char* tmp_stdio = "/tmp/atlas_hybrid_stdio.csv";
    std::FILE* fp = std::fopen(tmp_stdio, "wb");
    if (fp == nullptr)
    {
        return 1;
    }
    const std::size_t fw = std::fwrite(k_line.data(), 1U, k_line.size(), fp);
    (void)std::fclose(fp);
    fp = std::fopen(tmp_stdio, "rb");
    std::array<char, 64U> cbuf{};
    const std::size_t fr = (fp != nullptr) ? std::fread(cbuf.data(), 1U, cbuf.size(), fp) : 0U;
    if (fp != nullptr)
    {
        (void)std::fclose(fp);
    }
    (void)std::remove(tmp_stdio);
    if (fw != k_line.size() || fr != k_line.size() ||
        std::string_view(cbuf.data(), fr) != k_line)
    {
        return 1;
    }

    // 5. Optional caller-supplied bounded compatibility heap with explicit budget
    alignas(std::max_align_t) std::array<uint8_t, 1024U> heap_arena{};
    atlas::compat::bounded_heap heap(heap_arena);
    void* scratch = heap.allocate(128U);
    const auto hs = heap.stats();
    heap.deallocate(scratch);

    std::printf("[hybrid_posix_and_strict] POSIX/syscall/FILE* read %lld bytes: %.*s",
                static_cast<long long>(n), static_cast<int>(n), buf.data());
    std::printf("[hybrid_posix_and_strict] compat heap high_water=%zu/%zu B\n",
                hs.high_water_bytes, hs.total_bytes);
    return 0;
}
