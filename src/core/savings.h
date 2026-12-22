// Savings = rate_FULL × duration − Δtotalizer, counted only while the device is verified at a sleep level.
// Every other tick ends the running interval, so the FULL baseline is never compared against a mixed period.
#pragma once

#include "decision.h"
#include "tool_state.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

namespace coupler::core {

struct Media
{
    double fuel = 0;   // sl
    double o2 = 0;     // sl
    double n2 = 0;     // sl
    double water = 0;  // l

    Media& operator+=(const Media& other)
    {
        fuel += other.fuel;
        o2 += other.o2;
        n2 += other.n2;
        water += other.water;
        return *this;
    }
    Media operator-(const Media& other) const
    {
        return {fuel - other.fuel, o2 - other.o2, n2 - other.n2, water - other.water};
    }
    Media operator*(double factor) const { return {fuel * factor, o2 * factor, n2 * factor, water * factor}; }
};

struct SavingsSample
{
    Level level = Level::Full;  // the device's actual level, not the commanded one
    bool verified = false;      // at a sleep level, the lease is ours, no command in flight
    std::uint32_t uptimeS = 0;  // going backwards means the unit restarted
    Media totals;               // the device's totalizers
};

struct Savings
{
    Level level = Level::Full;
    std::chrono::milliseconds duration{};
    Media saved;
};

std::string
describe(const Savings& savings);

class SavingsMeter
{
public:
    // `fullRates`: consumption at FULL per minute.
    explicit SavingsMeter(Media fullRates);

    // Returns the interval that this sample ended, if any.
    std::optional<Savings> addSample(const SavingsSample& sample, SteadyTime now);

    Savings total() const;

private:
    Media fullRates_;
    bool intervalRunning_ = false;
    Level level_ = Level::Full;
    SteadyTime lastTick_{};
    std::uint32_t lastUptimeS_ = 0;
    Media lastTotals_;
    Savings interval_{};
    Savings total_{};
};

}  // namespace coupler::core
