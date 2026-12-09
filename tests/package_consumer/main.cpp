// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file main.cpp
/// @brief Standalone consumer validating installed Atlas CMake package targets end-to-end.

#include "atlas/core/error.hpp"
#include "atlas/exfat/exfat_volume.hpp"
#include "atlas/ext/ext_volume.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/mmc/emmc_protocol.hpp"
#include "atlas/mmc/mmc_host_controller.hpp"
#include "atlas/nvme/nvme_controller.hpp"
#include "atlas/observability/metrics.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/sim/sim_raw_flash.hpp"
#include "atlas/vfs/page_cache.hpp"
#include "atlas/vfs/stream_writer.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>

namespace
{

// Caller-owned static storage backing simulated block/flash volumes (zero heap allocation).
atlas::sim::static_nor_flash<16U, 4096U> g_nor_flash{};
alignas(8) std::array<uint8_t, 2U * 1024U * 1024U> g_exfat_storage{};
alignas(8) std::array<uint8_t, 2U * 1024U * 1024U> g_ext_storage{};
atlas::exfat::exfat_arena g_exfat_arena{};
atlas::ext::ext_arena g_ext_arena{};

class stub_mmc_host final : public atlas::mmc::mmc_host_controller
{
public:
    [[nodiscard]] atlas::mmc::mmc_host_capabilities capabilities() const noexcept override
    {
        return atlas::mmc::mmc_host_capabilities{};
    }
    [[nodiscard]] atlas::core::error reset() noexcept override
    {
        return atlas::core::error::ok;
    }
    [[nodiscard]] atlas::core::error set_clock_hz(uint32_t) noexcept override
    {
        return atlas::core::error::ok;
    }
    [[nodiscard]] atlas::core::error set_bus_width(atlas::mmc::bus_width) noexcept override
    {
        return atlas::core::error::ok;
    }
    [[nodiscard]] atlas::core::error set_timing_mode(atlas::mmc::timing_mode) noexcept override
    {
        return atlas::core::error::ok;
    }
    [[nodiscard]] atlas::core::error
    set_signal_voltage(atlas::mmc::signal_voltage) noexcept override
    {
        return atlas::core::error::ok;
    }
    [[nodiscard]] atlas::core::error send_command(const atlas::mmc::mmc_command&,
                                                  atlas::mmc::mmc_response&) noexcept override
    {
        return atlas::core::error::unsupported;
    }
    [[nodiscard]] atlas::core::error send_data_command(const atlas::mmc::mmc_command&,
                                                       const atlas::mmc::mmc_data&,
                                                       atlas::mmc::mmc_response&) noexcept override
    {
        return atlas::core::error::unsupported;
    }
    void delay_us(uint32_t) noexcept override {}
};

template <typename VfsT>
bool write_and_verify_file(VfsT& vfs, std::string_view path, std::string_view payload) noexcept
{
    auto wf = vfs.open(path, atlas::fs::open_flags::write | atlas::fs::open_flags::create |
                                 atlas::fs::open_flags::truncate);
    if (!wf.has_value())
    {
        std::printf("[FAIL] open for write failed on %.*s\n", static_cast<int>(path.size()),
                    path.data());
        return false;
    }

    const std::span<const uint8_t> bytes(reinterpret_cast<const uint8_t*>(payload.data()),
                                         payload.size());
    const auto written = vfs.write(wf.value(), bytes);
    if (!written.has_value() || written.value() != payload.size())
    {
        (void)vfs.close(wf.value());
        std::printf("[FAIL] write failed on %.*s\n", static_cast<int>(path.size()), path.data());
        return false;
    }
    if (vfs.sync(wf.value()) != atlas::core::error::ok ||
        vfs.close(wf.value()) != atlas::core::error::ok)
    {
        std::printf("[FAIL] sync/close failed on %.*s\n", static_cast<int>(path.size()),
                    path.data());
        return false;
    }

    auto rf = vfs.open(path, atlas::fs::open_flags::read);
    if (!rf.has_value())
    {
        std::printf("[FAIL] open for read failed on %.*s\n", static_cast<int>(path.size()),
                    path.data());
        return false;
    }

    std::array<uint8_t, 256U> buf{};
    const auto n = vfs.read(rf.value(), std::span<uint8_t>(buf.data(), payload.size()));
    (void)vfs.close(rf.value());
    if (!n.has_value() || n.value() != payload.size() ||
        std::memcmp(buf.data(), payload.data(), payload.size()) != 0)
    {
        std::printf("[FAIL] readback mismatch on %.*s\n", static_cast<int>(path.size()),
                    path.data());
        return false;
    }
    return true;
}

} // namespace

int main() noexcept
{
    // 1. LittleFS on simulated NOR flash + VFS + Write-Back Page Cache + Sequential Stream Writer
    atlas::littlefs::littlefs_volume lfs(g_nor_flash);
    if (lfs.format(atlas::partition::destructive_authorization::authorize()) !=
        atlas::core::error::ok)
    {
        std::printf("[FAIL] littlefs format\n");
        return 1;
    }

    // 2. exFAT on simulated RAM block device
    atlas::sim::span_ram_block_device exfat_dev(g_exfat_storage, 512U);
    atlas::exfat::exfat_volume exfat_vol(exfat_dev, g_exfat_arena);
    if (exfat_vol.format(atlas::partition::destructive_authorization::authorize()) !=
        atlas::core::error::ok)
    {
        std::printf("[FAIL] exfat format\n");
        return 2;
    }

    // 3. ext2 on simulated RAM block device
    atlas::sim::span_ram_block_device ext_dev(g_ext_storage, 512U);
    atlas::ext::ext_volume ext_vol(ext_dev, g_ext_arena);
    if (ext_vol.format(atlas::partition::destructive_authorization::authorize()) !=
        atlas::core::error::ok)
    {
        std::printf("[FAIL] ext format\n");
        return 3;
    }

    // 4. Mount all three backends under one VFS with a write-back page cache on /lfs
    atlas::observability::storage_metrics metrics{};
    atlas::vfs::vfs_page_cache<8U, 512U> page_cache(atlas::vfs::cache_policy::write_back);
    atlas::vfs::vfs_instance<4U, 8U, 4U> vfs(nullptr, &metrics);

    if (vfs.mount("/lfs", lfs, atlas::vfs::mount_options{.page_cache = &page_cache}) !=
        atlas::core::error::ok)
    {
        std::printf("[FAIL] mount /lfs\n");
        return 4;
    }
    if (vfs.mount("/exfat", exfat_vol) != atlas::core::error::ok)
    {
        std::printf("[FAIL] mount /exfat\n");
        return 5;
    }
    if (vfs.mount("/ext", ext_vol) != atlas::core::error::ok)
    {
        std::printf("[FAIL] mount /ext\n");
        return 6;
    }

    // 5. Exercise sequential_stream_writer through VFS + page cache on /lfs/stream.bin
    constexpr std::string_view k_stream_payload = "atlas-stream-writer-end-to-end-ok";
    {
        auto sh = vfs.open("/lfs/stream.bin", atlas::fs::open_flags::write |
                                                  atlas::fs::open_flags::create |
                                                  atlas::fs::open_flags::truncate);
        if (!sh.has_value())
        {
            std::printf("[FAIL] open /lfs/stream.bin\n");
            return 7;
        }
        atlas::vfs::sequential_stream_writer<decltype(vfs), 2U, 256U> writer(vfs, sh.value());
        auto lease = writer.acquire_lease();
        if (!lease.has_value() || lease.value().buffer.size() < k_stream_payload.size())
        {
            std::printf("[FAIL] acquire_lease\n");
            return 8;
        }
        std::memcpy(lease.value().buffer.data(), k_stream_payload.data(), k_stream_payload.size());
        if (writer.commit_lease(lease.value(), k_stream_payload.size()) != atlas::core::error::ok ||
            writer.flush_and_sync() != atlas::core::error::ok)
        {
            std::printf("[FAIL] stream commit/flush_and_sync\n");
            return 9;
        }
        if (vfs.close(sh.value()) != atlas::core::error::ok)
        {
            std::printf("[FAIL] close /lfs/stream.bin\n");
            return 10;
        }
    }

    // Verify streamed file readback through page cache
    {
        auto rh = vfs.open("/lfs/stream.bin", atlas::fs::open_flags::read);
        if (!rh.has_value())
        {
            std::printf("[FAIL] reopen /lfs/stream.bin\n");
            return 11;
        }
        std::array<uint8_t, 64U> readback{};
        const auto n =
            vfs.read(rh.value(), std::span<uint8_t>(readback.data(), k_stream_payload.size()));
        (void)vfs.close(rh.value());
        if (!n.has_value() || n.value() != k_stream_payload.size() ||
            std::memcmp(readback.data(), k_stream_payload.data(), k_stream_payload.size()) != 0)
        {
            std::printf("[FAIL] stream readback mismatch\n");
            return 12;
        }
    }

    // 6. Exercise exFAT and ext2 VFS mounts end-to-end
    if (!write_and_verify_file(vfs, "/exfat/hello.txt", "atlas-exfat-consumer-ok"))
    {
        return 13;
    }
    if (!write_and_verify_file(vfs, "/ext/hello.txt", "atlas-ext-consumer-ok"))
    {
        return 14;
    }

    // 7. Verify atlas::mmc compiled target linkage
    stub_mmc_host mmc_host{};
    atlas::mmc::emmc_protocol emmc(mmc_host);
    if (emmc.init() == atlas::core::error::ok)
    {
        std::printf("[FAIL] unexpected stub emmc init success\n");
        return 15;
    }

    // 8. Verify atlas::nvme compiled target linkage (PRP builder)
    alignas(4096) std::array<uint8_t, 4096U> nvme_page{};
    atlas::nvme::dma_buffer data_buf{
        .virt = nvme_page.data(),
        .phys = 0x100000ULL,
        .size = nvme_page.size(),
    };
    atlas::nvme::prp_descriptor prp{};
    if (atlas::nvme::build_prp(data_buf, 4096U, 4096U, atlas::nvme::dma_buffer{}, prp) !=
            atlas::core::error::ok ||
        prp.prp1 != 0x100000ULL || prp.prp2 != 0ULL)
    {
        std::printf("[FAIL] nvme build_prp\n");
        return 16;
    }

    if (vfs.unmount("/ext", true) != atlas::core::error::ok ||
        vfs.unmount("/exfat", true) != atlas::core::error::ok ||
        vfs.unmount("/lfs", true) != atlas::core::error::ok)
    {
        std::printf("[FAIL] vfs unmount\n");
        return 17;
    }

    const auto snap = metrics.snapshot();
    std::printf("[PASS] atlas_package_consumer: lfs+pcache+stream, exfat, ext, mmc, nvme "
                "(reads=%llu, writes=%llu)\n",
                static_cast<unsigned long long>(snap.logical_reads),
                static_cast<unsigned long long>(snap.logical_writes));
    return 0;
}
