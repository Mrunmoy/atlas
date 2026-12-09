// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file main.cpp
/// @brief Bare-metal ARM Cortex-M4F Hybrid application executed live on QEMU (`mps2-an386`):
///        exercises real libc FILE*, real libstdc++ std::ofstream/std::ifstream,
///        real libstdc++ std::filesystem, and native atlas::filesystem on the exact same
///        Atlas-managed LittleFS volume, measuring actual Newlib `_sbrk_r` heap consumption.

#include "atlas/compat/newlib_syscalls.hpp"
#include "atlas/filesystem.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

extern "C" void atlas_arm_puts(const char* s) noexcept;

namespace
{

// Caller-owned bounded heap backing Newlib `_sbrk_r` (128 KiB)
alignas(8) std::uint8_t g_sbrk_arena[128U * 1024U];
atlas::sim::static_ram_block_device<64U> g_ram_disk;
atlas::littlefs::littlefs_volume g_lfs(g_ram_disk);
atlas::vfs::vfs_instance<2U, 8U, 4U> g_vfs;

void log_line(const char* tag, std::size_t val)
{
    char buf[96]{};
    std::snprintf(buf, sizeof(buf), "[ARM-M4-QEMU] %s: %u\n", tag, static_cast<unsigned>(val));
    atlas_arm_puts(buf);
}

} // namespace

extern "C" void atlas_init_early_heap() noexcept
{
    atlas::compat::register_syscall_bridge(nullptr, g_sbrk_arena, sizeof(g_sbrk_arena));
}

int main()
{
    atlas_arm_puts("[ARM-M4-QEMU] Booting Atlas Embedded Hybrid Firmware...\n");
    log_line("sbrk_used_during_crt_init_bytes", atlas::compat::sbrk_used_bytes());

    if (g_lfs.format(atlas::partition::destructive_authorization::authorize()) !=
        atlas::core::error::ok)
    {
        atlas_arm_puts("[ARM-M4-QEMU] FAIL: lfs.format\n");
        return 1;
    }
    if (g_vfs.mount("/", g_lfs) != atlas::core::error::ok)
    {
        atlas_arm_puts("[ARM-M4-QEMU] FAIL: vfs.mount\n");
        return 2;
    }

    const atlas::compat::vfs_bridge bridge = atlas::compat::make_vfs_bridge(g_vfs);
    atlas::compat::register_syscall_bridge(&bridge);
    log_line("sbrk_used_before_std_bytes", atlas::compat::sbrk_used_bytes());

    // 1. Real Newlib libc FILE* (fopen / fwrite / fclose / fread) -> Atlas LittleFS
    {
        std::FILE* fp = std::fopen("/stdio.txt", "wb");
        if (fp == nullptr)
        {
            atlas_arm_puts("[ARM-M4-QEMU] FAIL: fopen(wb)\n");
            return 3;
        }
        const char* msg = "Hello from ARM Newlib FILE*!";
        if (std::fwrite(msg, 1U, std::strlen(msg), fp) != std::strlen(msg))
        {
            atlas_arm_puts("[ARM-M4-QEMU] FAIL: fwrite\n");
            return 4;
        }
        std::fclose(fp);

        fp = std::fopen("/stdio.txt", "rb");
        if (fp == nullptr)
        {
            atlas_arm_puts("[ARM-M4-QEMU] FAIL: fopen(rb)\n");
            return 5;
        }
        char rb[64]{};
        const std::size_t n = std::fread(rb, 1U, sizeof(rb) - 1U, fp);
        std::fclose(fp);
        if (n != std::strlen(msg) || std::strcmp(rb, msg) != 0)
        {
            atlas_arm_puts("[ARM-M4-QEMU] FAIL: fread mismatch\n");
            return 6;
        }
        atlas_arm_puts("[ARM-M4-QEMU] PASS: libc FILE* round-trip on Atlas LittleFS\n");
        log_line("sbrk_used_after_FILE_bytes", atlas::compat::sbrk_used_bytes());
    }

    // 2. Real ARM libstdc++ std::ofstream / std::ifstream -> Atlas LittleFS
    {
        std::ofstream ofs("/stream.txt");
        if (!ofs.is_open())
        {
            atlas_arm_puts("[ARM-M4-QEMU] FAIL: std::ofstream open\n");
            return 7;
        }
        ofs << "Hello from ARM std::ofstream!";
        ofs.close();

        std::ifstream ifs("/stream.txt");
        std::string line;
        std::getline(ifs, line);
        if (line != "Hello from ARM std::ofstream!")
        {
            atlas_arm_puts("[ARM-M4-QEMU] FAIL: std::ifstream mismatch\n");
            return 8;
        }
        atlas_arm_puts("[ARM-M4-QEMU] PASS: libstdc++ std::ofstream/std::ifstream round-trip\n");
        log_line("sbrk_used_after_fstream_bytes", atlas::compat::sbrk_used_bytes());
    }

    // 3. Real ARM libstdc++ std::filesystem (exists, file_size, create_directory) -> Atlas LittleFS
    {
        std::error_code ec;
        const bool ex = std::filesystem::exists("/stream.txt", ec);
        const auto sz = std::filesystem::file_size("/stream.txt", ec);
        const bool mk = std::filesystem::create_directory("/stddir", ec);
        const bool dir_ex = std::filesystem::is_directory("/stddir", ec);
        if (ec || !ex || sz != std::strlen("Hello from ARM std::ofstream!") || !mk || !dir_ex)
        {
            atlas_arm_puts("[ARM-M4-QEMU] FAIL: std::filesystem checks\n");
            return 9;
        }
        atlas_arm_puts(
            "[ARM-M4-QEMU] PASS: libstdc++ std::filesystem (exists/file_size/create_directory)\n");
        log_line("sbrk_used_after_std_fs_bytes", atlas::compat::sbrk_used_bytes());
    }

    // 4. Hybrid cross-check: native Atlas API reads what std::ofstream wrote, and vice versa
    {
        atlas::filesystem::context native(g_vfs);
        atlas::filesystem::error_code aec{};
        const auto st = native.status(atlas::filesystem::path("/stddir"), aec);
        if (aec || st.type != atlas::fs::file_type::directory)
        {
            atlas_arm_puts("[ARM-M4-QEMU] FAIL: native atlas::filesystem status(/stddir)\n");
            return 10;
        }
        auto fh = g_vfs.open("/stream.txt", atlas::fs::open_flags::read);
        if (!fh.has_value())
        {
            atlas_arm_puts("[ARM-M4-QEMU] FAIL: native vfs.open(/stream.txt)\n");
            return 11;
        }
        std::uint8_t buf[64]{};
        auto rn = g_vfs.read(fh.value(), buf);
        (void)g_vfs.close(fh.value());
        if (!rn.has_value() || std::memcmp(buf, "Hello from ARM std::ofstream!", rn.value()) != 0)
        {
            atlas_arm_puts("[ARM-M4-QEMU] FAIL: native read mismatch\n");
            return 12;
        }
        atlas_arm_puts(
            "[ARM-M4-QEMU] PASS: Hybrid native Atlas + std::fstream + std::filesystem\n");
    }

    log_line("sbrk_used_peak_total_bytes", atlas::compat::sbrk_used_bytes());
    atlas_arm_puts("[ARM-M4-QEMU] ALL EMBEDDED HYBRID CHECKS PASSED!\n");
    return 0;
}
