#include <gtest/gtest.h>

#include "fs/PowerCut.h"
#include "hal/Sdio.h"

#include <array>
#include <cstdint>

namespace
{
    bool g_resetFired = false;

    void fakeReset()
    {
        g_resetFired = true;
    }
}  // namespace

class PowerCutTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        g_resetFired = false;
        ASSERT_EQ(hal::sdioInit(), hal::SdioError::Ok);
        fs::powerCutBind(47);
        fs::powerCutSetResetFn(fakeReset);
    }
};

TEST_F(PowerCutTest, ArmWriteAndReadRoundTrip)
{
    ASSERT_EQ(fs::powerCutArm(4096, 0x5A, 512), 0);
    EXPECT_TRUE(fs::powerCutIsArmed());
    EXPECT_EQ(fs::powerCutMarkerBlock(), 47u);

    fs::PowerCutMarker m{};
    ASSERT_EQ(fs::powerCutReadMarker(m), 0);
    EXPECT_EQ(m.magic, fs::kPowerCutMagic);
    EXPECT_EQ(m.state, static_cast<std::uint32_t>(fs::PowerCutState::Armed));
    EXPECT_EQ(m.nbytes, 4096u);
    EXPECT_EQ(m.pattern, 0x5Au);
    EXPECT_EQ(m.bytesBeforeReset, 512u);
}

TEST_F(PowerCutTest, ResetFiresAfterThresholdAndMarksInFlight)
{
    ASSERT_EQ(fs::powerCutArm(4096, 0x5A, 512), 0);
    fs::powerCutNoteWritten(256);
    EXPECT_FALSE(fs::powerCutShouldReset());
    fs::powerCutResetIfNeeded();
    EXPECT_FALSE(g_resetFired);

    fs::powerCutNoteWritten(256);
    EXPECT_TRUE(fs::powerCutShouldReset());
    fs::powerCutResetIfNeeded();
    EXPECT_TRUE(g_resetFired);

    fs::PowerCutMarker m{};
    ASSERT_EQ(fs::powerCutReadMarker(m), 0);
    EXPECT_EQ(m.state, static_cast<std::uint32_t>(fs::PowerCutState::InFlight));
    EXPECT_TRUE(fs::powerCutNeedsEvaluation());
}

TEST_F(PowerCutTest, EvaluatePassWhenMountedAndConsistent)
{
    ASSERT_EQ(fs::powerCutArm(512, 0x5A, 512), 0);
    fs::powerCutNoteWritten(512);
    fs::powerCutResetIfNeeded();

    bool pass = false;
    ASSERT_EQ(fs::powerCutEvaluate(true, true, &pass), 0);
    EXPECT_TRUE(pass);
    EXPECT_FALSE(fs::powerCutNeedsEvaluation());
}

TEST_F(PowerCutTest, EvaluateFailWhenMountFailed)
{
    ASSERT_EQ(fs::powerCutArm(512, 0x5A, 512), 0);
    fs::powerCutNoteWritten(512);
    fs::powerCutResetIfNeeded();

    bool pass = true;
    ASSERT_EQ(fs::powerCutEvaluate(false, true, &pass), 0);
    EXPECT_FALSE(pass);
}

TEST_F(PowerCutTest, FileConsistency)
{
    std::array<std::uint8_t, 8> ok{};
    ok.fill(0x5A);
    EXPECT_TRUE(fs::powerCutFileIsConsistent(ok.data(), 8, 0x5A));
    EXPECT_TRUE(fs::powerCutFileIsConsistent(nullptr, 0, 0x5A));
    ok[3] = 0x00;
    EXPECT_FALSE(fs::powerCutFileIsConsistent(ok.data(), 8, 0x5A));
}
