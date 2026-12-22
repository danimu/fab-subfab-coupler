
#include "decision.h"

namespace coupler::core {

namespace {

Level
deepestFitting(const std::chrono::milliseconds gap, const DecisionSettings& settings)
{
    for (const Level level : {Level::Sleep2, Level::Sleep1}) {
        const auto& timing = (level == Level::Sleep2) ? settings.sleep2 : settings.sleep1;
        if (timing.rampDown + timing.recovery + settings.margin <= gap) {
            return level;
        }
    }
    return Level::Full;
}

}  // namespace

// - the rule order is the priority of the reasons.
Decision
decide(const ToolView& tool,
       const DeviceView& device,
       const Forecast& forecast,
       const DecisionSettings& settings,
       const SteadyTime now)
{
    if (!tool.feedUp) {
        return {Level::Full, Reason::FeedNotUp};
    }
    for (const auto& [chamberName, chamber] : tool.chambers) {
        if (chamber.mode == ChamberMode::Unknown) {
            return {Level::Full, Reason::ChamberUnknown};
        }
    }
    if (tool.anyGasOn()) {
        return {Level::Full, Reason::GasActive};
    }
    if (!tool.allIdle()) {
        return {Level::Full, Reason::ChamberBusy};
    }
    if (tool.openJobs > 0) {
        return {Level::Full, Reason::JobOpen};
    }

    const auto lastGasOff = tool.lastGasOffAt();
    if (!lastGasOff || now - *lastGasOff < settings.hold) {
        return {Level::Full, Reason::HoldNotElapsed};
    }

    if (!device.operating || !device.controlVerified || !device.healthy) {
        return {Level::Full, Reason::DeviceNotReady};
    }

    if (forecast.source == GapSource::IdleHint) {
        // decide() keeps no state: the guards above are checked again on every call, so a sleeping
        // unit goes back to FULL as soon as one of them fails, and nothing about an earlier decision
        // has to be remembered. Only device.commanded comes in from outside: keep that level while
        // the gap is longer than the unit needs to wake up.
        if (device.commanded != Level::Full) {
            const auto& timing = (device.commanded == Level::Sleep2) ? settings.sleep2 : settings.sleep1;
            const auto needed = timing.recovery + settings.margin;
            if (forecast.gap > needed) {
                return {device.commanded, Reason::Quiet};
            }
            return {Level::Full, Reason::WakeAhead};
        }
        const Level level = deepestFitting(forecast.gap, settings);
        return {level, level == Level::Full ? Reason::GapTooShort : Reason::Quiet};
    }

    if (settings.idlePolicy == IdlePolicy::Deep) {
        return {Level::Sleep1, Reason::Quiet};
    }
    if (forecast.source == GapSource::LeadTime) {
        const Level level = deepestFitting(forecast.gap, settings);
        return {level, level == Level::Full ? Reason::GapTooShort : Reason::Quiet};
    }
    return {Level::Full, Reason::GapTooShort};
}

const char*
name(const Level level)
{
    switch (level) {
        case Level::Full:
            return "FULL";
        case Level::Sleep1:
            return "SLEEP1";
        case Level::Sleep2:
            return "SLEEP2";
    }
    return "?";
}

const char*
name(Reason reason)
{
    switch (reason) {
        case Reason::FeedNotUp:
            return "FEED_NOT_UP";
        case Reason::ChamberUnknown:
            return "CHAMBER_UNKNOWN";
        case Reason::GasActive:
            return "GAS_ACTIVE";
        case Reason::ChamberBusy:
            return "CHAMBER_BUSY";
        case Reason::JobOpen:
            return "JOB_OPEN";
        case Reason::HoldNotElapsed:
            return "HOLD_NOT_ELAPSED";
        case Reason::DeviceNotReady:
            return "DEVICE_NOT_READY";
        case Reason::GapTooShort:
            return "GAP_TOO_SHORT";
        case Reason::WakeAhead:
            return "WAKE_AHEAD";
        case Reason::Quiet:
            return "QUIET";
    }
    return "?";
}

}  // namespace coupler::core
