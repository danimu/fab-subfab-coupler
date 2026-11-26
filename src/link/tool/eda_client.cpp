#include "eda_client.h"

#include "fab_eda.grpc.pb.h"

#include <fmt/format.h>
#include <grpcpp/grpcpp.h>

#include <deque>
#include <map>
#include <stdexcept>

namespace edapb = fab::eda::v1;  // not "pb": protobuf itself declares ::pb
using namespace std::chrono_literals;
using SteadyClock = std::chrono::steady_clock;

namespace {

struct FeedError : std::runtime_error
{
    using std::runtime_error::runtime_error;
    FeedError(const std::string& what, bool lost)
        : std::runtime_error(what)
        , sessionLost(lost)
    {}

    bool sessionLost = false;  ///< the tool no longer knows our session (UNAUTHENTICATED)
};

// ------------------------------------------------------------------ what we ask for
struct EventSpec
{
    const char* event;
    std::vector<std::string> parameters;  // reported in this order
};

const std::vector<EventSpec> ChamberEvents = {
    {"ExecutionStarted", {"JobId", "RecipeId", "WaferId"}},
    {"ExecutionCompleted", {"JobId", "RecipeId", "WaferId"}},
    {"ExecutionFailed", {"JobId", "RecipeId", "WaferId", "StepIndex", "FailReason"}},
    {"StepStarted", {"RecipeId", "StepIndex"}},
    {"StepCompleted", {"RecipeId", "StepIndex"}},
    {"GasOn", {"RecipeId", "StepIndex"}},
    {"GasOff", {"RecipeId", "StepIndex"}},
    {"ModuleStateChanged", {"EptState", "BlockedReason"}},
};
const std::vector<EventSpec> JobEvents = {
    {"JobQueued", {"JobId", "SeqRecipe", "WaferCount"}},
    {"JobStarted", {"JobId", "SeqRecipe", "WaferCount"}},
    {"JobCompleted", {"JobId", "SeqRecipe", "WaferCount"}},
    {"JobAborted", {"JobId", "SeqRecipe", "WaferCount"}},
};
const std::vector<std::string> ResyncParameters =
    {"State", "JobId", "RecipeId", "WaferId", "StepIndex", "StateElapsedS", "GasOn", "WafersSinceClean"};

constexpr const char* PlanId = "looplab-coupler";
constexpr const char* JobSource = "Tool/JobManager";

std::int64_t
toMs(const google::protobuf::Timestamp& timestamp)
{
    return timestamp.seconds() * 1000 + timestamp.nanos() / 1000000;
}

/// What the report stream's reader thread hands to the protocol thread.
class MessageQueue
{
public:
    void push(edapb::ConsumerMessage message)
    {
        {
            std::lock_guard lock(mutex_);
            queue_.emplace_back(std::move(message));
        }
        cv_.notify_one();
    }

    /// Called by the reader thread when the stream ended; pop() reports it once the queue is drained.
    void close(grpc::Status status)
    {
        {
            std::lock_guard lock(mutex_);
            status_ = std::move(status);
        }
        cv_.notify_all();
    }

    /// nullopt on timeout. Throws FeedError when the stream has ended and nothing is left to read.
    std::optional<edapb::ConsumerMessage> pop(std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(mutex_);
        cv_.wait_for(lock, timeout, [&] { return !queue_.empty() || status_; });
        if (!queue_.empty()) {
            auto message = std::move(queue_.front());
            queue_.pop_front();
            return message;
        }
        if (status_) {
            throw FeedError("report stream ended: " + status_->error_message(),
                            status_->error_code() == grpc::StatusCode::UNAUTHENTICATED);
        }
        return std::nullopt;
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<edapb::ConsumerMessage> queue_;
    std::optional<grpc::Status> status_;
};

// gRPC reconnects on its own, with a backoff that grows to minutes by default; cap it,
// so the feed comes back within seconds after the tool restarts.
std::shared_ptr<grpc::Channel>
makeChannel(const std::string& target)
{
    grpc::ChannelArguments args;
    args.SetInt(GRPC_ARG_INITIAL_RECONNECT_BACKOFF_MS, 500);
    args.SetInt(GRPC_ARG_MIN_RECONNECT_BACKOFF_MS, 500);
    args.SetInt(GRPC_ARG_MAX_RECONNECT_BACKOFF_MS, 2000);
    return grpc::CreateCustomChannel(target, grpc::InsecureChannelCredentials(), args);
}

std::string
node(const std::string& chamber)
{
    return "Tool/" + chamber;
}

}  // namespace

// =====================================================================================================
class EdaClient::Impl
{
public:
    Impl(config::EdaSettings config, asio::any_io_executor loop, ToolFeedListener& listener, logging::Logger log)
        : cfg_(std::move(config))
        , loop_(std::move(loop))
        , listener_(listener)
        , log_(std::move(log))
        , channel_(makeChannel(cfg_.target))
        , sessions_(edapb::SessionManager::NewStub(channel_))
        , metadata_(edapb::EquipmentMetadataManager::NewStub(channel_))
        , dcm_(edapb::DataCollectionManager::NewStub(channel_))
        , consumer_(edapb::DcpConsumer::NewStub(channel_))
    {}

    void start()
    {
        if (thread_.joinable()) {
            return;
        }
        thread_ = std::thread([this] { run(); });
    }

    void stop()
    {
        {
            std::lock_guard lock(wakeMutex_);
            stopping_ = true;
        }
        wake_.notify_all();
        cancelStream();  // wakes a thread that waits for the report stream
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    void requestResync()
    {
        resyncRequested_ = true;
        wake_.notify_all();
    }

private:
    // ============================== delivery to the io_context thread
    // The listener is called only there. Events are copied into the handler: the protocol thread keeps no reference.
    template<class T, void (ToolFeedListener::*Method)(const T&)>
    void deliver(T value)
    {
        asio::post(loop_, [this, value = std::move(value)] { (listener_.*Method)(value); });
    }

    void deliver(ToolEvent event) { deliver<ToolEvent, &ToolFeedListener::onToolEvent>(std::move(event)); }
    void deliver(ChamberEvent event) { deliver<ChamberEvent, &ToolFeedListener::onChamberEvent>(std::move(event)); }
    void deliver(ToolSnapshot snapshot) { deliver<ToolSnapshot, &ToolFeedListener::onSnapshot>(std::move(snapshot)); }

    void status(FeedStatus feedStatus, std::string detail = {})
    {
        asio::post(loop_, [this, feedStatus, detail = std::move(detail)] {
            listener_.onStatus(Feed::Eda, feedStatus, detail);
        });
    }

    // ============================== the protocol thread
    bool isStopping()
    {
        std::lock_guard lock(wakeMutex_);
        return stopping_;
    }

    /// Sleeps until the time is over, or until stop() is called. Returns false when stopping.
    bool sleepUnlessStopping(std::chrono::milliseconds duration)
    {
        std::unique_lock lock(wakeMutex_);
        return !wake_.wait_for(lock, duration, [&] { return stopping_; });
    }

    void run()
    {
        while (!isStopping()) {
            bool retryAtOnce = false;
            try {
                status(FeedStatus::Connecting, cfg_.target);
                connectAndReceive();
            } catch (const FeedError& e) {
                if (isStopping()) {
                    break;
                }
                status(FeedStatus::Down, e.what());
                if (e.sessionLost) {
                    // The tool forgot us (it restarted). That is no reason to wait: drop the session and
                    // establish a new one right away. Only when the session was reused; a session that was
                    // just established and still gets rejected goes through the normal pause.
                    retryAtOnce = sessionReused_;
                    sessionId_.clear();
                }
            }
            cancelStream();
            if (!retryAtOnce && !sleepUnlessStopping(cfg_.retry)) {
                break;
            }
        }
        cancelStream();
    }

    // One unary call with a deadline; any failure is a FeedError.
    template<class Stub, class Req, class Rsp>
    void call(Stub* stub,
              grpc::Status (Stub::*method)(grpc::ClientContext*, const Req&, Rsp*),
              const Req& req,
              Rsp* rsp,
              const char* what)
    {
        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() + cfg_.callTimeout);
        const grpc::Status grpcStatus = (stub->*method)(&ctx, req, rsp);
        if (!grpcStatus.ok()) {
            throw FeedError(std::string(what) + ": " + grpcStatus.error_message(),
                            grpcStatus.error_code() == grpc::StatusCode::UNAUTHENTICATED);
        }
    }

    void connectAndReceive()
    {
        sessionReused_ = !sessionId_.empty();
        if (sessionId_.empty()) {  // a session survives a broken stream
            edapb::EstablishSessionRequest req;
            req.set_client_id("looplab-coupler");
            edapb::EstablishSessionResponse rsp;
            call(sessions_.get(), &edapb::SessionManager::Stub::EstablishSession, req, &rsp, "EstablishSession");
            sessionId_ = rsp.session_id();
            log_.info("session {} established", sessionId_);
        }
        startStream();  // subscribe first, so no report after ActivatePlan is missed
        checkMetadata();
        ensurePlan();
        resync();

        auto lastMessage = SteadyClock::now();
        auto nextPing = SteadyClock::now() + cfg_.ping;
        while (!isStopping()) {
            auto message = queue_->pop(250ms);
            const auto now = SteadyClock::now();
            if (message) {
                lastMessage = now;
                handle(*message);
            } else if (now - lastMessage > cfg_.silence) {
                throw FeedError("report stream silent");  // no data and no StreamPing
            }
            if (now >= nextPing) {  // our liveness towards the tool
                edapb::SessionRequest req;
                req.set_session_id(sessionId_);
                edapb::SessionPingResponse rsp;
                call(sessions_.get(), &edapb::SessionManager::Stub::SessionPing, req, &rsp, "SessionPing");
                nextPing = now + cfg_.ping;
            }
            if (resyncNeeded_ || resyncRequested_.exchange(false)) {
                resync();
            }
        }
    }

    // ============================== the report stream on its own thread
    void startStream()
    {
        std::lock_guard lock(streamMutex_);
        queue_ = std::make_shared<MessageQueue>();
        streamCtx_ = std::make_unique<grpc::ClientContext>();
        edapb::SessionRequest req;
        req.set_session_id(sessionId_);
        std::shared_ptr<grpc::ClientReader<edapb::ConsumerMessage>> reader(consumer_->Subscribe(streamCtx_.get(), req));
        lastSeq_.reset();
        readerThread_ = std::thread([reader, queue = queue_] {
            edapb::ConsumerMessage message;
            while (reader->Read(&message)) {
                queue->push(message);
            }
            queue->close(reader->Finish());
        });
    }

    /// Safe to call from any thread, and more than once.
    void cancelStream()
    {
        std::thread reader;
        {
            std::lock_guard lock(streamMutex_);
            if (streamCtx_) {
                streamCtx_->TryCancel();
            }
            reader = std::move(readerThread_);
        }
        if (reader.joinable()) {
            reader.join();
        }
        std::lock_guard lock(streamMutex_);
        streamCtx_.reset();
    }

    // ============================== E125: does the tool have what the plan needs?
    void checkMetadata()
    {
        edapb::SessionRequest sreq;
        sreq.set_session_id(sessionId_);
        edapb::GetEquipmentStructureResponse structure;
        call(metadata_.get(),
             &edapb::EquipmentMetadataManager::Stub::GetEquipmentStructure,
             sreq,
             &structure,
             "GetEquipmentStructure");

        edapb::GetEquipmentNodeDescriptionsRequest req;
        req.set_session_id(sessionId_);
        for (const auto& chamber : cfg_.chambers) {
            req.add_node_paths(node(chamber));
        }
        if (cfg_.jobs) {
            req.add_node_paths(JobSource);
        }
        edapb::GetEquipmentNodeDescriptionsResponse rsp;
        call(metadata_.get(),
             &edapb::EquipmentMetadataManager::Stub::GetEquipmentNodeDescriptions,
             req,
             &rsp,
             "GetEquipmentNodeDescriptions");
        if (rsp.nodes_size() != req.node_paths_size()) {
            throw FeedError("configured module missing in E125 model");
        }
        for (const auto& equipmentNode : rsp.nodes()) {
            const auto& wanted = equipmentNode.path() == JobSource ? JobEvents : ChamberEvents;
            for (const auto& spec : wanted) {
                bool found = false;
                for (const auto& eventInfo : equipmentNode.events()) {
                    found |= eventInfo.name() == spec.event;
                }
                if (!found) {
                    throw FeedError(equipmentNode.path() + " has no event " + spec.event);
                }
            }
        }
        log_.info("metadata ok: {} node(s) checked against the plan", rsp.nodes_size());
    }

    // ============================== E134: one persistent plan per session
    void ensurePlan()
    {
        edapb::SessionRequest sreq;
        sreq.set_session_id(sessionId_);
        edapb::GetActivePlanIdsResponse active;
        call(dcm_.get(), &edapb::DataCollectionManager::Stub::GetActivePlanIds, sreq, &active, "GetActivePlanIds");
        for (const auto& planId : active.plan_ids()) {
            if (planId == PlanId) {
                log_.info("plan {} survived, still active", PlanId);
                return;
            }
        }
        definePlan();
    }

    void definePlan()
    {
        edapb::PlanRequest preq;
        preq.set_session_id(sessionId_);
        preq.set_plan_id(PlanId);
        edapb::PlanResponse prsp;
        call(dcm_.get(), &edapb::DataCollectionManager::Stub::DeletePlan, preq, &prsp, "DeletePlan");

        edapb::DefinePlanRequest req;
        req.set_session_id(sessionId_);
        edapb::DataCollectionPlan* plan = req.mutable_plan();
        plan->set_id(PlanId);
        plan->set_buffer_interval_s(0);  // no buffering: report time = event time
        auto addEvent = [&](const std::string& source, const EventSpec& spec) {
            edapb::EventRequest* eventRequest = plan->add_event_requests();
            eventRequest->set_id(source + "." + spec.event);
            eventRequest->set_source(source);
            eventRequest->set_event(spec.event);
            for (const auto& parameter : spec.parameters) {
                eventRequest->add_parameters(parameter);
            }
        };
        for (const auto& chamber : cfg_.chambers) {
            for (const auto& spec : ChamberEvents) {
                addEvent(node(chamber), spec);
            }
            if (cfg_.trace) {
                edapb::TraceRequest* traceRequest = plan->add_trace_requests();
                traceRequest->set_id(node(chamber) + ".Flow");
                edapb::ParameterRef* parameterRef = traceRequest->add_parameters();
                parameterRef->set_source(node(chamber) + "/MFC1");
                parameterRef->set_name("FlowActual");
                traceRequest->set_interval_s(1.0);
                traceRequest->mutable_start()->set_source(node(chamber));
                traceRequest->mutable_start()->set_event("ExecutionStarted");
                traceRequest->mutable_stop()->set_source(node(chamber));
                traceRequest->mutable_stop()->set_event("ExecutionCompleted");
            }
        }
        if (cfg_.jobs) {
            for (const auto& spec : JobEvents) {
                addEvent(JobSource, spec);
            }
        }

        edapb::DefinePlanResponse rsp;
        call(dcm_.get(), &edapb::DataCollectionManager::Stub::DefinePlan, req, &rsp, "DefinePlan");
        if (!rsp.accepted()) {
            std::string reasons;
            for (const auto& planError : rsp.errors()) {
                reasons += " [" + planError.request_id() + ": " + planError.reason() + "]";
            }
            throw FeedError("plan rejected:" + reasons);
        }
        call(dcm_.get(), &edapb::DataCollectionManager::Stub::ActivatePlan, preq, &prsp, "ActivatePlan");
        if (!prsp.ok()) {
            throw FeedError("ActivatePlan: " + prsp.error());
        }
        log_.info("plan {} defined and activated: {} event and {} trace request(s)",
                  PlanId,
                  plan->event_requests_size(),
                  plan->trace_requests_size());
    }

    // ============================== resync: current values instead of missed events
    void resync()
    {
        resyncNeeded_ = false;
        status(FeedStatus::Resyncing, "GetParameterValues");
        edapb::GetParameterValuesRequest req;
        req.set_session_id(sessionId_);
        for (const auto& chamber : cfg_.chambers) {
            for (const auto& name : ResyncParameters) {
                auto* chamberParameter = req.add_parameters();
                chamberParameter->set_source(node(chamber));
                chamberParameter->set_name(name);
            }
        }
        if (cfg_.jobs) {
            auto* jobParameter = req.add_parameters();
            jobParameter->set_source(JobSource);
            jobParameter->set_name("JobQueue");
        }
        edapb::GetParameterValuesResponse rsp;
        call(dcm_.get(), &edapb::DataCollectionManager::Stub::GetParameterValues, req, &rsp, "GetParameterValues");

        ToolSnapshot snapshot;
        snapshot.feed = Feed::Eda;
        snapshot.toolTimeMs = toMs(rsp.time());
        std::map<std::string, ChamberSnapshot> chambers;
        for (const auto& entry : rsp.values()) {
            if (!entry.valid()) {
                throw FeedError("parameter " + entry.parameter().source() + "/" + entry.parameter().name()
                                + " invalid");
            }
            const std::string& source = entry.parameter().source();
            const std::string& parameterName = entry.parameter().name();
            if (parameterName == "JobQueue") {
                for (const auto& job : entry.value().list().items()) {
                    const auto& fields = job.list().items();
                    if (fields.size() == 3) {
                        snapshot.jobQueue.push_back(
                            {fields[0].text(), fields[1].text(), static_cast<std::uint32_t>(fields[2].uint())});
                    }
                }
                continue;
            }
            ChamberSnapshot& chamberSnapshot = chambers[source];
            chamberSnapshot.chamber = source.substr(source.rfind('/') + 1);
            if (parameterName == "State") {
                chamberSnapshot.state = entry.value().text();
            } else if (parameterName == "JobId") {
                chamberSnapshot.jobId = entry.value().text();
            } else if (parameterName == "RecipeId") {
                chamberSnapshot.recipeId = entry.value().text();
            } else if (parameterName == "WaferId") {
                chamberSnapshot.waferId = entry.value().text();
            } else if (parameterName == "StepIndex") {
                chamberSnapshot.stepIndex = static_cast<std::uint32_t>(entry.value().uint());
            } else if (parameterName == "StateElapsedS") {
                chamberSnapshot.stateElapsedS = static_cast<float>(entry.value().real());
            } else if (parameterName == "GasOn") {
                chamberSnapshot.gasOn = entry.value().flag();
            } else if (parameterName == "WafersSinceClean") {
                chamberSnapshot.wafersSinceClean = static_cast<std::uint32_t>(entry.value().uint());
            }
        }
        for (auto& entry : chambers) {
            snapshot.chambers.push_back(std::move(entry.second));
        }
        deliver(std::move(snapshot));
        status(FeedStatus::Up);
    }

    // ============================== stream messages -> normalized events
    void handle(const edapb::ConsumerMessage& message)
    {
        switch (message.body_case()) {
            case edapb::ConsumerMessage::kPing:
                return;
            case edapb::ConsumerMessage::kPerformanceWarning:
                log_.warning("PerformanceWarning: {}", message.performance_warning().reason());
                return;
            case edapb::ConsumerMessage::kDcpDeactivation:
                status(FeedStatus::Resyncing,
                       "plan deactivated by tool (" + message.dcp_deactivation().reason() + "), defining again");
                definePlan();
                resyncNeeded_ = true;
                return;
            case edapb::ConsumerMessage::kNewData:
                break;
            default:
                return;
        }
        const edapb::NewData& newData = message.new_data();
        if (lastSeq_ && newData.seq() != *lastSeq_ + 1) {  // nothing is acknowledged: a gap is the only sign of loss
            log_.warning("seq gap: expected {}, got {} -> resync", *lastSeq_ + 1, newData.seq());
            resyncNeeded_ = true;
        }
        lastSeq_ = newData.seq();

        for (const auto& eventReport : newData.event_reports()) {
            onEventReport(eventReport, toMs(newData.report_time()), newData.seq());
        }
        for (const auto& traceReport : newData.trace_reports()) {
            const std::string& requestId = traceReport.request_id();  // "Tool/PM2.Flow"
            const auto slash = requestId.find('/');
            const auto dotPosition = requestId.find('.');
            const std::string chamber =
                slash == std::string::npos || dotPosition == std::string::npos || dotPosition < slash
                    ? requestId
                    : requestId.substr(slash + 1, dotPosition - slash - 1);
            for (const auto& sample : traceReport.samples()) {
                if (sample.values_size() == 1) {
                    log_.debug("[eda] {} {:<4} TRACE MFC1 FlowActual={:.1f} sccm seq={}",
                               formatTime(toMs(sample.collection_time())),
                               chamber,
                               sample.values(0).real(),
                               newData.seq());
                }
            }
        }
    }

    void onEventReport(const edapb::EventReport& report, std::int64_t timeMs, std::uint64_t seq)
    {
        const bool isJob = report.source() == JobSource;
        const EventSpec* spec = nullptr;
        for (const auto& candidate : isJob ? JobEvents : ChamberEvents) {
            if (report.event() == candidate.event) {
                spec = &candidate;
            }
        }
        if (!spec || static_cast<int>(spec->parameters.size()) != report.values_size()) {
            log_.warning("unexpected report {}/{}", report.source(), report.event());
            return;
        }
        std::map<std::string, edapb::Value> values;  // values arrive in plan order
        for (int k = 0; k < report.values_size(); ++k) {
            values[spec->parameters[static_cast<std::size_t>(k)]] = report.values(k);
        }

        if (isJob) {
            const auto kind = static_cast<ToolEventKind>(spec - JobEvents.data());
            ToolEvent event;
            event.kind = kind;
            event.jobId = values["JobId"].text();
            event.seqRecipe = values["SeqRecipe"].text();
            event.waferCount = static_cast<std::uint32_t>(values["WaferCount"].uint());
            event.toolTimeMs = timeMs;
            event.feed = Feed::Eda;
            event.seq = seq;
            deliver(std::move(event));
            return;
        }
        static const std::map<std::string, ChamberEventKind> Kinds = {
            {"ExecutionStarted", ChamberEventKind::ExecutionStarted},
            {"StepStarted", ChamberEventKind::StepStarted},
            {"StepCompleted", ChamberEventKind::StepCompleted},
            {"ExecutionCompleted", ChamberEventKind::ExecutionCompleted},
            {"ExecutionFailed", ChamberEventKind::ExecutionFailed},
            {"ModuleStateChanged", ChamberEventKind::ModuleStateChanged},
            {"GasOn", ChamberEventKind::GasOn},
            {"GasOff", ChamberEventKind::GasOff}};
        ChamberEvent event;
        event.chamber = report.source().substr(report.source().rfind('/') + 1);  // the event belongs to its node
        event.kind = Kinds.at(report.event());
        event.jobId = values["JobId"].text();
        event.recipeId = values["RecipeId"].text();
        event.waferId = values["WaferId"].text();
        event.stepIndex = static_cast<std::uint32_t>(values["StepIndex"].uint());
        event.moduleState = values["EptState"].text();
        event.reason = values.count("FailReason") ? values["FailReason"].text() : values["BlockedReason"].text();
        event.toolTimeMs = timeMs;
        event.feed = Feed::Eda;
        event.seq = seq;
        deliver(std::move(event));
    }

    config::EdaSettings cfg_;
    asio::any_io_executor loop_;
    ToolFeedListener& listener_;
    logging::Logger log_;

    std::shared_ptr<grpc::Channel> channel_;
    std::unique_ptr<edapb::SessionManager::Stub> sessions_;
    std::unique_ptr<edapb::EquipmentMetadataManager::Stub> metadata_;
    std::unique_ptr<edapb::DataCollectionManager::Stub> dcm_;
    std::unique_ptr<edapb::DcpConsumer::Stub> consumer_;

    // touched by the protocol thread only
    std::string sessionId_;
    bool sessionReused_ = false;  ///< this attempt started with a session from an earlier one
    std::optional<std::uint64_t> lastSeq_;
    bool resyncNeeded_ = false;

    // the report stream: the context is cancelled by stop() from another thread, hence the mutex
    std::mutex streamMutex_;
    std::unique_ptr<grpc::ClientContext> streamCtx_;
    std::thread readerThread_;
    std::shared_ptr<MessageQueue> queue_;

    // stop and wake-up
    std::mutex wakeMutex_;
    std::condition_variable wake_;
    bool stopping_ = false;
    std::atomic<bool> resyncRequested_{false};

    std::thread thread_;
};

// =====================================================================================================
EdaClient::EdaClient(config::EdaSettings config,
                     asio::any_io_executor loop,
                     ToolFeedListener& listener,
                     logging::Logger log)
    : impl_(std::make_unique<Impl>(std::move(config), std::move(loop), listener, std::move(log)))
{}

EdaClient::~EdaClient()
{
    stop();
}

void
EdaClient::start()
{
    impl_->start();
}

void
EdaClient::stop()
{
    impl_->stop();
}

void
EdaClient::requestResync()
{
    impl_->requestResync();
}
