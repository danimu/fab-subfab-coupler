
#include "idle_hint.h"

namespace coupler::core {

void
IdleHintTracker::onHint(const std::chrono::milliseconds expected, const SteadyTime now)
{
    pending_ = Pending{now, expected};
}

std::optional<HintVerdict>
IdleHintTracker::onWorkStarted(const SteadyTime now)
{
    if (!pending_) {
        return std::nullopt;
    }
    HintVerdict verdict;
    verdict.expected = pending_->expected;
    verdict.actual = std::chrono::duration_cast<std::chrono::milliseconds>(now - pending_->receivedAt);
    pending_.reset();

    const bool wasTrusted = trusted_;
    verdict.early = verdict.actual + settings_.tolerance < verdict.expected;
    if (verdict.early) {
        cleanStreak_ = 0;
        trusted_ = false;
    } else {
        ++cleanStreak_;
        trusted_ = cleanStreak_ >= settings_.trustAfter;
    }
    verdict.cleanStreak = cleanStreak_;
    verdict.trusted = trusted_;
    verdict.trustChanged = trusted_ != wasTrusted;
    return verdict;
}

void
IdleHintTracker::onFeedLost()
{
    pending_.reset();
}

std::optional<std::chrono::milliseconds>
IdleHintTracker::usableGap(const SteadyTime now) const
{
    if (!trusted_ || !pending_) {
        return std::nullopt;
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - pending_->receivedAt);
    const auto gap = pending_->expected - elapsed - settings_.tolerance;
    if (gap <= std::chrono::milliseconds::zero()) {
        return std::nullopt;
    }
    return gap;
}

}  // namespace coupler::core
