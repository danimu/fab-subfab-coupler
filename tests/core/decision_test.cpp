
#include "decision.h"

#include <gtest/gtest.h>
#include <chrono>
#include <string>

namespace {

using namespace coupler::core;
using namespace std::chrono_literals;

constexpr SteadyTime Now = SteadyTime{} + 1h;
constexpr auto LongAgo = 60s;
constexpr auto HoldTime = 15s;
constexpr auto MarginTime = 3s;

ChamberState
createChamberState()
{
    ChamberState state;
    state.mode = ChamberMode::Idle;
    state.lastGasOffAt = Now - LongAgo;
    return state;
}

ToolView
createToolView()
{
    ToolView view;
    view.feedUp = true;
    view.openJobs = 0;
    view.chambers["PM1"] = createChamberState();
    view.chambers["PM2"] = createChamberState();
    return view;
}

DeviceView
createDeviceView()
{
    DeviceView view;
    view.commanded = Level::Full;
    view.operating = true;
    view.controlVerified = true;
    view.healthy = true;
    return view;
}

Forecast
createForecast()
{
    return {.gap = 0s, .source = GapSource::Unknown};
}

DecisionSettings
createDecisionSettings()
{
    DecisionSettings settings;
    settings.hold = HoldTime;
    settings.margin = MarginTime;
    settings.sleep1 = {2s, 2s};
    settings.sleep2 = {3s, 4s};
    settings.idlePolicy = IdlePolicy::Bounded;
    return settings;
}

SteadyTime
createSteadyTime()
{
    return Now;
}

class DecisionTestFrame : public testing::Test
{
protected:
    void SetUp() override
    {
        tool_ = createToolView();
        device_ = createDeviceView();
        forecast_ = createForecast();
        settings_ = createDecisionSettings();
        now_ = createSteadyTime();
    }

    ToolView& tool() { return tool_; }
    DeviceView& device() { return device_; }
    Forecast& forecast() { return forecast_; }
    DecisionSettings& settings() { return settings_; }
    SteadyTime& now() { return now_; }

    ChamberState& chamber(const std::string& name) { return tool_.chambers.at(name); }

    Decision decideNow() const { return decide(tool_, device_, forecast_, settings_, now_); }

private:
    ToolView tool_;
    DeviceView device_;
    Forecast forecast_;
    DecisionSettings settings_;
    SteadyTime now_;
};

}  // namespace

TEST_F(DecisionTestFrame, FeedNotUp)
{
    // Without tool data, never sleep
    tool().feedUp = false;

    const auto decision = decideNow();

    EXPECT_EQ(Level::Full, decision.level);
    EXPECT_EQ(Reason::FeedNotUp, decision.reason);
}

TEST_F(DecisionTestFrame, ChamberUnknown)
{
    // An unknown chamber state counts as unsafe, not as idle
    tool().chambers.begin()->second.mode = ChamberMode::Unknown;

    const auto decision = decideNow();

    EXPECT_EQ(Level::Full, decision.level);
    EXPECT_EQ(Reason::ChamberUnknown, decision.reason);
}

TEST_F(DecisionTestFrame, GasActive)
{
    // Gas safety outranks everything below it
    tool().chambers.begin()->second.gasOn = true;

    const auto decision = decideNow();

    EXPECT_EQ(Level::Full, decision.level);
    EXPECT_EQ(Reason::GasActive, decision.reason);
}

TEST_F(DecisionTestFrame, ChamberBusy)
{
    // Busy without gas is a distinct reason to be in FULL mode
    auto& chamber = tool().chambers.begin()->second;
    chamber.gasOn = false;
    chamber.mode = ChamberMode::Exchange;

    const auto decision = decideNow();

    EXPECT_EQ(Level::Full, decision.level);
    EXPECT_EQ(Reason::ChamberBusy, decision.reason);
}

TEST_F(DecisionTestFrame, JobOpen)
{
    // The scheduler's own job queue blocks sleep even when chambers look idle
    tool().openJobs = 1;

    const auto decision = decideNow();

    EXPECT_EQ(Level::Full, decision.level);
    EXPECT_EQ(Reason::JobOpen, decision.reason);
}

TEST_F(DecisionTestFrame, HoldNotElapsed)
{
    // The cool-down after gas-off
    tool().chambers.begin()->second.lastGasOffAt = Now - 10s;

    const auto decision = decideNow();

    EXPECT_EQ(Level::Full, decision.level);
    EXPECT_EQ(Reason::HoldNotElapsed, decision.reason);
}

TEST_F(DecisionTestFrame, HoldNotElapsedNoGasOffAtAll)
{
    // The cool-down after gas-off; no gas-off recorded at all
    tool().chambers.begin()->second.lastGasOffAt = std::nullopt;

    const auto decision = decideNow();

    EXPECT_EQ(Level::Full, decision.level);
    EXPECT_EQ(Reason::HoldNotElapsed, decision.reason);
}

TEST_F(DecisionTestFrame, DeviceNotOperating)
{
    device().operating = false;

    const auto decision = decideNow();

    EXPECT_EQ(Level::Full, decision.level);
    EXPECT_EQ(Reason::DeviceNotReady, decision.reason);
}

TEST_F(DecisionTestFrame, DeviceControlNotVerified)
{
    device().controlVerified = false;

    const auto decision = decideNow();

    EXPECT_EQ(Level::Full, decision.level);
    EXPECT_EQ(Reason::DeviceNotReady, decision.reason);
}

TEST_F(DecisionTestFrame, DeviceUnhealthy)
{
    device().healthy = false;

    const auto decision = decideNow();

    EXPECT_EQ(Level::Full, decision.level);
    EXPECT_EQ(Reason::DeviceNotReady, decision.reason);
}

TEST_F(DecisionTestFrame, GapTooShortSourceLeadTime)
{
    // unit ready and tool idle, but gap does not allow sleep1
    forecast().source = GapSource::LeadTime;

    {
        forecast().gap = 7s;

        const auto decision = decideNow();

        EXPECT_EQ(Level::Sleep1, decision.level);
        EXPECT_EQ(Reason::Quiet, decision.reason);
    }

    {
        forecast().gap = 10s;

        const auto decision = decideNow();

        EXPECT_EQ(Level::Sleep2, decision.level);
        EXPECT_EQ(Reason::Quiet, decision.reason);
    }

    {
        forecast().gap = 6s;

        const auto decision = decideNow();

        EXPECT_EQ(Level::Full, decision.level);
        EXPECT_EQ(Reason::GapTooShort, decision.reason);
    }
}

TEST_F(DecisionTestFrame, GapTooShort)
{
    // fall-through, base test case
    const auto decision = decideNow();

    EXPECT_EQ(Level::Full, decision.level);
    EXPECT_EQ(Reason::GapTooShort, decision.reason);
}

TEST_F(DecisionTestFrame, IdleHintDeviceCommand)
{
    forecast().source = GapSource::IdleHint;

    {
        // sleep1 < gap & sleep2 == gap
        forecast().gap = 6s;

        device().commanded = Level::Sleep1;

        const auto decision = decideNow();

        EXPECT_EQ(Level::Sleep1, decision.level);
        EXPECT_EQ(Reason::Quiet, decision.reason);
    }

    {
        // sleep1 < gap & sleep2 == gap
        forecast().gap = 6s;

        device().commanded = Level::Sleep2;

        const auto decision = decideNow();

        EXPECT_EQ(Level::Full, decision.level);
        EXPECT_EQ(Reason::WakeAhead, decision.reason);
    }

    {
        // sleep1 > gap & sleep2 > gap
        forecast().gap = 3s;

        device().commanded = Level::Sleep1;

        const auto decision = decideNow();

        EXPECT_EQ(Level::Full, decision.level);
        EXPECT_EQ(Reason::WakeAhead, decision.reason);
    }

    {
        // sleep1 < gap & sleep2 < gap
        forecast().gap = 8s;

        device().commanded = Level::Full;

        const auto decision = decideNow();

        EXPECT_EQ(Level::Sleep1, decision.level);
        EXPECT_EQ(Reason::Quiet, decision.reason);
    }

    {
        // sleep1 < gap & sleep2 < gap
        forecast().gap = 11s;

        device().commanded = Level::Full;

        const auto decision = decideNow();

        EXPECT_EQ(Level::Sleep2, decision.level);
        EXPECT_EQ(Reason::Quiet, decision.reason);
    }

    {
        // sleep1 > gap & sleep2 > gap
        forecast().gap = 6s;

        device().commanded = Level::Full;

        const auto decision = decideNow();

        EXPECT_EQ(Level::Full, decision.level);
        EXPECT_EQ(Reason::GapTooShort, decision.reason);
    }
}

TEST_F(DecisionTestFrame, RuleOverlap)
{
    device().commanded = Level::Sleep2;

    forecast().source = GapSource::IdleHint;
    forecast().gap = 30s;

    chamber("PM1").mode = ChamberMode::Exchange;

    {
        const auto decision = decideNow();

        EXPECT_EQ(Level::Full, decision.level);
        EXPECT_EQ(Reason::ChamberBusy, decision.reason);
    }

    chamber("PM1").mode = ChamberMode::Unknown;

    {
        const auto decision = decideNow();

        EXPECT_EQ(Level::Full, decision.level);
        EXPECT_EQ(Reason::ChamberUnknown, decision.reason);
    }

    chamber("PM1").mode = ChamberMode::Idle;
    chamber("PM1").gasOn = true;

    {
        const auto decision = decideNow();

        EXPECT_EQ(Level::Full, decision.level);
        EXPECT_EQ(Reason::GasActive, decision.reason);
    }

    chamber("PM1").gasOn = false;
    tool().openJobs = 1;

    {
        const auto decision = decideNow();

        EXPECT_EQ(Level::Full, decision.level);
        EXPECT_EQ(Reason::JobOpen, decision.reason);
    }

    tool().openJobs = 0;
    chamber("PM1").mode = ChamberMode::Exchange;

    {
        const auto decision = decideNow();

        EXPECT_EQ(Level::Full, decision.level);
        EXPECT_EQ(Reason::ChamberBusy, decision.reason);
    }

    chamber("PM1").mode = ChamberMode::Idle;
    chamber("PM1").lastGasOffAt = Now - 1s;

    {
        const auto decision = decideNow();

        EXPECT_EQ(Level::Full, decision.level);
        EXPECT_EQ(Reason::HoldNotElapsed, decision.reason);
    }
}
