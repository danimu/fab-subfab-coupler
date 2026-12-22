
#include "tool_state.h"

#include <algorithm>

namespace coupler::core {

namespace {

ChamberMode
modeFromState(const std::string& state)
{
    if (state == "IDLE") {
        return ChamberMode::Idle;
    }
    if (state == "EXCHANGE") {
        return ChamberMode::Exchange;
    }
    if (state == "EXECUTING") {
        return ChamberMode::Executing;
    }
    return ChamberMode::Unknown;
}

}  // namespace

bool
ToolView::anyGasOn() const
{
    return std::ranges::any_of(
        chambers.begin(), chambers.end(), [](const auto& chamber) { return chamber.second.gasOn; });
}

bool
ToolView::allIdle() const
{
    return !chambers.empty() && std::ranges::all_of(chambers.begin(), chambers.end(), [](const auto& chamber) {
        return chamber.second.mode == ChamberMode::Idle;
    });
}

std::optional<SteadyTime>
ToolView::lastGasOffAt() const
{
    std::optional<SteadyTime> latest;
    for (const auto& [chamberName, chamber] : chambers) {
        if (!chamber.lastGasOffAt) {
            return std::nullopt;
        }
        if (!latest || *chamber.lastGasOffAt > *latest) {
            latest = chamber.lastGasOffAt;
        }
    }
    return latest;
}

std::optional<Anomaly>
ToolStateStore::apply(const ToolEvent& event, SteadyTime /*now*/)
{
    if (olderThanSnapshot(event.toolTimeMs)) {
        return {};
    }
    switch (event.kind) {
        case ToolEventKind::JobQueued:
        case ToolEventKind::JobStarted:  // also covers a missed JobQueued
            openJobs_.insert(event.jobId);
            break;
        case ToolEventKind::JobCompleted:
        case ToolEventKind::JobAborted:
            if (openJobs_.erase(event.jobId) == 0) {
                return Anomaly{AnomalyKind::UnknownJobClosed, event.jobId, event.seq};
            }
            break;
        case ToolEventKind::IdleExpected:
            break;
    }
    return {};
}

std::optional<Anomaly>
ToolStateStore::apply(const ChamberEvent& event, SteadyTime now)
{
    if (olderThanSnapshot(event.toolTimeMs)) {
        return {};
    }
    ChamberState& chamber = chambers_[event.chamber];

    const auto anomaly = [&event](const AnomalyKind kind) { return Anomaly{kind, event.chamber, event.seq}; };
    const bool knownNotExecuting = chamber.mode == ChamberMode::Idle || chamber.mode == ChamberMode::Exchange;

    switch (event.kind) {
        case ChamberEventKind::ExecutionStarted:
            if (chamber.mode == ChamberMode::Executing) {
                chamber.mode = ChamberMode::Unknown;
                return anomaly(AnomalyKind::ExecutionStartedWhileExecuting);
            }
            chamber.mode = ChamberMode::Executing;
            chamber.jobId = event.jobId;
            chamber.recipeId = event.recipeId;
            chamber.waferId = event.waferId;
            break;
        case ChamberEventKind::ExecutionCompleted:
            if (knownNotExecuting) {
                chamber.mode = ChamberMode::Unknown;
                return anomaly(AnomalyKind::ExecutionCompletedWhileNotExecuting);
            }
            chamber.mode = ChamberMode::Exchange;
            break;
        case ChamberEventKind::ExecutionFailed:
            chamber.mode = ChamberMode::Unknown;
            if (knownNotExecuting) {
                return anomaly(AnomalyKind::ExecutionFailedWhileNotExecuting);
            }
            break;
        case ChamberEventKind::ModuleStateChanged:
            if (event.moduleState == "IDLE") {
                chamber.mode = ChamberMode::Idle;
            } else if (event.moduleState == "BUSY") {
                if (chamber.mode != ChamberMode::Executing) {
                    chamber.mode = ChamberMode::Exchange;
                }
            } else {
                chamber.mode = ChamberMode::Unknown;
            }
            break;
        case ChamberEventKind::GasOn:
            if (chamber.gasOn) {
                return anomaly(AnomalyKind::GasOnWhileGasOn);
            }
            chamber.gasOn = true;
            break;
        case ChamberEventKind::GasOff: {
            const bool wasOn = chamber.gasOn;
            chamber.gasOn = false;
            chamber.lastGasOffAt = now;
            if (!wasOn) {
                return anomaly(AnomalyKind::GasOffWhileGasOff);
            }
            break;
        }
    }
    return {};
}

void
ToolStateStore::apply(const ToolSnapshot& snapshot, SteadyTime now)
{
    snapshotToolTimeMs_ = snapshot.toolTimeMs;
    hasSnapshot_ = true;

    openJobs_.clear();
    for (const auto& job : snapshot.jobQueue) {
        openJobs_.insert(job.jobId);
    }
    for (const auto& incoming : snapshot.chambers) {
        ChamberState& chamber = chambers_[incoming.chamber];
        const bool wasGasOn = chamber.gasOn;
        chamber.mode = modeFromState(incoming.state);
        chamber.jobId = incoming.jobId;
        chamber.recipeId = incoming.recipeId;
        chamber.waferId = incoming.waferId;
        chamber.gasOn = incoming.gasOn;
        if (!incoming.gasOn && (wasGasOn || !chamber.lastGasOffAt)) {
            chamber.lastGasOffAt = now;
        }
    }
}

void
ToolStateStore::setFeedStatus(Feed feed, FeedStatus status, SteadyTime /*now*/)
{
    if (feed != Feed::Eda) {
        return;
    }
    feedStatus_ = status;
}

ToolView
ToolStateStore::view() const
{
    ToolView view;
    view.feedUp = hasSnapshot_ && feedStatus_ == FeedStatus::Up;
    view.chambers = chambers_;
    if (!view.feedUp) {
        for (auto& [chamberName, chamber] : view.chambers) {
            chamber.mode = ChamberMode::Unknown;
        }
    }
    view.openJobs = openJobs_.size();
    return view;
}

}  // namespace coupler::core
