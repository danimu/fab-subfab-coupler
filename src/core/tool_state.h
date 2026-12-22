
#pragma once

#include "tool_events.h"

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>

namespace coupler::core {

using SteadyTime = std::chrono::steady_clock::time_point;

enum class ChamberMode : std::uint8_t { Unknown, Idle, Exchange, Executing };

struct ChamberState
{
    std::string jobId;
    std::string recipeId;
    std::string waferId;
    std::optional<SteadyTime> lastGasOffAt;
    ChamberMode mode = ChamberMode::Unknown;
    bool gasOn = false;
};

struct ToolView
{
    std::map<std::string, ChamberState> chambers;
    std::size_t openJobs = 0;
    bool feedUp = false;

    bool anyGasOn() const;
    bool allIdle() const;
    std::optional<SteadyTime> lastGasOffAt() const;
};

class ToolStateStore
{
public:
    [[nodiscard]] std::optional<Anomaly> apply(const ToolEvent& event, SteadyTime now);
    [[nodiscard]] std::optional<Anomaly> apply(const ChamberEvent& event, SteadyTime now);
    void apply(const ToolSnapshot& snapshot, SteadyTime now);
    void setFeedStatus(Feed feed, FeedStatus status, SteadyTime now);

    ToolView view() const;

private:
    bool olderThanSnapshot(std::int64_t toolTimeMs) const { return toolTimeMs < snapshotToolTimeMs_; }

    std::map<std::string, ChamberState> chambers_;
    std::set<std::string> openJobs_;
    std::int64_t snapshotToolTimeMs_ = 0;
    FeedStatus feedStatus_ = FeedStatus::Connecting;
    bool hasSnapshot_ = false;
};

}  // namespace coupler::core
