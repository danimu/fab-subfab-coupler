
#pragma once

#include "tool_state.h"

#include <chrono>
#include <cstddef>
#include <optional>

namespace coupler::core {

struct HintVerdict
{
    std::chrono::milliseconds expected{};
    std::chrono::milliseconds actual{};
    std::size_t cleanStreak = 0;
    bool early = false;
    bool trusted = false;
    bool trustChanged = false;
};

// Only an early start (the work came sooner than the hint, by more than `tolerance`) is a violation:
// a sleeping unit would not be ready in time. A late start only costs savings.
// One violation drops trust at once; it is earned again after `trustAfter` clean hints.
class IdleHintTracker
{
public:
    struct Settings
    {
        std::size_t trustAfter = 0;
        std::chrono::milliseconds tolerance{};
    };

    explicit IdleHintTracker(Settings settings)
        : settings_(settings)
    {}

    // Replaces an unchecked earlier hint: with no work in between it gave no evidence either way.
    void onHint(std::chrono::milliseconds expected, SteadyTime now);

    std::optional<HintVerdict> onWorkStarted(SteadyTime now);

    void onFeedLost();

    // The remaining hint time minus the tolerance; nullopt when not trusted, without a hint, or used up.
    std::optional<std::chrono::milliseconds> usableGap(SteadyTime now) const;

private:
    struct Pending
    {
        SteadyTime receivedAt;
        std::chrono::milliseconds expected;
    };

    Settings settings_;
    std::optional<Pending> pending_;
    std::size_t cleanStreak_ = 0;
    bool trusted_ = false;
};

}  // namespace coupler::core
