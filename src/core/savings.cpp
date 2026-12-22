#include "savings.h"

#include <fmt/format.h>

namespace coupler::core {

std::string
describe(const Savings& savings)
{
    return fmt::format("fuel {:.1f} sl, o2 {:.1f} sl, n2 {:.1f} sl, water {:.1f} l",
                       savings.saved.fuel,
                       savings.saved.o2,
                       savings.saved.n2,
                       savings.saved.water);
}

SavingsMeter::SavingsMeter(Media fullRates)
    : fullRates_(fullRates)
{}

std::optional<Savings>
SavingsMeter::addSample(const SavingsSample& sample, const SteadyTime now)
{
    std::optional<Savings> finished;

    const bool atSleepLevel = sample.level == Level::Sleep1 || sample.level == Level::Sleep2;
    const bool verified = sample.verified && atSleepLevel;
    const bool restarted = intervalRunning_ && sample.uptimeS < lastUptimeS_;
    const bool levelChanged = intervalRunning_ && sample.level != level_;

    if (intervalRunning_ && (restarted || !verified || levelChanged)) {
        // The ending tick itself contributes nothing, so a non-verified period is never credited.
        finished = interval_;
        total_.duration += interval_.duration;
        total_.saved += interval_.saved;
        interval_ = Savings{};
        intervalRunning_ = false;
    }

    if (verified) {
        if (!intervalRunning_) {
            intervalRunning_ = true;
            level_ = sample.level;
            interval_.level = sample.level;
            lastTick_ = now;
        } else {
            const auto tickDuration = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastTick_);
            const double minutes = static_cast<double>(tickDuration.count()) / 60000.0;
            interval_.duration += tickDuration;
            interval_.saved += fullRates_ * minutes - (sample.totals - lastTotals_);
            lastTick_ = now;
        }
        lastTotals_ = sample.totals;
    }
    lastUptimeS_ = sample.uptimeS;

    return finished;
}

Savings
SavingsMeter::total() const
{
    return total_;
}

}  // namespace coupler::core
