// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

// Host coverage for app/fs-cli/fs_cli_suites.cpp (P3-5 test gap): previously
// this file had zero unit test coverage, reachable only on physical target
// hardware, since it was never wired into any host test target. It is
// architecturally ready for host testing (cli_context takes a elysium::fs::volume_ops*
// and print/print_line function pointers), so bind it to the same
// hfs_plus_volume-backed volume_ops used by volume_ops_adapter_test.

#include "fs/file_system.hpp"
#include "fs_cli_stats.hpp"
#include "fs_cli_suites.hpp"
#include "mock_block_device.hpp"

#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

// ── file-local ───────────────────────────────────────────────
namespace
{
const elysium::fs::volume_ops* hfs_ops()
{
    return elysium::fs::backend(elysium::fs::file_system_type::hfs_plus);
}

// Captures every print_line() call so tests can assert on diagnostic text
// (e.g. the P3-4 clamp warning) without a real UART/console.
std::vector<std::string> g_lines;

void capture_print_line(const char* s)
{
    g_lines.emplace_back(s);
}

bool any_line_contains(const char* needle)
{
    for (const auto& l : g_lines)
    {
        if (l.find(needle) != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

std::uint32_t count_lines_starting_with(const char* prefix)
{
    std::uint32_t n = 0;
    const std::size_t plen = std::strlen(prefix);
    for (const auto& l : g_lines)
    {
        if (l.compare(0, plen, prefix) == 0)
        {
            ++n;
        }
    }
    return n;
}

// ── fixture ──────────────────────────────────────────────────
class fs_cli_suites_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        elysium::test::init_mock_disk(k_disk_sectors);
        g_lines.clear();
        ASSERT_NE(hfs_ops(), nullptr);
        ASSERT_EQ(hfs_ops()->bind(&elysium::test::g_mock_block_dev), elysium::fs::k_fs_ok);
        ASSERT_EQ(hfs_ops()->format(), elysium::fs::k_fs_ok);

        elysium::fscli::stats_reset(m_stats);
        m_ctx.ops = hfs_ops();
        m_ctx.counters = &m_stats;
        m_ctx.mounted = false;
        m_ctx.sdio_ok = true;
        m_ctx.card_blocks = k_disk_sectors / 8;
        m_ctx.volume_start = 0;
        m_ctx.volume_sectors = 0;
        m_ctx.print = nullptr;
        m_ctx.print_line = capture_print_line;
    }

    void TearDown() override
    {
        if (hfs_ops() != nullptr)
        {
            const std::int32_t unmounted = hfs_ops()->unmount();
            EXPECT_TRUE(unmounted == elysium::fs::k_fs_ok ||
                        unmounted == elysium::fs::k_fs_err_not_mounted);
        }
    }

    // 16 MiB: comfortably larger than the fixed HFS+ metadata overhead
    // plus a couple of rounds of a few-hundred-KiB hyper transfer.
    static constexpr std::uint32_t k_disk_sectors = 32768;

    elysium::fscli::stats m_stats{};
    elysium::fscli::cli_context m_ctx{};
};
} // namespace

// ── cases ────────────────────────────────────────────────────
TEST_F(fs_cli_suites_test, smoke_succeeds_on_fresh_volume)
{
    EXPECT_TRUE(elysium::fscli::run_smoke(m_ctx));
    EXPECT_TRUE(any_line_contains("MSOS_CASE:fscli:smoke:PASS"));
}

TEST_F(fs_cli_suites_test, hyper_io_round_trips_requested_bytes)
{
    ASSERT_TRUE(elysium::fscli::run_hyper_io(m_ctx, 256));
    EXPECT_GE(m_stats.bytes_wr, 256u * 1024u);
    EXPECT_GE(m_stats.bytes_rd, 256u * 1024u);
    EXPECT_FALSE(any_line_contains("too large"));
}

TEST_F(fs_cli_suites_test, hyper_io_clamps_instead_of_silently_wrapping_on_huge_total_ki_b)
{
    // P3-4: total_ki_b this large makes per_file (total_bytes/4) exceed
    // UINT32_MAX; the fix clamps and prints a diagnostic instead of
    // silently truncating to a wrapped, much-smaller uint32_t value with no
    // signal that the requested throughput target was not honored. The
    // volume is far too small to satisfy a multi-GiB per-file write, so the
    // suite is expected to fail once real I/O starts -- this test only
    // verifies the overflow itself is caught and reported up front.
    EXPECT_FALSE(elysium::fscli::run_hyper_io(m_ctx, 0xFFFFFFFFu));
    EXPECT_TRUE(any_line_contains("too large, clamping"));
}

TEST_F(fs_cli_suites_test, remount_preserves_marker_file)
{
    EXPECT_TRUE(elysium::fscli::run_remount(m_ctx, 1));
    EXPECT_TRUE(any_line_contains("MSOS_CASE:fscli:remount:PASS"));
}

TEST_F(fs_cli_suites_test, soak_runs_exactly_requested_iteration_count)
{
    // P2-4 regression: the loop must perform exactly `iters` rounds (here a
    // small number, since actually reaching UINT32_MAX rounds of real I/O is
    // infeasible in a test) -- the fix (counting 0..iters-1 rather than a
    // 1-based counter compared with `<= iters`) must not introduce an
    // off-by-one for ordinary small values either.
    constexpr std::uint32_t k_iters = 3;
    EXPECT_TRUE(elysium::fscli::run_soak(m_ctx, k_iters));
    EXPECT_EQ(count_lines_starting_with("MSOS_SOAK:iter="), k_iters);
    EXPECT_TRUE(any_line_contains("MSOS_SOAK:iter=1 "));
    EXPECT_TRUE(any_line_contains("MSOS_SOAK:iter=2 "));
    EXPECT_TRUE(any_line_contains("MSOS_SOAK:iter=3 "));
    EXPECT_TRUE(any_line_contains("MSOS_CASE:fscli:soak:PASS"));
}

TEST_F(fs_cli_suites_test, soak_stops_immediately_on_first_failing_round)
{
    // A context that can never mount makes the very first round's
    // ensure_mounted() fail, so the loop must break after exactly one round
    // regardless of the requested iteration count.
    elysium::fscli::cli_context broken = m_ctx;
    broken.ops = nullptr;
    EXPECT_FALSE(elysium::fscli::run_soak(broken, 1000000));
    EXPECT_EQ(count_lines_starting_with("MSOS_SOAK:iter="), 1u)
        << "loop must break after exactly one failing round, not run toward 1000000";
}
