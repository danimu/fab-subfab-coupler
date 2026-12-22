
#pragma once

#include "forecast.h"
#include "tool_state.h"

#include <chrono>

namespace coupler::core {

enum class Level { Full, Sleep1, Sleep2 };

enum class Reason {
    FeedNotUp,
    ChamberUnknown,
    GasActive,
    ChamberBusy,
    JobOpen,
    HoldNotElapsed,
    DeviceNotReady,
    GapTooShort,
    WakeAhead,
    Quiet
};

struct Decision
{
    Level level = Level::Full;
    Reason reason = Reason::FeedNotUp;
};

struct DeviceView
{
    Level commanded = Level::Full;
    bool operating = false;
    bool controlVerified = false;
    bool healthy = false;
};

enum class IdlePolicy {
    Bounded,  // sleep only as deep as the known gap allows: no throughput loss
    Deep      // without a trusted hint, sleep at SLEEP1 after the hold, whatever the lead time
};

struct LevelTiming
{
    std::chrono::milliseconds rampDown{};
    std::chrono::milliseconds recovery{};
};

struct DecisionSettings
{
    std::chrono::milliseconds hold{};
    std::chrono::milliseconds margin{};
    LevelTiming sleep1;
    LevelTiming sleep2;
    IdlePolicy idlePolicy = IdlePolicy::Bounded;
};

Decision
decide(const ToolView& tool,
       const DeviceView& device,
       const Forecast& forecast,
       const DecisionSettings& settings,
       SteadyTime now);

const char*
name(Level level);
const char*
name(Reason reason);

}  // namespace coupler::core
