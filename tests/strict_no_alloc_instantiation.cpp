// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file strict_no_alloc_instantiation.cpp
/// @brief Instantiates every header-only Strict Atlas template into a static archive checked
///        by `tools/check_no_alloc.py` (zero malloc/free/operator new/delete/exceptions/RTTI).

#include "atlas/adapters/external_fs_adapter.hpp"
#include "atlas/adapters/zephyr_vfs_adapter.hpp"
#include "atlas/api/profile.hpp"
#include "atlas/block/async_transfer_machine.hpp"
#include "atlas/cache/block_cache.hpp"
#include "atlas/compat/bounded_heap.hpp"
#include "atlas/filesystem.hpp"
#include "atlas/observability/metrics.hpp"
#include "atlas/posix/fd_table.hpp"
#include "atlas/scheduler/request_scheduler.hpp"
#include "atlas/sim/fault_block_device.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/page_cache.hpp"
#include "atlas/vfs/stream_writer.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <cstdint>

namespace atlas::verification
{

int verify_strict_templates_zero_alloc(fs::filesystem_backend& backend,
                                       block::block_device& raw_dev) noexcept
{
    observability::storage_metrics metrics{};
    observability::instrumented_block_device inst_dev(raw_dev, metrics);
    cache::block_cache<4U> cached(inst_dev);
    sim::fault_block_device<4U> fault(cached);

    std::array<uint8_t, 512> sec{};
    (void)fault.read_sectors(0U, 1U, sec);
    (void)fault.write_sectors(0U, 1U, sec);
    (void)fault.sync();

    vfs::vfs_page_cache<4U, 512U> pcache(vfs::cache_policy::write_back);
    vfs::vfs_instance<2U, 4U, 2U> vfs(nullptr, &metrics);
    if (vfs.mount("/", backend, vfs::mount_options{.page_cache = &pcache}) != core::error::ok)
    {
        return -1;
    }

    // Exercise Strict atlas::filesystem facade
    filesystem::context ctx(vfs);
    filesystem::error_code ec{};
    (void)ctx.status(filesystem::path("/test.bin"), ec);
    (void)ctx.create_directory(filesystem::path("/dir"), ec);

    // Exercise bounded POSIX fd_table
    posix::fd_table<decltype(vfs), 4U> fdt(vfs);
    int perr = 0;
    const int fd = fdt.open("/test.bin", posix::k_o_rdonly, perr);
    if (fd >= 0)
    {
        (void)fdt.close(fd, perr);
    }

    // Exercise bounded request_scheduler & sequential_stream_writer
    scheduler::request_scheduler<decltype(vfs), 4U, 64U> sched(vfs);
    auto h = vfs.open("/test.bin", fs::open_flags::read | fs::open_flags::write);
    if (h.has_value())
    {
        vfs::sequential_stream_writer<decltype(vfs), 2U, 256U> sw(vfs, h.value());
        auto lease = sw.acquire_lease();
        if (lease.has_value())
        {
            (void)sw.commit_lease(lease.value(), 16U);
            (void)sw.flush_and_sync();
        }
        auto rid = sched.submit_sync(h.value());
        if (rid.has_value())
        {
            while (sched.step_one())
            {
            }
            (void)sched.poll(rid.value());
        }
        (void)vfs.close(h.value());
    }

    // Exercise bounded_heap (deterministic fixed-pool allocator with zero OS heap calls)
    std::array<uint8_t, 256> heap_buf{};
    compat::bounded_heap heap(heap_buf);
    void* p = heap.allocate(32U);
    if (p != nullptr)
    {
        heap.deallocate(p);
    }

    // Exercise Zephyr VFS driver & external FS backend vtable
    adapters::zephyr_vfs_driver zdrv(compat::make_vfs_bridge(vfs));
    (void)zdrv.z_mkdir("/z");

    adapters::external_fs_ops ops{};
    adapters::external_fs_backend ext(ops, nullptr);
    (void)ext.capabilities();

    block::async_block_transfer async_xfer;
    (void)async_xfer.poll();

    (void)vfs.unmount("/", true);
    return 0;
}

} // namespace atlas::verification
