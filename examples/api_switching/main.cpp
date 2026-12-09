// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file main.cpp
/// @brief Straightforward application-level API switching between zero-allocation native
///        `atlas::filesystem` (explicit caller-owned context, zero hidden globals) and
///        C++ standard-library `std::filesystem` / `std::fstream`.

#include "atlas/api/profile.hpp"
#include "atlas/filesystem.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string_view>

namespace
{

// ── 1. Thin zero-allocation native Atlas storage adapter (explicit context, zero globals) ──
template <typename VfsType>
struct atlas_storage_adapter
{
    using path_type = atlas::filesystem::path;

    explicit atlas_storage_adapter(VfsType& vfs) noexcept
        : ctx(vfs)
        , raw_vfs(vfs)
    {
    }

    bool create_dir(const path_type& p) noexcept
    {
        atlas::filesystem::error_code ec{};
        return ctx.create_directory(p, ec) && !ec;
    }

    bool write_all(const path_type& p, std::string_view data) noexcept
    {
        auto f = atlas::filesystem::file<VfsType>::open(raw_vfs, p,
                                                        atlas::fs::open_flags::write |
                                                            atlas::fs::open_flags::create |
                                                            atlas::fs::open_flags::truncate);
        if (!f.has_value())
        {
            return false;
        }
        auto n = f.value().write(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(data.data()), data.size()));
        return n.has_value() && n.value() == data.size() &&
               f.value().sync() == atlas::core::error::ok;
    }

    bool read_all(const path_type& p, std::span<char> out, std::size_t& out_len) noexcept
    {
        auto f = atlas::filesystem::file<VfsType>::open(raw_vfs, p, atlas::fs::open_flags::read);
        if (!f.has_value())
        {
            return false;
        }
        auto n =
            f.value().read(std::span<uint8_t>(reinterpret_cast<uint8_t*>(out.data()), out.size()));
        if (!n.has_value())
        {
            return false;
        }
        out_len = n.value();
        return true;
    }

    bool exists(const path_type& p) noexcept
    {
        atlas::filesystem::error_code ec{};
        return ctx.exists(p, ec) && !ec;
    }

    bool rename_path(const path_type& from, const path_type& to) noexcept
    {
        atlas::filesystem::error_code ec{};
        ctx.rename(from, to, ec);
        return !ec;
    }

    bool remove_path(const path_type& p) noexcept
    {
        atlas::filesystem::error_code ec{};
        return ctx.remove(p, ec) && !ec;
    }

    atlas::filesystem::context<VfsType> ctx;
    VfsType& raw_vfs;
};

// ── 2. Thin C++ standard-library storage adapter (for Standard/Hybrid profiles) ──
struct std_storage_adapter
{
    using path_type = std::filesystem::path;

    bool create_dir(const path_type& p)
    {
        std::error_code ec{};
        return std::filesystem::create_directory(p, ec) && !ec;
    }

    bool write_all(const path_type& p, std::string_view data)
    {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        if (!ofs)
        {
            return false;
        }
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
        ofs.flush();
        return static_cast<bool>(ofs);
    }

    bool read_all(const path_type& p, std::span<char> out, std::size_t& out_len)
    {
        std::ifstream ifs(p, std::ios::binary);
        if (!ifs)
        {
            return false;
        }
        ifs.read(out.data(), static_cast<std::streamsize>(out.size()));
        out_len = static_cast<std::size_t>(ifs.gcount());
        return out_len > 0U;
    }

    bool exists(const path_type& p)
    {
        std::error_code ec{};
        return std::filesystem::exists(p, ec) && !ec;
    }

    bool rename_path(const path_type& from, const path_type& to)
    {
        std::error_code ec{};
        std::filesystem::rename(from, to, ec);
        return !ec;
    }

    bool remove_path(const path_type& p)
    {
        std::error_code ec{};
        return std::filesystem::remove(p, ec) && !ec;
    }
};

// ── 3. Identical application business logic running unchanged on EITHER backend ──
template <typename StorageAdapter>
bool run_app_config_workflow(StorageAdapter& storage,
                             const typename StorageAdapter::path_type& root)
{
    const auto cfg_dir = root / "cfg";
    const auto tmp_file = cfg_dir / "settings.tmp";
    const auto live_file = cfg_dir / "settings.cfg";
    constexpr std::string_view k_payload = "sample_rate_hz=1000\nmode=deterministic\n";

    if (!storage.create_dir(cfg_dir))
    {
        return false;
    }
    if (!storage.write_all(tmp_file, k_payload))
    {
        return false;
    }
    if (!storage.rename_path(tmp_file, live_file) || storage.exists(tmp_file) ||
        !storage.exists(live_file))
    {
        return false;
    }
    std::array<char, 128> buf{};
    std::size_t n = 0U;
    if (!storage.read_all(live_file, buf, n) || n != k_payload.size() ||
        std::string_view(buf.data(), n) != k_payload)
    {
        return false;
    }
    return storage.remove_path(live_file) && storage.remove_path(cfg_dir);
}

} // namespace

int main()
{
    std::printf("Atlas API Switching Example (active build profile: %s)\n",
                atlas::active_profile_name());

    // Path A: Zero-allocation native Atlas (explicit caller-owned stack/static context)
    atlas::sim::static_ram_block_device<64U> ram_disk;
    atlas::littlefs::littlefs_volume lfs(ram_disk);
    if (lfs.format(atlas::partition::destructive_authorization::authorize()) !=
        atlas::core::error::ok)
    {
        std::fprintf(stderr, "FAIL: LittleFS format failed\n");
        return 1;
    }
    atlas::vfs::vfs_instance<2U, 8U, 4U> vfs;
    if (vfs.mount("/", lfs) != atlas::core::error::ok)
    {
        std::fprintf(stderr, "FAIL: VFS mount failed\n");
        return 1;
    }
    atlas_storage_adapter<decltype(vfs)> atlas_adapter(vfs);
    if (!run_app_config_workflow(atlas_adapter, atlas::filesystem::path("/")))
    {
        std::fprintf(stderr, "FAIL: Native Atlas workflow failed\n");
        return 1;
    }
    std::printf("  [PASS] Native Atlas zero-alloc workflow (explicit context, zero globals)\n");

    // Path B: Standard C++ std::filesystem + std::fstream (runs on host or FUSE/Newlib mount)
    const std::filesystem::path std_root = "/tmp/atlas_api_switching_example";
    std::error_code ec{};
    std::filesystem::remove_all(std_root, ec);
    std::filesystem::create_directory(std_root, ec);
    std_storage_adapter std_adapter{};
    const bool std_ok = run_app_config_workflow(std_adapter, std_root);
    std::filesystem::remove_all(std_root, ec);
    if (!std_ok)
    {
        std::fprintf(stderr, "FAIL: Standard C++ workflow failed\n");
        return 1;
    }
    std::printf("  [PASS] Standard C++ std::filesystem/std::fstream workflow\n");
    return 0;
}
