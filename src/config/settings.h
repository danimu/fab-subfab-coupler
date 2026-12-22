// No defaults on purpose: config/coupler.yaml states every value.
#pragma once

#include "decision.h"
#include "forecast.h"
#include "idle_hint.h"
#include "savings.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace coupler::config {

enum class LogLevel { Error, Warning, Info, Debug };

struct LogSettings
{
    LogLevel level{};
    std::string file;  // empty: console only
};

struct EdaSettings
{
    std::string target;
    std::vector<std::string> chambers;
    std::chrono::milliseconds silence{};  // no report and no StreamPing for this long: stream is dead
    std::chrono::milliseconds callTimeout{};
    std::chrono::milliseconds retry{};
    bool idleHint = false;
};

struct ControlSettings
{
    std::uint16_t clientId = 0;
    std::chrono::milliseconds heartbeat{};
    std::chrono::milliseconds verifyTimeout{};  // a commanded level must be read back within this time
    unsigned errorStreakLimit = 0;
    core::DecisionSettings decision;
    core::IdleHintTracker::Settings idleHint;
    core::ForecastSettings forecast;
    core::Media fullRates;
    std::chrono::milliseconds claimRetry{};
};

struct AbatementSettings
{
    std::string host;
    std::uint16_t port = 0;
    std::uint8_t unit = 0;
    std::chrono::milliseconds pollPeriod{};
    std::chrono::milliseconds timeout{};  // connect and request
    std::chrono::milliseconds reconnect{};
    std::chrono::milliseconds frozenAfter{};  // scan counter unchanged this long: controller frozen
    std::optional<ControlSettings> control;   // absent: the poller only observes
};

struct CouplerSettings
{
    LogSettings log;
    std::optional<EdaSettings> eda;
    std::optional<AbatementSettings> abatement;
};

}  // namespace coupler::config
