// tool_events.h - normalized tool data, produced by both feeds (architecture §7.1).
// The GEM adapter and the EDA adapter differ in everything else; downstream code
// (ToolStateStore, forecast) sees only these types.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

enum class Feed { Hsms, Eda };

enum class ToolEventKind { JobQueued, JobStarted, JobCompleted, JobAborted };
enum class ChamberEventKind {
    ExecutionStarted,
    StepStarted,
    StepCompleted,
    ExecutionCompleted,
    ExecutionFailed,
    ModuleStateChanged,
    GasOn,
    GasOff,
};
enum class FeedStatus { Connecting, Up, Resyncing, Down, Blocked };

struct ToolEvent
{
    ToolEventKind kind;
    std::string jobId, seqRecipe;
    std::uint32_t waferCount = 0;
    std::int64_t toolTimeMs = 0;  // tool timestamp, ms since 1970 UTC
    Feed feed;
    std::uint64_t seq = 0;  // EDA report seq; 0 for HSMS (message order)
};

struct ChamberEvent
{
    std::string chamber;  // "PM1", "PM2"
    ChamberEventKind kind;
    std::string jobId, recipeId, waferId;
    std::uint32_t stepIndex = 0;
    std::string moduleState, reason;  // ModuleStateChanged: IDLE/BUSY/BLOCKED + reason
    std::int64_t toolTimeMs = 0;
    Feed feed;
    std::uint64_t seq = 0;
};

struct ChamberSnapshot
{
    std::string chamber, state, jobId, recipeId, waferId;
    std::uint32_t stepIndex = 0, wafersSinceClean = 0;
    float stateElapsedS = 0;
    bool gasOn = false;
};

struct QueuedJob
{
    std::string jobId, seqRecipe;
    std::uint32_t wafersNotStarted = 0;
};

struct ToolSnapshot
{  // after a resync (S1F3/F4 or GetParameterValues)
    std::int64_t toolTimeMs = 0;
    std::string controlState;  // GEM only
    std::vector<QueuedJob> jobQueue;
    std::vector<ChamberSnapshot> chambers;
    Feed feed;
};

// ------------------------------------------------------------------ text for the log
const char*
name(Feed feed);
const char*
name(ToolEventKind kind);
const char*
name(ChamberEventKind kind);
const char*
name(FeedStatus status);

/// "hh:mm:ss.cc" UTC
std::string
formatTime(std::int64_t msSinceEpoch);

/// One line each, without the feed prefix (the logger adds the component).
std::string
describe(const ToolEvent& event);
std::string
describe(const ChamberEvent& event);
std::string
describe(const ToolSnapshot& snapshot);
