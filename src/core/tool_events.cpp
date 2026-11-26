#include "tool_events.h"

#include <fmt/format.h>

#include <ctime>

const char*
name(Feed feed)
{
    return feed == Feed::Hsms ? "gem" : "eda";
}

const char*
name(ToolEventKind kind)
{
    switch (kind) {
        case ToolEventKind::JobQueued:
            return "JOB_QUEUED";
        case ToolEventKind::JobStarted:
            return "JOB_STARTED";
        case ToolEventKind::JobCompleted:
            return "JOB_COMPLETED";
        case ToolEventKind::JobAborted:
            return "JOB_ABORTED";
    }
    return "?";
}

const char*
name(ChamberEventKind kind)
{
    switch (kind) {
        case ChamberEventKind::ExecutionStarted:
            return "EXEC_STARTED";
        case ChamberEventKind::StepStarted:
            return "STEP_STARTED";
        case ChamberEventKind::StepCompleted:
            return "STEP_COMPLETED";
        case ChamberEventKind::ExecutionCompleted:
            return "EXEC_COMPLETED";
        case ChamberEventKind::ExecutionFailed:
            return "EXEC_FAILED";
        case ChamberEventKind::ModuleStateChanged:
            return "MODULE_STATE";
        case ChamberEventKind::GasOn:
            return "GAS_ON";
        case ChamberEventKind::GasOff:
            return "GAS_OFF";
    }
    return "?";
}

const char*
name(FeedStatus status)
{
    switch (status) {
        case FeedStatus::Connecting:
            return "CONNECTING";
        case FeedStatus::Up:
            return "UP";
        case FeedStatus::Resyncing:
            return "RESYNCING";
        case FeedStatus::Down:
            return "DOWN";
        case FeedStatus::Blocked:
            return "BLOCKED";
    }
    return "?";
}

std::string
formatTime(std::int64_t epochMs)
{
    const std::time_t seconds = static_cast<std::time_t>(epochMs / 1000);
    std::tm utc{};
    gmtime_r(&seconds, &utc);
    return fmt::format(
        "{:02}:{:02}:{:02}.{:02}", utc.tm_hour, utc.tm_min, utc.tm_sec, static_cast<int>(epochMs % 1000) / 10);
}

std::string
describe(const ToolEvent& event)
{
    std::string text = fmt::format("[{}] {} TOOL {:<14} job={} seq_recipe={} wafers={}",
                                   name(event.feed),
                                   formatTime(event.toolTimeMs),
                                   name(event.kind),
                                   event.jobId,
                                   event.seqRecipe,
                                   event.waferCount);
    if (event.seq) {
        text += fmt::format(" seq={}", event.seq);
    }
    return text;
}

std::string
describe(const ChamberEvent& event)
{
    std::string text = fmt::format(
        "[{}] {} {:<4} {:<14}", name(event.feed), formatTime(event.toolTimeMs), event.chamber, name(event.kind));
    if (event.kind == ChamberEventKind::ModuleStateChanged) {
        text += fmt::format(" {}{}{}", event.moduleState, event.reason.empty() ? "" : " reason=", event.reason);
    } else {
        text += fmt::format(" recipe={}", event.recipeId);
        if (!event.jobId.empty()) {
            text += fmt::format(" job={} wafer={}", event.jobId, event.waferId);
        } else if (event.kind == ChamberEventKind::ExecutionStarted) {
            text += " (no job, no wafer: clean)";
        }
        if (event.stepIndex) {
            text += fmt::format(" step={}", event.stepIndex);
        }
        if (!event.reason.empty()) {
            text += fmt::format(" reason={}", event.reason);
        }
    }
    if (event.seq) {
        text += fmt::format(" seq={}", event.seq);
    }
    return text;
}

std::string
describe(const ToolSnapshot& snapshot)
{
    std::string text = fmt::format("[{}] {} SNAPSHOT{}{}, {} job(s) queued",
                                   name(snapshot.feed),
                                   formatTime(snapshot.toolTimeMs),
                                   snapshot.controlState.empty() ? "" : " control=",
                                   snapshot.controlState,
                                   snapshot.jobQueue.size());
    for (const auto& job : snapshot.jobQueue) {
        text += fmt::format("; job {} {} {} wafer(s) not started", job.jobId, job.seqRecipe, job.wafersNotStarted);
    }
    for (const auto& chamber : snapshot.chambers) {
        text += fmt::format("; {} {} recipe={} job={} wafer={} step={} gas={} elapsed={:.1f}s since_clean={}",
                            chamber.chamber,
                            chamber.state,
                            chamber.recipeId,
                            chamber.jobId,
                            chamber.waferId,
                            chamber.stepIndex,
                            chamber.gasOn ? "on" : "off",
                            chamber.stateElapsedS,
                            chamber.wafersSinceClean);
    }
    return text;
}
