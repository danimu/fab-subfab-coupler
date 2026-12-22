#include "tool_state.h"

#include <gtest/gtest.h>
#include <chrono>
#include <cstdint>
#include <string>

namespace {

using namespace coupler::core;
using namespace std::chrono_literals;

constexpr SteadyTime Now = SteadyTime{} + 1h;
constexpr std::int64_t EventTimeMs = 1000;
const std::string Chamber = "PM1";

ToolSnapshot
createSnapshot()
{
    ChamberSnapshot chamber;
    chamber.chamber = Chamber;
    chamber.state = "IDLE";

    ToolSnapshot snapshot;
    snapshot.feed = Feed::Eda;
    snapshot.chambers.push_back(chamber);
    return snapshot;
}

ChamberEvent
chamberEvent(const ChamberEventKind kind, const std::uint64_t seq = 1)
{
    ChamberEvent event;
    event.chamber = Chamber;
    event.kind = kind;
    event.feed = Feed::Eda;
    event.toolTimeMs = EventTimeMs;
    event.seq = seq;
    return event;
}

ChamberEvent
moduleState(const std::string& state)
{
    ChamberEvent event = chamberEvent(ChamberEventKind::ModuleStateChanged);
    event.moduleState = state;
    return event;
}

ToolEvent
toolEvent(const ToolEventKind kind, const std::string& jobId, const std::uint64_t seq = 1)
{
    ToolEvent event;
    event.jobId = jobId;
    event.kind = kind;
    event.feed = Feed::Eda;
    event.toolTimeMs = EventTimeMs;
    event.seq = seq;
    return event;
}

class ToolStateTestFrame : public testing::Test
{
protected:
    void SetUp() override
    {
        store_.apply(createSnapshot(), Now);
        store_.setFeedStatus(Feed::Eda, FeedStatus::Up, Now);
    }

    ToolStateStore& store() { return store_; }

    ChamberState chamberState() const { return store_.view().chambers.at(Chamber); }

    static void expectAnomaly(const std::optional<Anomaly>& actual,
                              const AnomalyKind kind,
                              const std::string& subject,
                              const std::uint64_t seq)
    {
        ASSERT_TRUE(actual.has_value());
        EXPECT_STREQ(name(actual->kind), name(kind));
        EXPECT_EQ(actual->subject, subject);
        EXPECT_EQ(actual->seq, seq);
    }

private:
    ToolStateStore store_;
};

}  // namespace

TEST_F(ToolStateTestFrame, LegalChamberSequenceHasNoAnomaly)
{
    EXPECT_FALSE(store().apply(chamberEvent(ChamberEventKind::ExecutionStarted), Now));
    EXPECT_FALSE(store().apply(chamberEvent(ChamberEventKind::GasOn), Now));
    EXPECT_FALSE(store().apply(chamberEvent(ChamberEventKind::GasOff), Now));
    EXPECT_FALSE(store().apply(chamberEvent(ChamberEventKind::ExecutionCompleted), Now));
    EXPECT_FALSE(store().apply(moduleState("IDLE"), Now));

    EXPECT_EQ(chamberState().mode, ChamberMode::Idle);
    EXPECT_FALSE(chamberState().gasOn);
}

TEST_F(ToolStateTestFrame, ExecutionStartedWhileExecuting)
{
    ASSERT_FALSE(store().apply(chamberEvent(ChamberEventKind::ExecutionStarted), Now));

    const auto anomaly = store().apply(chamberEvent(ChamberEventKind::ExecutionStarted, 7), Now);

    expectAnomaly(anomaly, AnomalyKind::ExecutionStartedWhileExecuting, Chamber, 7);
    EXPECT_EQ(chamberState().mode, ChamberMode::Unknown);
}

TEST_F(ToolStateTestFrame, ExecutionCompletedWhileNotExecuting)
{
    const auto anomaly = store().apply(chamberEvent(ChamberEventKind::ExecutionCompleted, 7), Now);

    expectAnomaly(anomaly, AnomalyKind::ExecutionCompletedWhileNotExecuting, Chamber, 7);
    EXPECT_EQ(chamberState().mode, ChamberMode::Unknown);
}

TEST_F(ToolStateTestFrame, ExecutionFailedWhileNotExecuting)
{
    const auto anomaly = store().apply(chamberEvent(ChamberEventKind::ExecutionFailed, 7), Now);

    expectAnomaly(anomaly, AnomalyKind::ExecutionFailedWhileNotExecuting, Chamber, 7);
    EXPECT_EQ(chamberState().mode, ChamberMode::Unknown);
}

TEST_F(ToolStateTestFrame, ExecutionFailedWhileExecutingIsLegalAndUnknown)
{
    ASSERT_FALSE(store().apply(chamberEvent(ChamberEventKind::ExecutionStarted), Now));

    EXPECT_FALSE(store().apply(chamberEvent(ChamberEventKind::ExecutionFailed), Now));
    EXPECT_EQ(chamberState().mode, ChamberMode::Unknown);
}

TEST_F(ToolStateTestFrame, UnknownChamberDoesNotCascadeAnomalies)
{
    ASSERT_TRUE(store().apply(chamberEvent(ChamberEventKind::ExecutionCompleted), Now));
    ASSERT_EQ(chamberState().mode, ChamberMode::Unknown);

    EXPECT_FALSE(store().apply(chamberEvent(ChamberEventKind::ExecutionFailed), Now));
    EXPECT_EQ(chamberState().mode, ChamberMode::Unknown);
    EXPECT_FALSE(store().apply(chamberEvent(ChamberEventKind::ExecutionCompleted), Now));
}

TEST_F(ToolStateTestFrame, IdleReportClearsUnknownAfterAnomaly)
{
    ASSERT_TRUE(store().apply(chamberEvent(ChamberEventKind::ExecutionCompleted), Now));

    EXPECT_FALSE(store().apply(moduleState("IDLE"), Now));
    EXPECT_EQ(chamberState().mode, ChamberMode::Idle);
}

TEST_F(ToolStateTestFrame, GasOnWhileGasOnKeepsGasOn)
{
    ASSERT_FALSE(store().apply(chamberEvent(ChamberEventKind::GasOn), Now));

    const auto anomaly = store().apply(chamberEvent(ChamberEventKind::GasOn, 7), Now);

    expectAnomaly(anomaly, AnomalyKind::GasOnWhileGasOn, Chamber, 7);
    EXPECT_TRUE(chamberState().gasOn);
}

TEST_F(ToolStateTestFrame, GasOffWhileGasOffRestartsHold)
{
    const SteadyTime later = Now + 10s;

    const auto anomaly = store().apply(chamberEvent(ChamberEventKind::GasOff, 7), later);

    expectAnomaly(anomaly, AnomalyKind::GasOffWhileGasOff, Chamber, 7);
    EXPECT_FALSE(chamberState().gasOn);
    ASSERT_TRUE(chamberState().lastGasOffAt.has_value());
    EXPECT_EQ(*chamberState().lastGasOffAt, later);
}

TEST_F(ToolStateTestFrame, LegalJobSequenceHasNoAnomaly)
{
    EXPECT_FALSE(store().apply(toolEvent(ToolEventKind::JobQueued, "J1"), Now));
    EXPECT_FALSE(store().apply(toolEvent(ToolEventKind::JobStarted, "J1"), Now));
    EXPECT_FALSE(store().apply(toolEvent(ToolEventKind::JobCompleted, "J1"), Now));
    EXPECT_EQ(store().view().openJobs, 0u);
}

TEST_F(ToolStateTestFrame, JobStartedWithoutQueuedIsTolerated)
{
    EXPECT_FALSE(store().apply(toolEvent(ToolEventKind::JobStarted, "J1"), Now));
    EXPECT_EQ(store().view().openJobs, 1u);
}

TEST_F(ToolStateTestFrame, UnknownJobClosed)
{
    const auto anomaly = store().apply(toolEvent(ToolEventKind::JobCompleted, "J9", 7), Now);

    expectAnomaly(anomaly, AnomalyKind::UnknownJobClosed, "J9", 7);
    EXPECT_EQ(store().view().openJobs, 0u);
}

TEST_F(ToolStateTestFrame, EventOlderThanSnapshotIsIgnoredWithoutAnomaly)
{
    ToolSnapshot snapshot = createSnapshot();
    snapshot.toolTimeMs = EventTimeMs + 1;
    store().apply(snapshot, Now);

    EXPECT_FALSE(store().apply(chamberEvent(ChamberEventKind::ExecutionCompleted), Now));
    EXPECT_FALSE(store().apply(toolEvent(ToolEventKind::JobCompleted, "J9"), Now));
    EXPECT_EQ(chamberState().mode, ChamberMode::Idle);
}
