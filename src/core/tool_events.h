
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace coupler::core {

enum class Feed { Hsms, Eda };

enum class ToolEventKind { JobQueued, JobStarted, JobCompleted, JobAborted, IdleExpected };

enum class ChamberEventKind {
    ExecutionStarted,
    ExecutionCompleted,
    ExecutionFailed,
    ModuleStateChanged,
    GasOn,
    GasOff,
};

enum class FeedStatus { Connecting, Up, Resyncing, Down };

enum class AnomalyKind {
    ExecutionStartedWhileExecuting,
    ExecutionCompletedWhileNotExecuting,
    ExecutionFailedWhileNotExecuting,
    GasOnWhileGasOn,
    GasOffWhileGasOff,
    UnknownJobClosed,
};

struct ToolEvent
{
    std::string jobId;
    std::string seqRecipe;
    std::int64_t toolTimeMs = 0;  // ms since 1970 UTC
    std::int64_t expectedIdleMs = 0;
    std::uint64_t seq = 0;
    ToolEventKind kind;
    std::uint32_t waferCount = 0;
    Feed feed;
};

struct ChamberEvent
{
    std::string chamber;
    std::string jobId;
    std::string recipeId;
    std::string waferId;
    std::string moduleState;  // IDLE, BUSY or BLOCKED
    std::string reason;
    std::int64_t toolTimeMs = 0;
    std::uint64_t seq = 0;
    ChamberEventKind kind;
    Feed feed;
};

struct ChamberSnapshot
{
    std::string chamber;
    std::string state;
    std::string jobId;
    std::string recipeId;
    std::string waferId;
    bool gasOn = false;
};

struct QueuedJob
{
    std::string jobId;
    std::string seqRecipe;
    std::uint32_t wafersNotStarted = 0;
};

struct ToolSnapshot
{
    std::int64_t toolTimeMs = 0;
    std::vector<QueuedJob> jobQueue;
    std::vector<ChamberSnapshot> chambers;
    Feed feed;
};

struct Anomaly
{
    AnomalyKind kind;
    std::string subject;    // chamber name or job id
    std::uint64_t seq = 0;  // sequence number of the offending event, for correlating with the feed log
};

const char*
name(Feed feed);
const char*
name(ToolEventKind kind);
const char*
name(ChamberEventKind kind);
const char*
name(AnomalyKind kind);
const char*
name(FeedStatus status);

std::string
formatTime(std::int64_t msSinceEpoch);

std::string
describe(const ToolEvent& event);
std::string
describe(const ChamberEvent& event);
std::string
describe(const ToolSnapshot& snapshot);
std::string
describe(const Anomaly& anomaly);

}  // namespace coupler::core
