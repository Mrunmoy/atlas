// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file test_filex_bench.cpp
/// @brief Real Eclipse FileX v6.5.2 (FX_STANDALONE_ENABLE) integration via
///        atlas::adapters::external_fs_backend + head-to-head SD latency benchmark
///        against atlas::fat and ChaN FatFs R0.16 with equivalent flush/sync durability.

#include "atlas/adapters/external_fs_adapter.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

extern "C" {
#include "fx_api.h"
}

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string_view>

namespace
{

class metered_sd_device final : public atlas::block::block_device
{
public:
    explicit metered_sd_device(atlas::block::block_device& inner) noexcept : m_inner(inner) {}

    void reset_counters() noexcept
    {
        read_ops = 0;
        write_ops = 0;
        sync_ops = 0;
        read_sectors_total = 0;
        write_sectors_total = 0;
    }

    uint64_t simulated_us() const noexcept
    {
        return read_ops * 250ULL + write_ops * 800ULL + sync_ops * 1200ULL;
    }

    atlas::block::block_device_info info() const noexcept override { return m_inner.info(); }

    atlas::core::error read_sectors(uint64_t lba, uint32_t count,
                                    std::span<uint8_t> dst) noexcept override
    {
        ++read_ops;
        read_sectors_total += count;
        return m_inner.read_sectors(lba, count, dst);
    }

    atlas::core::error write_sectors(uint64_t lba, uint32_t count,
                                     std::span<const uint8_t> src) noexcept override
    {
        ++write_ops;
        write_sectors_total += count;
        return m_inner.write_sectors(lba, count, src);
    }

    atlas::core::error sync() noexcept override
    {
        ++sync_ops;
        return m_inner.sync();
    }

    uint64_t read_ops{0};
    uint64_t write_ops{0};
    uint64_t sync_ops{0};
    uint64_t read_sectors_total{0};
    uint64_t write_sectors_total{0};

private:
    atlas::block::block_device& m_inner;
};

// Concrete Eclipse FileX block driver backed by atlas::block::block_device*
extern "C" VOID atlas_filex_driver(FX_MEDIA* media_ptr)
{
    auto* dev = static_cast<atlas::block::block_device*>(media_ptr->fx_media_driver_info);
    if (dev == nullptr)
    {
        media_ptr->fx_media_driver_status = FX_IO_ERROR;
        return;
    }

    switch (media_ptr->fx_media_driver_request)
    {
        case FX_DRIVER_INIT:
        case FX_DRIVER_UNINIT:
            media_ptr->fx_media_driver_status = FX_SUCCESS;
            break;

        case FX_DRIVER_BOOT_READ:
        {
            const auto err = dev->read_sectors(
                0ULL, 1U,
                std::span<uint8_t>(static_cast<uint8_t*>(media_ptr->fx_media_driver_buffer), 512U));
            media_ptr->fx_media_driver_status =
                (err == atlas::core::error::ok) ? FX_SUCCESS : FX_IO_ERROR;
            break;
        }

        case FX_DRIVER_BOOT_WRITE:
        {
            const auto err = dev->write_sectors(
                0ULL, 1U,
                std::span<const uint8_t>(
                    static_cast<const uint8_t*>(media_ptr->fx_media_driver_buffer), 512U));
            media_ptr->fx_media_driver_status =
                (err == atlas::core::error::ok) ? FX_SUCCESS : FX_IO_ERROR;
            break;
        }

        case FX_DRIVER_READ:
        {
            const uint64_t lba = media_ptr->fx_media_driver_logical_sector;
            const uint32_t cnt = media_ptr->fx_media_driver_sectors;
            const auto err = dev->read_sectors(
                lba, cnt,
                std::span<uint8_t>(static_cast<uint8_t*>(media_ptr->fx_media_driver_buffer),
                                   static_cast<size_t>(cnt) * 512U));
            media_ptr->fx_media_driver_status =
                (err == atlas::core::error::ok) ? FX_SUCCESS : FX_IO_ERROR;
            break;
        }

        case FX_DRIVER_WRITE:
        {
            const uint64_t lba = media_ptr->fx_media_driver_logical_sector;
            const uint32_t cnt = media_ptr->fx_media_driver_sectors;
            const auto err = dev->write_sectors(
                lba, cnt,
                std::span<const uint8_t>(
                    static_cast<const uint8_t*>(media_ptr->fx_media_driver_buffer),
                    static_cast<size_t>(cnt) * 512U));
            media_ptr->fx_media_driver_status =
                (err == atlas::core::error::ok) ? FX_SUCCESS : FX_IO_ERROR;
            break;
        }

        case FX_DRIVER_FLUSH:
        {
            const auto err = dev->sync();
            media_ptr->fx_media_driver_status =
                (err == atlas::core::error::ok) ? FX_SUCCESS : FX_IO_ERROR;
            break;
        }

        case FX_DRIVER_ABORT:
        case FX_DRIVER_RELEASE_SECTORS:
            media_ptr->fx_media_driver_status = FX_SUCCESS;
            break;

        default:
            media_ptr->fx_media_driver_status = FX_IO_ERROR;
            break;
    }
}

struct filex_adapter_ctx
{
    FX_MEDIA media{};
    std::array<FX_FILE, 4> files{};
    std::array<bool, 4> in_use{};
};

int fx_mount_cb(void*, bool) noexcept
{
    return 0;
}

int fx_unmount_cb(void*) noexcept
{
    return 0;
}

int fx_open_cb(void* ctx_ptr, const char* path, atlas::fs::open_flags flags, uint32_t* out_id) noexcept
{
    auto* ctx = static_cast<filex_adapter_ctx*>(ctx_ptr);
    const char* name = (path[0] == '/') ? (path + 1) : path;
    char mutable_name[64]{};
    std::strncpy(mutable_name, name, sizeof(mutable_name) - 1U);

    for (uint32_t i = 0; i < ctx->files.size(); ++i)
    {
        if (!ctx->in_use[i])
        {
            const bool write =
                (static_cast<uint32_t>(flags) & static_cast<uint32_t>(atlas::fs::open_flags::write)) !=
                0U;
            const bool create =
                (static_cast<uint32_t>(flags) & static_cast<uint32_t>(atlas::fs::open_flags::create)) !=
                0U;
            if (create)
            {
                const UINT cr = fx_file_create(&ctx->media, mutable_name);
                if (cr != FX_SUCCESS && cr != FX_ALREADY_CREATED)
                {
                    return -1;
                }
            }
            const UINT mode = write ? FX_OPEN_FOR_WRITE : FX_OPEN_FOR_READ;
            if (fx_file_open(&ctx->media, &ctx->files[i], mutable_name, mode) != FX_SUCCESS)
            {
                return -1;
            }
            if ((static_cast<uint32_t>(flags) &
                 static_cast<uint32_t>(atlas::fs::open_flags::truncate)) != 0U)
            {
                (void)fx_file_truncate(&ctx->files[i], 0U);
            }
            ctx->in_use[i] = true;
            *out_id = i;
            return 0;
        }
    }
    return -1;
}

int fx_close_cb(void* ctx_ptr, uint32_t id) noexcept
{
    auto* ctx = static_cast<filex_adapter_ctx*>(ctx_ptr);
    if (id >= ctx->files.size() || !ctx->in_use[id])
    {
        return -1;
    }
    const UINT r = fx_file_close(&ctx->files[id]);
    ctx->in_use[id] = false;
    return (r == FX_SUCCESS) ? 0 : -1;
}

int fx_read_cb(void* ctx_ptr, uint32_t id, uint8_t* dst, size_t len, size_t* out_n) noexcept
{
    auto* ctx = static_cast<filex_adapter_ctx*>(ctx_ptr);
    ULONG actual = 0;
    const UINT r = fx_file_read(&ctx->files[id], dst, static_cast<ULONG>(len), &actual);
    if (r != FX_SUCCESS && r != FX_END_OF_FILE)
    {
        return -1;
    }
    *out_n = actual;
    return 0;
}

int fx_write_cb(void* ctx_ptr, uint32_t id, const uint8_t* src, size_t len, size_t* out_n) noexcept
{
    auto* ctx = static_cast<filex_adapter_ctx*>(ctx_ptr);
    const UINT r =
        fx_file_write(&ctx->files[id], const_cast<uint8_t*>(src), static_cast<ULONG>(len));
    if (r != FX_SUCCESS)
    {
        return -1;
    }
    *out_n = len;
    return 0;
}

int fx_sync_cb(void* ctx_ptr, uint32_t) noexcept
{
    auto* ctx = static_cast<filex_adapter_ctx*>(ctx_ptr);
    return (fx_media_flush(&ctx->media) == FX_SUCCESS) ? 0 : -1;
}

int fx_unlink_cb(void* ctx_ptr, const char* path) noexcept
{
    auto* ctx = static_cast<filex_adapter_ctx*>(ctx_ptr);
    const char* name = (path[0] == '/') ? (path + 1) : path;
    char mutable_name[64]{};
    std::strncpy(mutable_name, name, sizeof(mutable_name) - 1U);
    return (fx_file_delete(&ctx->media, mutable_name) == FX_SUCCESS) ? 0 : -1;
}

bool test_filex_external_backend()
{
    static std::array<uint8_t, 16384U * 512U> backing{};
    backing.fill(0U);
    atlas::sim::span_ram_block_device ram(backing);
    static std::array<uint8_t, 4096U> media_buf{};

    filex_adapter_ctx ctx{};
    CHAR vol_name[] = "ATLASFX";
    if (fx_media_format(&ctx.media, atlas_filex_driver, &ram, media_buf.data(),
                        static_cast<UINT>(media_buf.size()), vol_name, 1U, 32U, 0U, 16384U, 512U,
                        8U, 1U, 1U) != FX_SUCCESS)
    {
        std::fprintf(stderr, "FAIL: fx_media_format failed\n");
        return false;
    }
    if (fx_media_open(&ctx.media, vol_name, atlas_filex_driver, &ram, media_buf.data(),
                      static_cast<UINT>(media_buf.size())) != FX_SUCCESS)
    {
        std::fprintf(stderr, "FAIL: fx_media_open failed\n");
        return false;
    }

    atlas::adapters::external_fs_ops ops{};
    ops.fs_name = "eclipse-filex-6.5.2";
    ops.mount = fx_mount_cb;
    ops.unmount = fx_unmount_cb;
    ops.open = fx_open_cb;
    ops.close = fx_close_cb;
    ops.read = fx_read_cb;
    ops.write = fx_write_cb;
    ops.sync_file = fx_sync_cb;
    ops.unlink = fx_unlink_cb;

    atlas::adapters::external_fs_backend ext_fx(ops, &ctx);
    atlas::vfs::vfs_instance<2U, 4U, 2U> vfs;
    if (vfs.mount("/fx", ext_fx) != atlas::core::error::ok)
    {
        std::fprintf(stderr, "FAIL: vfs.mount(/fx) failed\n");
        return false;
    }

    const std::string_view payload = "Eclipse FileX v6.5.2 inside Atlas VFS!";
    auto fw = vfs.open("/fx/HELLO.TXT",
                       atlas::fs::open_flags::write | atlas::fs::open_flags::create |
                           atlas::fs::open_flags::truncate);
    if (!fw.has_value())
    {
        std::fprintf(stderr, "FAIL: FileX VFS open write failed\n");
        return false;
    }
    auto nw = vfs.write(fw.value(),
                        std::span<const uint8_t>(
                            reinterpret_cast<const uint8_t*>(payload.data()), payload.size()));
    if (!nw.has_value() || nw.value() != payload.size() ||
        vfs.sync(fw.value()) != atlas::core::error::ok ||
        vfs.close(fw.value()) != atlas::core::error::ok)
    {
        std::fprintf(stderr, "FAIL: FileX VFS write/sync/close failed\n");
        return false;
    }

    auto fr = vfs.open("/fx/HELLO.TXT", atlas::fs::open_flags::read);
    if (!fr.has_value())
    {
        std::fprintf(stderr, "FAIL: FileX VFS open read failed\n");
        return false;
    }
    std::array<uint8_t, 64U> rbuf{};
    auto nr = vfs.read(fr.value(), rbuf);
    (void)vfs.close(fr.value());
    if (!nr.has_value() || nr.value() != payload.size() ||
        std::memcmp(rbuf.data(), payload.data(), payload.size()) != 0)
    {
        std::fprintf(stderr, "FAIL: FileX VFS readback mismatch\n");
        return false;
    }
    if (vfs.unlink("/fx/HELLO.TXT") != atlas::core::error::ok)
    {
        std::fprintf(stderr, "FAIL: FileX VFS unlink failed\n");
        return false;
    }
    (void)fx_media_close(&ctx.media);
    std::printf("[INTEGRATION] PASS: Eclipse FileX v6.5.2 mounted via atlas::adapters::external_fs_backend\n");
    return true;
}

void bench_eclipse_filex()
{
    constexpr uint32_t k_num_files = 32U;
    constexpr size_t k_file_bytes = 4096U;
    constexpr size_t k_logical_write_bytes = k_num_files * k_file_bytes;

    static std::array<uint8_t, 16384U * 512U> backing{};
    backing.fill(0U);
    atlas::sim::span_ram_block_device ram(backing);
    metered_sd_device sd(ram);
    static std::array<uint8_t, 4096U> media_buf{};

    FX_MEDIA media{};
    CHAR vol_name[] = "BENCHFX";
    if (fx_media_format(&media, atlas_filex_driver, &sd, media_buf.data(),
                        static_cast<UINT>(media_buf.size()), vol_name, 1U, 32U, 0U, 16384U, 512U,
                        8U, 1U, 1U) != FX_SUCCESS ||
        fx_media_open(&media, vol_name, atlas_filex_driver, &sd, media_buf.data(),
                      static_cast<UINT>(media_buf.size())) != FX_SUCCESS)
    {
        std::fprintf(stderr, "FAIL: bench_eclipse_filex format/open failed\n");
        std::abort();
    }
    sd.reset_counters();

    std::array<uint8_t, k_file_bytes> wbuf{};
    std::array<uint8_t, k_file_bytes> rbuf{};
    wbuf.fill(0xA5U);

    const auto t0 = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < k_num_files; ++i)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "F%02u.BIN", i);
        FX_FILE fil{};
        if (fx_file_create(&media, name) != FX_SUCCESS ||
            fx_file_open(&media, &fil, name, FX_OPEN_FOR_WRITE) != FX_SUCCESS ||
            fx_file_write(&fil, wbuf.data(), static_cast<ULONG>(wbuf.size())) != FX_SUCCESS ||
            fx_media_flush(&media) != FX_SUCCESS || fx_file_close(&fil) != FX_SUCCESS)
        {
            std::fprintf(stderr, "FAIL: bench_eclipse_filex write/flush/close %s\n", name);
            std::abort();
        }

        ULONG actual = 0;
        if (fx_file_open(&media, &fil, name, FX_OPEN_FOR_READ) != FX_SUCCESS ||
            fx_file_read(&fil, rbuf.data(), static_cast<ULONG>(rbuf.size()), &actual) !=
                FX_SUCCESS ||
            actual != rbuf.size() || rbuf[0] != 0xA5U || fx_file_close(&fil) != FX_SUCCESS)
        {
            std::fprintf(stderr, "FAIL: bench_eclipse_filex readback %s\n", name);
            std::abort();
        }
    }
    (void)fx_media_flush(&media);
    const auto t1 = std::chrono::steady_clock::now();
    (void)fx_media_close(&media);

    const double wall_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double wa = static_cast<double>(sd.write_sectors_total * 512ULL) /
                      static_cast<double>(k_logical_write_bytes);
    std::printf(
        "  %-36s | wall=%6.2f ms | sim_sd=%8.2f ms | rd_sec=%6llu | wr_sec=%6llu | sync=%4llu | WA=%.2fx\n",
        "Eclipse FileX v6.5.2 (4KiB cache)", wall_ms, static_cast<double>(sd.simulated_us()) / 1000.0,
        static_cast<unsigned long long>(sd.read_sectors_total),
        static_cast<unsigned long long>(sd.write_sectors_total),
        static_cast<unsigned long long>(sd.sync_ops), wa);
}

} // namespace

int main()
{
    fx_system_initialize();
    if (!test_filex_external_backend())
    {
        return 1;
    }
    bench_eclipse_filex();
    return 0;
}
