// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
//
// Strict-profile zero-allocation example: NOR flash + LittleFS + atlas::filesystem + observability.

#include "atlas/filesystem.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/observability/metrics.hpp"
#include "atlas/sim/sim_raw_flash.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <cstdio>
#include <string_view>

int main()
{
    namespace fs = atlas::filesystem;

    // 1. Caller-owned NOR flash simulator (16 × 4 KiB = 64 KiB) + LittleFS volume
    atlas::sim::static_nor_flash<16U, 4096U> flash;
    atlas::littlefs::littlefs_volume lfs(flash);

    if (lfs.format(atlas::partition::destructive_authorization::authorize()) !=
        atlas::core::error::ok)
    {
        std::printf("format failed\n");
        return 1;
    }

    // 2. Caller-owned VFS + observability metrics (zero heap, zero globals)
    atlas::core::steady_stub_clock clk{1000U};
    atlas::observability::storage_metrics metrics;
    atlas::vfs::vfs_instance<2U, 8U, 4U> vfs(nullptr, &metrics, &clk);

    if (vfs.mount("/cfg", lfs) != atlas::core::error::ok)
    {
        std::printf("mount failed\n");
        return 1;
    }

    // 3. Use std::filesystem-like allocation-free API
    fs::context<decltype(vfs)> ctx(vfs);
    fs::error_code ec{};
    const fs::path dir = fs::path("/cfg") / "sensors";
    (void)ctx.create_directory(dir, ec);

    const fs::path file_path = dir / "calib.txt";
    {
        auto f = fs::file<decltype(vfs)>::open(
            vfs, file_path, atlas::fs::open_flags::write | atlas::fs::open_flags::create);
        if (!f.has_value())
        {
            return 1;
        }
        const std::string_view payload = "gain=1.025 offset=-0.004\n";
        (void)f.value().write(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(payload.data()), payload.size()));
        (void)f.value().sync();
    }

    // 4. Read back and inspect metrics
    auto rf = fs::file<decltype(vfs)>::open(vfs, file_path, atlas::fs::open_flags::read);
    if (!rf.has_value())
    {
        return 1;
    }
    std::array<uint8_t, 64> buf{};
    auto n = rf.value().read(buf);
    if (!n.has_value())
    {
        return 1;
    }

    const auto snap = metrics.snapshot();
    std::printf("[strict_bare_metal] read %zu bytes: %.*s", n.value(),
                static_cast<int>(n.value()), reinterpret_cast<const char*>(buf.data()));
    std::printf("[strict_bare_metal] logical_reads=%llu logical_writes=%llu block0_erases=%u\n",
                static_cast<unsigned long long>(snap.logical_reads),
                static_cast<unsigned long long>(snap.logical_writes),
                flash.erase_count(0U));
    return 0;
}
