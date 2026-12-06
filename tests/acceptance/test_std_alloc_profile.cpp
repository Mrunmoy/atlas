// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file test_std_alloc_profile.cpp
/// @brief Standalone Standard-profile runtime allocation profiler.
///
/// Overrides global `operator new` / `operator delete` with `atlas::compat::bounded_heap`
/// to measure actual C++ standard-library (`std::ofstream`, `std::ifstream`, `std::filesystem`,
/// `std::string`, `std::vector`) peak live memory, allocation counts, fragmentation under
/// mixed-size churn, and clean `std::bad_alloc` exhaustion + recovery behavior.

#include "atlas/compat/bounded_heap.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <new>
#include <span>
#include <string>
#include <vector>

namespace
{

constexpr size_t k_arena_bytes = 256U * 1024U; // 256 KiB bounded Standard-profile heap
alignas(16) uint8_t g_arena_storage[k_arena_bytes];
atlas::compat::bounded_heap& heap_instance() noexcept
{
    static atlas::compat::bounded_heap instance(std::span<uint8_t>(g_arena_storage, k_arena_bytes));
    return instance;
}

std::atomic<bool> g_profiling_active{false};
std::atomic<uint64_t> g_alloc_calls{0};
std::atomic<uint64_t> g_free_calls{0};

bool in_arena(const void* ptr) noexcept
{
    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    const auto lo = reinterpret_cast<uintptr_t>(g_arena_storage);
    const auto hi = lo + k_arena_bytes;
    return addr >= lo && addr < hi;
}

} // namespace

void* operator new(size_t size)
{
    if (g_profiling_active.load(std::memory_order_acquire))
    {
        void* p = heap_instance().allocate(size == 0U ? 1U : size);
        if (p == nullptr)
        {
            throw std::bad_alloc();
        }
        g_alloc_calls.fetch_add(1U, std::memory_order_relaxed);
        return p;
    }
    void* p = std::malloc(size == 0U ? 1U : size);
    if (p == nullptr)
    {
        throw std::bad_alloc();
    }
    return p;
}

void* operator new(size_t size, const std::nothrow_t&) noexcept
{
    if (g_profiling_active.load(std::memory_order_acquire))
    {
        void* p = heap_instance().allocate(size == 0U ? 1U : size);
        if (p != nullptr)
        {
            g_alloc_calls.fetch_add(1U, std::memory_order_relaxed);
        }
        return p;
    }
    return std::malloc(size == 0U ? 1U : size);
}

void operator delete(void* ptr) noexcept
{
    if (ptr == nullptr)
    {
        return;
    }
    if (in_arena(ptr))
    {
        heap_instance().deallocate(ptr);
        g_free_calls.fetch_add(1U, std::memory_order_relaxed);
        return;
    }
    std::free(ptr);
}

void operator delete(void* ptr, size_t) noexcept
{
    ::operator delete(ptr);
}

int main()
{
    auto& heap = heap_instance();
    std::printf("=== Atlas Standard-Profile Runtime Allocation Profiler ===\n");
    std::printf("Bounded heap usable capacity: %zu bytes\n", heap.stats().total_bytes);

    const std::filesystem::path root = "/tmp/atlas_std_alloc_profile_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    // Phase 1: Measure real std::filesystem + std::ofstream + std::ifstream workload
    g_profiling_active.store(true, std::memory_order_release);
    const size_t before_used = heap.stats().used_bytes;

    {
        std::filesystem::create_directories(root / "nested" / "dir", ec);
        if (ec)
        {
            g_profiling_active.store(false, std::memory_order_release);
            std::fprintf(stderr, "FAIL: create_directories\n");
            return 1;
        }

        const std::filesystem::path fpath = root / "nested" / "dir" / "telemetry.dat";
        {
            std::ofstream ofs(fpath, std::ios::binary | std::ios::trunc);
            if (!ofs)
            {
                g_profiling_active.store(false, std::memory_order_release);
                std::fprintf(stderr, "FAIL: ofstream open\n");
                return 1;
            }
            const std::string line(256U, 'A');
            for (int i = 0; i < 64; ++i)
            {
                ofs.write(line.data(), static_cast<std::streamsize>(line.size()));
            }
            ofs.flush();
        }

        const auto fsize = std::filesystem::file_size(fpath, ec);
        if (ec || fsize != 64U * 256U)
        {
            g_profiling_active.store(false, std::memory_order_release);
            std::fprintf(stderr, "FAIL: file_size mismatch\n");
            return 1;
        }

        {
            std::ifstream ifs(fpath, std::ios::binary);
            std::vector<char> buf(fsize);
            ifs.read(buf.data(), static_cast<std::streamsize>(buf.size()));
            if (static_cast<size_t>(ifs.gcount()) != fsize)
            {
                g_profiling_active.store(false, std::memory_order_release);
                std::fprintf(stderr, "FAIL: ifstream read\n");
                return 1;
            }
        }

        size_t entry_count = 0;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec))
        {
            (void)entry.path();
            ++entry_count;
        }
        if (ec || entry_count < 3U)
        {
            g_profiling_active.store(false, std::memory_order_release);
            std::fprintf(stderr, "FAIL: recursive_directory_iterator\n");
            return 1;
        }
    }

    const auto stats_p1 = heap.stats();
    const uint64_t std_allocs = g_alloc_calls.load();
    const uint64_t std_frees = g_free_calls.load();

    // Phase 2: Mixed-size checkerboard fragmentation churn & coalescing verification
    std::vector<void*> ptrs;
    ptrs.reserve(128U);
    for (size_t i = 0; i < 128U; ++i)
    {
        const size_t sz = (i % 2U == 0U) ? 96U : 1024U;
        void* p = ::operator new(sz, std::nothrow);
        if (p != nullptr)
        {
            ptrs.push_back(p);
        }
    }
    const size_t mid_churn_used = heap.stats().used_bytes;
    for (size_t i = 0; i < ptrs.size(); i += 2U)
    {
        ::operator delete(ptrs[i]);
        ptrs[i] = nullptr;
    }
    const size_t fragmented_used = heap.stats().used_bytes;
    void* large_probe = ::operator new(64U * 1024U, std::nothrow);
    const bool large_under_frag_ok = (large_probe != nullptr);
    if (large_probe != nullptr)
    {
        ::operator delete(large_probe);
    }
    for (void* p : ptrs)
    {
        if (p != nullptr)
        {
            ::operator delete(p);
        }
    }
    ptrs.clear();
    ptrs.shrink_to_fit();
    const size_t after_coalesce_used = heap.stats().used_bytes;

    // Phase 3: Deliberate exhaustion & std::bad_alloc recovery
    bool caught_bad_alloc = false;
    std::vector<std::vector<uint8_t>> balloons;
    try
    {
        for (int i = 0; i < 128; ++i)
        {
            balloons.emplace_back(8192U, 0x5AU);
        }
    }
    catch (const std::bad_alloc&)
    {
        caught_bad_alloc = true;
    }
    const auto stats_p3 = heap.stats();
    balloons.clear();
    balloons.shrink_to_fit();
    const size_t after_recovery_used = heap.stats().used_bytes;

    void* post_recovery = ::operator new(128U * 1024U, std::nothrow);
    const bool recovery_ok = (post_recovery != nullptr);
    if (post_recovery != nullptr)
    {
        ::operator delete(post_recovery);
    }

    g_profiling_active.store(false, std::memory_order_release);
    std::filesystem::remove_all(root, ec);

    std::printf("Phase 1 (std::filesystem + std::fstream + recursive_directory_iterator):\n");
    std::printf("  before_used_bytes:       %zu\n", before_used);
    std::printf("  peak_live_bytes:         %zu\n", stats_p1.high_water_bytes);
    std::printf("  after_scope_live_bytes:  %zu\n", stats_p1.used_bytes);
    std::printf("  total_allocs / frees:    %llu / %llu\n",
                static_cast<unsigned long long>(std_allocs),
                static_cast<unsigned long long>(std_frees));
    std::printf("Phase 2 (Checkerboard Fragmentation & Coalescing):\n");
    std::printf("  mid_churn_used_bytes:    %zu\n", mid_churn_used);
    std::printf("  fragmented_used_bytes:   %zu\n", fragmented_used);
    std::printf("  64KiB_under_frag_ok:     %s\n", large_under_frag_ok ? "yes" : "no");
    std::printf("  after_coalesce_bytes:    %zu\n", after_coalesce_used);
    std::printf("Phase 3 (Exhaustion & std::bad_alloc Recovery):\n");
    std::printf("  caught_std_bad_alloc:    %s\n", caught_bad_alloc ? "yes" : "no");
    std::printf("  peak_exhaustion_bytes:   %zu\n", stats_p3.high_water_bytes);
    std::printf("  failed_alloc_count:      %zu\n", stats_p3.failed_allocations);
    std::printf("  after_recovery_bytes:    %zu\n", after_recovery_used);
    std::printf("  128KiB_post_recovery_ok: %s\n", recovery_ok ? "yes" : "no");

    if (stats_p1.used_bytes != 0U || !large_under_frag_ok || after_coalesce_used != 0U ||
        !caught_bad_alloc || after_recovery_used != 0U || !recovery_ok)
    {
        std::fprintf(stderr, "FAIL: Standard-profile allocation profiler invariant failed\n");
        return 1;
    }

    std::printf("PASS: Standard-profile runtime allocation profiler verified!\n");
    return 0;
}
