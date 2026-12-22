#include "forecast.h"

namespace coupler::core {

Forecast
ForecastEngine::forecast(const std::optional<std::chrono::milliseconds> hintGap) const
{
    if (hintGap) {
        return {*hintGap, GapSource::IdleHint};
    }
    return {settings_.leadTime, GapSource::LeadTime};
}

const char*
name(const GapSource source)
{
    switch (source) {
        case GapSource::Unknown:
            return "unknown";
        case GapSource::LeadTime:
            return "lead time";
        case GapSource::IdleHint:
            return "idle hint";
    }
    return "?";
}

}  // namespace coupler::core
