// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file test_fatfs_bench.cpp
/// @brief Real ChaN FatFs R0.16 external_fs_backend integration test + head-to-head
///        performance comparison (atlas::fat vs ChaN FatFs R0.16; atlas::littlefs vs
///        raw upstream LittleFS C API) with equivalent sync() durability guarantees.

#include "fatfs_diskio_bridge.hpp"

#include "atlas/adapters/external_fs_adapter.hpp"
#include "atlas/cache/block_cache.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

extern "C" {
#include "ff.h"
#include "lfs.h"
}

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>

namespace
{

/// Deterministic SD-card latency & I/O counter wrapper over ram_block_device.
/// Accounts for simulated media latency (250 us/read, 800 us/write, 1200 us/sync)
/// and tracks exact sector reads, sector writes, and sync calls for write-amplification analysis.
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

// Concrete ChaN FatFs external_fs_vtable implementation (proves external_fs_backend works with real FatFs)
struct fatfs_adapter_ctx
{
    FATFS fs{};
    std::array<FIL, 4> files{};
    std::array<bool, 4> in_use{};
};

int fatfs_mount(void*, bool) noexcept
{
    return 0;
}

int fatfs_unmount(void*) noexcept
{
    return 0;
}

int fatfs_open(void* ctx_ptr, const char* path, atlas::fs::open_flags flags, uint32_t* out_id) noexcept
{
    auto* ctx = static_cast<fatfs_adapter_ctx*>(ctx_ptr);
    for (uint32_t i = 0; i < ctx->files.size(); ++i)
    {
        if (!ctx->in_use[i])
        {
            BYTE mode = 0;
            if ((static_cast<uint32_t>(flags) & static_cast<uint32_t>(atlas::fs::open_flags::read)) != 0U)
            {
                mode |= FA_READ;
            }
            if ((static_cast<uint32_t>(flags) & static_cast<uint32_t>(atlas::fs::open_flags::write)) != 0U)
            {
                mode |= FA_WRITE;
            }
            if ((static_cast<uint32_t>(flags) & static_cast<uint32_t>(atlas::fs::open_flags::truncate)) != 0U)
            {
                mode |= FA_CREATE_ALWAYS;
            }
            else if ((static_cast<uint32_t>(flags) & static_cast<uint32_t>(atlas::fs::open_flags::create)) != 0U)
            {
                mode |= FA_OPEN_ALWAYS;
            }
            const char* fpath = (path[0] == '/') ? (path + 1) : path;
            if (f_open(&ctx->files[i], fpath, mode) != FR_OK)
            {
                return -1;
            }
            ctx->in_use[i] = true;
            *out_id = i;
            return 0;
        }
    }
    return -1;
}

int fatfs_close(void* ctx_ptr, uint32_t id) noexcept
{
    auto* ctx = static_cast<fatfs_adapter_ctx*>(ctx_ptr);
    if (id >= ctx->files.size() || !ctx->in_use[id])
    {
        return -1;
    }
    const FRESULT fr = f_close(&ctx->files[id]);
    ctx->in_use[id] = false;
    return (fr == FR_OK) ? 0 : -1;
}

int fatfs_read(void* ctx_ptr, uint32_t id, uint8_t* out, size_t len, size_t* out_n) noexcept
{
    auto* ctx = static_cast<fatfs_adapter_ctx*>(ctx_ptr);
    UINT br = 0;
    if (f_read(&ctx->files[id], out, static_cast<UINT>(len), &br) != FR_OK)
    {
        return -1;
    }
    *out_n = br;
    return 0;
}

int fatfs_write(void* ctx_ptr, uint32_t id, const uint8_t* data, size_t len, size_t* out_n) noexcept
{
    auto* ctx = static_cast<fatfs_adapter_ctx*>(ctx_ptr);
    UINT bw = 0;
    if (f_write(&ctx->files[id], data, static_cast<UINT>(len), &bw) != FR_OK)
    {
        return -1;
    }
    *out_n = bw;
    return 0;
}

int fatfs_sync_file(void* ctx_ptr, uint32_t id) noexcept
{
    auto* ctx = static_cast<fatfs_adapter_ctx*>(ctx_ptr);
    return (f_sync(&ctx->files[id]) == FR_OK) ? 0 : -1;
}

int fatfs_unlink(void*, const char* path) noexcept
{
    const char* fpath = (path[0] == '/') ? (path + 1) : path;
    return (f_unlink(fpath) == FR_OK) ? 0 : -1;
}

bool test_fatfs_external_backend()
{
    static atlas::sim::static_ram_block_device<2048U> ram;
    atlas::integrations::set_fatfs_block_device(&ram);

    fatfs_adapter_ctx ctx{};
    std::array<uint8_t, 512U> work{};
    MKFS_PARM opt{FM_FAT, 0, 0, 0, 0};
    if (f_mkfs("", &opt, work.data(), static_cast<UINT>(work.size())) != FR_OK)
    {
        std::fprintf(stderr, "FAIL: f_mkfs failed\n");
        return false;
    }
    if (f_mount(&ctx.fs, "", 1) != FR_OK)
    {
        std::fprintf(stderr, "FAIL: f_mount failed\n");
        return false;
    }

    atlas::adapters::external_fs_ops ops{};
    ops.fs_name = "fatfs-r016";
    ops.mount = fatfs_mount;
    ops.unmount = fatfs_unmount;
    ops.open = fatfs_open;
    ops.close = fatfs_close;
    ops.read = fatfs_read;
    ops.write = fatfs_write;
    ops.sync_file = fatfs_sync_file;
    ops.unlink = fatfs_unlink;

    atlas::adapters::external_fs_backend ext_fatfs(ops, &ctx);
    atlas::vfs::vfs_instance<2U, 4U, 2U> vfs;
    if (vfs.mount("/fatfs", ext_fatfs) != atlas::core::error::ok)
    {
        std::fprintf(stderr, "FAIL: vfs.mount(/fatfs) failed\n");
        return false;
    }

    const std::string_view payload = "ChaN FatFs R0.16 inside Atlas VFS!";
    auto fw = vfs.open("/fatfs/HELLO.TXT",
                       atlas::fs::open_flags::write | atlas::fs::open_flags::create |
                           atlas::fs::open_flags::truncate);
    if (!fw.has_value())
    {
        std::fprintf(stderr, "FAIL: open for write failed\n");
        return false;
    }
    auto nw = vfs.write(fw.value(),
                        std::span<const uint8_t>(
                            reinterpret_cast<const uint8_t*>(payload.data()), payload.size()));
    if (!nw.has_value() || nw.value() != payload.size())
    {
        std::fprintf(stderr, "FAIL: write failed\n");
        return false;
    }
    if (vfs.sync(fw.value()) != atlas::core::error::ok ||
        vfs.close(fw.value()) != atlas::core::error::ok)
    {
        std::fprintf(stderr, "FAIL: sync/close failed\n");
        return false;
    }

    auto fr = vfs.open("/fatfs/HELLO.TXT", atlas::fs::open_flags::read);
    if (!fr.has_value())
    {
        std::fprintf(stderr, "FAIL: open for read failed\n");
        return false;
    }
    std::array<uint8_t, 64U> rbuf{};
    auto nr = vfs.read(fr.value(), rbuf);
    (void)vfs.close(fr.value());
    if (!nr.has_value() || nr.value() != payload.size() ||
        std::memcmp(rbuf.data(), payload.data(), payload.size()) != 0)
    {
        std::fprintf(stderr, "FAIL: readback mismatch\n");
        return false;
    }

    if (vfs.unlink("/fatfs/HELLO.TXT") != atlas::core::error::ok)
    {
        std::fprintf(stderr, "FAIL: unlink failed\n");
        return false;
    }
    f_mount(nullptr, "", 0);
    atlas::integrations::set_fatfs_block_device(nullptr);
    std::printf("[INTEGRATION] PASS: ChaN FatFs R0.16 mounted via atlas::adapters::external_fs_backend\n");
    return true;
}

struct bench_result
{
    const char* name;
    double wall_ms;
    uint64_t sim_us;
    uint64_t read_sectors;
    uint64_t write_sectors;
    uint64_t sync_ops;
    double write_amp;
};

void print_bench(const bench_result& r)
{
    std::printf("  %-36s | wall=%6.2f ms | sim_sd=%8.2f ms | rd_sec=%6llu | wr_sec=%6llu | sync=%4llu | WA=%.2fx\n",
                r.name, r.wall_ms, static_cast<double>(r.sim_us) / 1000.0,
                static_cast<unsigned long long>(r.read_sectors),
                static_cast<unsigned long long>(r.write_sectors),
                static_cast<unsigned long long>(r.sync_ops), r.write_amp);
}

// Equivalent workload: 32 files x 4 KiB write + explicit sync + close + readback (128 KiB logical write)
constexpr uint32_t k_num_files = 32U;
constexpr size_t k_file_bytes = 4096U;
constexpr size_t k_logical_write_bytes = k_num_files * k_file_bytes;

bench_result bench_atlas_fat(bool with_cache)
{
    static std::array<uint8_t, 16384U * 512U> fat_backing{};
    fat_backing.fill(0U);
    atlas::sim::span_ram_block_device ram(fat_backing);
    metered_sd_device sd(ram);
    atlas::cache::cache_config cfg{};
    cfg.policy = atlas::cache::write_policy::write_back;
    atlas::cache::block_cache<32U> cache(sd, cfg);
    atlas::block::block_device& target = with_cache ? static_cast<atlas::block::block_device&>(cache)
                                                    : static_cast<atlas::block::block_device&>(sd);

    atlas::fat::fat_volume vol(target);
    if (vol.format(atlas::partition::destructive_authorization::authorize()) !=
            atlas::core::error::ok ||
        vol.mount() != atlas::core::error::ok)
    {
        std::fprintf(stderr, "FAIL: bench_atlas_fat format/mount failed\n");
        std::abort();
    }
    if (with_cache)
    {
        (void)cache.sync();
    }
    sd.reset_counters();

    std::array<uint8_t, k_file_bytes> wbuf{};
    std::array<uint8_t, k_file_bytes> rbuf{};
    wbuf.fill(0xA5U);

    const auto t0 = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < k_num_files; ++i)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "/F%02u.BIN", i);
        auto fh = vol.open(name, atlas::fs::open_flags::write | atlas::fs::open_flags::create |
                                     atlas::fs::open_flags::truncate);
        if (!fh.has_value())
        {
            std::fprintf(stderr, "FAIL: bench_atlas_fat open write %s\n", name);
            std::abort();
        }
        auto wn = vol.write(fh.value(), wbuf);
        if (!wn.has_value() || wn.value() != wbuf.size() ||
            vol.sync_file(fh.value()) != atlas::core::error::ok ||
            vol.close(fh.value()) != atlas::core::error::ok)
        {
            std::fprintf(stderr, "FAIL: bench_atlas_fat write/sync/close %s\n", name);
            std::abort();
        }

        auto fr = vol.open(name, atlas::fs::open_flags::read);
        if (!fr.has_value())
        {
            std::fprintf(stderr, "FAIL: bench_atlas_fat open read %s\n", name);
            std::abort();
        }
        auto rn = vol.read(fr.value(), rbuf);
        (void)vol.close(fr.value());
        if (!rn.has_value() || rn.value() != rbuf.size() || rbuf[0] != 0xA5U)
        {
            std::fprintf(stderr, "FAIL: bench_atlas_fat readback %s\n", name);
            std::abort();
        }
    }
    (void)vol.sync_volume();
    if (with_cache)
    {
        (void)cache.sync();
    }
    const auto t1 = std::chrono::steady_clock::now();

    const double wall_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double wa = static_cast<double>(sd.write_sectors_total * 512ULL) /
                      static_cast<double>(k_logical_write_bytes);
    return bench_result{with_cache ? "atlas::fat + block_cache<32> (WB)" : "atlas::fat (direct)",
                        wall_ms, sd.simulated_us(), sd.read_sectors_total, sd.write_sectors_total,
                        sd.sync_ops, wa};
}

bench_result bench_chan_fatfs()
{
    static std::array<uint8_t, 16384U * 512U> fat_backing{};
    fat_backing.fill(0U);
    atlas::sim::span_ram_block_device ram(fat_backing);
    metered_sd_device sd(ram);
    atlas::integrations::set_fatfs_block_device(&sd);

    FATFS fs{};
    std::array<uint8_t, 512U> work{};
    MKFS_PARM opt{FM_FAT, 0, 0, 0, 0};
    if (f_mkfs("", &opt, work.data(), static_cast<UINT>(work.size())) != FR_OK ||
        f_mount(&fs, "", 1) != FR_OK)
    {
        std::fprintf(stderr, "FAIL: bench_chan_fatfs mkfs/mount failed\n");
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
        FIL fil{};
        UINT bw = 0;
        if (f_open(&fil, name, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK ||
            f_write(&fil, wbuf.data(), static_cast<UINT>(wbuf.size()), &bw) != FR_OK ||
            bw != wbuf.size() || f_sync(&fil) != FR_OK || f_close(&fil) != FR_OK)
        {
            std::fprintf(stderr, "FAIL: bench_chan_fatfs write/sync/close %s\n", name);
            std::abort();
        }

        UINT br = 0;
        if (f_open(&fil, name, FA_READ) != FR_OK ||
            f_read(&fil, rbuf.data(), static_cast<UINT>(rbuf.size()), &br) != FR_OK ||
            br != rbuf.size() || rbuf[0] != 0xA5U || f_close(&fil) != FR_OK)
        {
            std::fprintf(stderr, "FAIL: bench_chan_fatfs readback %s\n", name);
            std::abort();
        }
    }
    (void)sd.sync();
    const auto t1 = std::chrono::steady_clock::now();

    f_mount(nullptr, "", 0);
    atlas::integrations::set_fatfs_block_device(nullptr);

    const double wall_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double wa = static_cast<double>(sd.write_sectors_total * 512ULL) /
                      static_cast<double>(k_logical_write_bytes);
    return bench_result{"ChaN FatFs R0.16 (direct)", wall_ms, sd.simulated_us(),
                        sd.read_sectors_total, sd.write_sectors_total, sd.sync_ops, wa};
}

// Raw upstream LittleFS C callbacks over metered_sd_device
int raw_lfs_read(const struct lfs_config* c, lfs_block_t block, lfs_off_t off, void* buffer,
                 lfs_size_t size)
{
    auto* dev = static_cast<metered_sd_device*>(c->context);
    const uint64_t lba = static_cast<uint64_t>(block) * 8ULL + (off / 512ULL);
    const uint32_t cnt = static_cast<uint32_t>(size / 512U);
    return (dev->read_sectors(lba, cnt, std::span<uint8_t>(static_cast<uint8_t*>(buffer), size)) ==
            atlas::core::error::ok)
               ? 0
               : LFS_ERR_IO;
}

int raw_lfs_prog(const struct lfs_config* c, lfs_block_t block, lfs_off_t off, const void* buffer,
                 lfs_size_t size)
{
    auto* dev = static_cast<metered_sd_device*>(c->context);
    const uint64_t lba = static_cast<uint64_t>(block) * 8ULL + (off / 512ULL);
    const uint32_t cnt = static_cast<uint32_t>(size / 512U);
    return (dev->write_sectors(
                lba, cnt, std::span<const uint8_t>(static_cast<const uint8_t*>(buffer), size)) ==
            atlas::core::error::ok)
               ? 0
               : LFS_ERR_IO;
}

int raw_lfs_erase(const struct lfs_config*, lfs_block_t)
{
    return 0;
}

int raw_lfs_sync(const struct lfs_config* c)
{
    auto* dev = static_cast<metered_sd_device*>(c->context);
    return (dev->sync() == atlas::core::error::ok) ? 0 : LFS_ERR_IO;
}

bench_result bench_atlas_littlefs()
{
    static atlas::sim::static_ram_block_device<1024U> ram;
    metered_sd_device sd(ram);
    atlas::littlefs::littlefs_volume vol(sd);
    (void)vol.format(atlas::partition::destructive_authorization::authorize());
    (void)vol.mount();
    sd.reset_counters();

    std::array<uint8_t, k_file_bytes> wbuf{};
    std::array<uint8_t, k_file_bytes> rbuf{};
    wbuf.fill(0x5AU);

    const auto t0 = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < k_num_files; ++i)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "/L%02u.BIN", i);
        auto fh = vol.open(name, atlas::fs::open_flags::write | atlas::fs::open_flags::create |
                                     atlas::fs::open_flags::truncate);
        (void)vol.write(fh.value(), wbuf);
        (void)vol.sync_file(fh.value());
        (void)vol.close(fh.value());

        auto fr = vol.open(name, atlas::fs::open_flags::read);
        (void)vol.read(fr.value(), rbuf);
        (void)vol.close(fr.value());
    }
    (void)vol.sync_volume();
    const auto t1 = std::chrono::steady_clock::now();

    const double wall_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double wa = static_cast<double>(sd.write_sectors_total * 512ULL) /
                      static_cast<double>(k_logical_write_bytes);
    return bench_result{"atlas::littlefs (direct)", wall_ms, sd.simulated_us(),
                        sd.read_sectors_total, sd.write_sectors_total, sd.sync_ops, wa};
}

bench_result bench_upstream_littlefs()
{
    static atlas::sim::static_ram_block_device<1024U> ram;
    metered_sd_device sd(ram);

    std::array<uint8_t, 512U> read_buf{};
    std::array<uint8_t, 512U> prog_buf{};
    std::array<uint8_t, 64U> lookahead_buf{};
    std::array<uint8_t, 512U> file_buf{};

    lfs_config cfg{};
    cfg.context = &sd;
    cfg.read = raw_lfs_read;
    cfg.prog = raw_lfs_prog;
    cfg.erase = raw_lfs_erase;
    cfg.sync = raw_lfs_sync;
    cfg.read_size = 512U;
    cfg.prog_size = 512U;
    cfg.block_size = 4096U;
    cfg.block_count = 1024U / 8U;
    cfg.cache_size = 512U;
    cfg.lookahead_size = 64U;
    cfg.block_cycles = 500;
    cfg.read_buffer = read_buf.data();
    cfg.prog_buffer = prog_buf.data();
    cfg.lookahead_buffer = lookahead_buf.data();

    lfs_t lfs{};
    (void)lfs_format(&lfs, &cfg);
    (void)lfs_mount(&lfs, &cfg);
    sd.reset_counters();

    std::array<uint8_t, k_file_bytes> wbuf{};
    std::array<uint8_t, k_file_bytes> rbuf{};
    wbuf.fill(0x5AU);

    lfs_file_config fcfg{};
    fcfg.buffer = file_buf.data();

    const auto t0 = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < k_num_files; ++i)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "/L%02u.BIN", i);
        lfs_file_t f{};
        (void)lfs_file_opencfg(&lfs, &f, name, LFS_O_WRONLY | LFS_O_CREAT | LFS_O_TRUNC, &fcfg);
        (void)lfs_file_write(&lfs, &f, wbuf.data(), static_cast<lfs_size_t>(wbuf.size()));
        (void)lfs_file_sync(&lfs, &f);
        (void)lfs_file_close(&lfs, &f);

        (void)lfs_file_opencfg(&lfs, &f, name, LFS_O_RDONLY, &fcfg);
        (void)lfs_file_read(&lfs, &f, rbuf.data(), static_cast<lfs_size_t>(rbuf.size()));
        (void)lfs_file_close(&lfs, &f);
    }
    (void)sd.sync();
    const auto t1 = std::chrono::steady_clock::now();

    (void)lfs_unmount(&lfs);
    const double wall_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double wa = static_cast<double>(sd.write_sectors_total * 512ULL) /
                      static_cast<double>(k_logical_write_bytes);
    return bench_result{"Upstream LittleFS C API (direct)", wall_ms, sd.simulated_us(),
                        sd.read_sectors_total, sd.write_sectors_total, sd.sync_ops, wa};
}

} // namespace

int main()
{
    if (!test_fatfs_external_backend())
    {
        return 1;
    }

    std::printf("\n=== Head-to-Head Benchmark (32 x 4 KiB write+sync+close+readback = 128 KiB) ===\n");
    print_bench(bench_atlas_fat(false));
    print_bench(bench_atlas_fat(true));
    print_bench(bench_chan_fatfs());
    print_bench(bench_atlas_littlefs());
    print_bench(bench_upstream_littlefs());
    return 0;
}
