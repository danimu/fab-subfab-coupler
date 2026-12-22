#pragma once

#include <chrono>
#include <optional>

namespace coupler::core {

enum class GapSource { Unknown, LeadTime, IdleHint };

struct Forecast
{
    std::chrono::milliseconds gap{};
    GapSource source = GapSource::Unknown;
};

struct ForecastSettings
{
    // A lower bound for the time from "work starts" to "gas flows";
    // it must not exceed the tool's shortest pre-gas time.
    std::chrono::milliseconds leadTime{};
};

class ForecastEngine
{
public:
    explicit ForecastEngine(ForecastSettings settings)
        : settings_(settings)
    {}

    Forecast forecast(std::optional<std::chrono::milliseconds> hintGap) const;

private:
    ForecastSettings settings_;
};

const char*
name(GapSource source);

}  // namespace coupler::core
