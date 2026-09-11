// Host coverage for app/fs-cli/FsCliSuites.cpp (P3-5 test gap): previously
// this file had zero unit test coverage, reachable only on physical target
// hardware, since it was never wired into any host test target. It is
// architecturally ready for host testing (CliContext takes a fs::VolumeOps*
// and print/printLine function pointers), so bind it to the same
// HfsPlusVolume-backed VolumeOps used by VolumeOpsAdapterTest.

#include "FsCliSuites.h"
#include "FsCliStats.h"
#include "MockBlockDevice.h"
#include "fs/FileSystem.h"

#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

namespace
{
    const fs::VolumeOps *hfsOps()
    {
        return fs::backend(fs::FileSystemType::HfsPlus);
    }

    // Captures every printLine() call so tests can assert on diagnostic text
    // (e.g. the P3-4 clamp warning) without a real UART/console.
    std::vector<std::string> g_lines;

    void capturePrintLine(const char *s)
    {
        g_lines.emplace_back(s);
    }

    bool anyLineContains(const char *needle)
    {
        for (const auto &l : g_lines)
        {
            if (l.find(needle) != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }

    std::uint32_t countLinesStartingWith(const char *prefix)
    {
        std::uint32_t n = 0;
        const std::size_t plen = std::strlen(prefix);
        for (const auto &l : g_lines)
        {
            if (l.compare(0, plen, prefix) == 0)
            {
                ++n;
            }
        }
        return n;
    }

    class FsCliSuitesTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            test::initMockDisk(kDiskSectors);
            g_lines.clear();
            ASSERT_NE(hfsOps(), nullptr);
            ASSERT_EQ(hfsOps()->bind(&test::g_mockBlockDev), fs::kFsOk);
            ASSERT_EQ(hfsOps()->format(), fs::kFsOk);

            fscli::statsReset(m_stats);
            m_ctx.ops = hfsOps();
            m_ctx.stats = &m_stats;
            m_ctx.mounted = false;
            m_ctx.sdioOk = true;
            m_ctx.cardBlocks = kDiskSectors / 8;
            m_ctx.volumeStart = 0;
            m_ctx.volumeSectors = 0;
            m_ctx.print = nullptr;
            m_ctx.printLine = capturePrintLine;
        }

        void TearDown() override
        {
            if (hfsOps() != nullptr)
            {
                (void)hfsOps()->unmount();
            }
        }

        // 16 MiB: comfortably larger than the fixed HFS+ metadata overhead
        // plus a couple of rounds of a few-hundred-KiB hyper transfer.
        static constexpr std::uint32_t kDiskSectors = 32768;

        fscli::Stats m_stats{};
        fscli::CliContext m_ctx{};
    };
}  // namespace

TEST_F(FsCliSuitesTest, SmokeSucceedsOnFreshVolume)
{
    EXPECT_TRUE(fscli::runSmoke(m_ctx));
    EXPECT_TRUE(anyLineContains("MSOS_CASE:fscli:smoke:PASS"));
}

TEST_F(FsCliSuitesTest, HyperIoRoundTripsRequestedBytes)
{
    ASSERT_TRUE(fscli::runHyperIo(m_ctx, 256));
    EXPECT_GE(m_stats.bytesWr, 256u * 1024u);
    EXPECT_GE(m_stats.bytesRd, 256u * 1024u);
    EXPECT_FALSE(anyLineContains("too large"));
}

TEST_F(FsCliSuitesTest, HyperIoClampsInsteadOfSilentlyWrappingOnHugeTotalKiB)
{
    // P3-4: totalKiB this large makes perFile (totalBytes/4) exceed
    // UINT32_MAX; the fix clamps and prints a diagnostic instead of
    // silently truncating to a wrapped, much-smaller uint32_t value with no
    // signal that the requested throughput target was not honored. The
    // volume is far too small to satisfy a multi-GiB per-file write, so the
    // suite is expected to fail once real I/O starts -- this test only
    // verifies the overflow itself is caught and reported up front.
    (void)fscli::runHyperIo(m_ctx, 0xFFFFFFFFu);
    EXPECT_TRUE(anyLineContains("too large, clamping"));
}

TEST_F(FsCliSuitesTest, RemountPreservesMarkerFile)
{
    EXPECT_TRUE(fscli::runRemount(m_ctx, 1));
    EXPECT_TRUE(anyLineContains("MSOS_CASE:fscli:remount:PASS"));
}

TEST_F(FsCliSuitesTest, SoakRunsExactlyRequestedIterationCount)
{
    // P2-4 regression: the loop must perform exactly `iters` rounds (here a
    // small number, since actually reaching UINT32_MAX rounds of real I/O is
    // infeasible in a test) -- the fix (counting 0..iters-1 rather than a
    // 1-based counter compared with `<= iters`) must not introduce an
    // off-by-one for ordinary small values either.
    constexpr std::uint32_t kIters = 3;
    EXPECT_TRUE(fscli::runSoak(m_ctx, kIters));
    EXPECT_EQ(countLinesStartingWith("MSOS_SOAK:iter="), kIters);
    EXPECT_TRUE(anyLineContains("MSOS_SOAK:iter=1 "));
    EXPECT_TRUE(anyLineContains("MSOS_SOAK:iter=2 "));
    EXPECT_TRUE(anyLineContains("MSOS_SOAK:iter=3 "));
    EXPECT_TRUE(anyLineContains("MSOS_CASE:fscli:soak:PASS"));
}

TEST_F(FsCliSuitesTest, SoakStopsImmediatelyOnFirstFailingRound)
{
    // A context that can never mount makes the very first round's
    // ensureMounted() fail, so the loop must break after exactly one round
    // regardless of the requested iteration count.
    fscli::CliContext broken = m_ctx;
    broken.ops = nullptr;
    EXPECT_FALSE(fscli::runSoak(broken, 1000000));
    EXPECT_EQ(countLinesStartingWith("MSOS_SOAK:iter="), 1u)
        << "loop must break after exactly one failing round, not run toward 1000000";
}
