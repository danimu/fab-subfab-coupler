#include "eda_client.h"

#include "fab_eda.grpc.pb.h"

#include <fmt/format.h>
#include <grpcpp/grpcpp.h>
#include <cmath>
#include <deque>
#include <map>
#include <stdexcept>

namespace coupler::tool {

using namespace core;  // the tool event and feed types are used unqualified throughout

namespace edapb = fab::eda::v1;  // not "pb": protobuf itself declares ::pb
using namespace std::chrono_literals;
using SteadyClock = std::chrono::steady_clock;

namespace {

struct FeedError : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

template<class Kind>
struct EventSpec
{
    const char* event;
    Kind kind;
    std::vector<std::string> parameters;
};

const std::vector<EventSpec<ChamberEventKind>> ChamberEvents = {
    {"ExecutionStarted", ChamberEventKind::ExecutionStarted, {"JobId", "RecipeId", "WaferId"}},
    {"ExecutionCompleted", ChamberEventKind::ExecutionCompleted, {"JobId", "RecipeId", "WaferId"}},
    {"ExecutionFailed", ChamberEventKind::ExecutionFailed, {"JobId", "RecipeId", "WaferId", "FailReason"}},
    {"GasOn", ChamberEventKind::GasOn, {"RecipeId"}},
    {"GasOff", ChamberEventKind::GasOff, {"RecipeId"}},
    {"ModuleStateChanged", ChamberEventKind::ModuleStateChanged, {"EptState", "BlockedReason"}},
};
const std::vector<EventSpec<ToolEventKind>> JobEvents = {
    {"JobQueued", ToolEventKind::JobQueued, {"JobId", "SeqRecipe", "WaferCount"}},
    {"JobStarted", ToolEventKind::JobStarted, {"JobId", "SeqRecipe", "WaferCount"}},
    {"JobCompleted", ToolEventKind::JobCompleted, {"JobId", "SeqRecipe", "WaferCount"}},
    {"JobAborted", ToolEventKind::JobAborted, {"JobId", "SeqRecipe", "WaferCount"}},
};
// Vendor-specific, modeled on SEMI E167.
const std::vector<EventSpec<ToolEventKind>> ToolEvents = {
    {"ExpectedIdleAnnounced", ToolEventKind::IdleExpected, {"ExpectedIdleTimeS"}},
};
const std::vector<std::string> ResyncParameters = {"State", "JobId", "RecipeId", "WaferId", "GasOn"};

template<class Kind>
const EventSpec<Kind>*
findSpec(const std::vector<EventSpec<Kind>>& table, const edapb::EventReport& report)
{
    for (const auto& spec : table) {
        if (report.event() == spec.event && static_cast<int>(spec.parameters.size()) == report.values_size()) {
            return &spec;
        }
    }
    return nullptr;
}

// The reported values by parameter name. A parameter that is not in the report reads as an empty value.
using ReportValues = std::map<std::string, edapb::Value>;

ReportValues
valuesOf(const std::vector<std::string>& parameters, const edapb::EventReport& report)
{
    ReportValues values;
    for (int valueIndex = 0; valueIndex < report.values_size(); ++valueIndex) {
        values[parameters[static_cast<std::size_t>(valueIndex)]] = report.values(valueIndex);
    }
    return values;
}

constexpr const char* PlanId = "lab-coupler";
constexpr const char* JobSource = "Tool/JobManager";
constexpr const char* ToolSource = "Tool";

std::int64_t
toMilliseconds(const google::protobuf::Timestamp& timestamp)
{
    return timestamp.seconds() * 1000 + timestamp.nanos() / 1000000;
}

class MessageQueue
{
public:
    void push(edapb::ConsumerMessage message)
    {
        {
            std::lock_guard lock(mutex_);
            messages_.emplace_back(std::move(message));
        }
        becameReadable_.notify_one();
    }

    void close(grpc::Status status)
    {
        {
            std::lock_guard lock(mutex_);
            status_ = std::move(status);
        }
        becameReadable_.notify_all();
    }

    std::optional<edapb::ConsumerMessage> pop(std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(mutex_);
        becameReadable_.wait_for(lock, timeout, [&] { return !messages_.empty() || status_; });
        if (!messages_.empty()) {
            auto message = std::move(messages_.front());
            messages_.pop_front();
            return message;
        }
        if (status_) {
            throw FeedError("report stream ended: " + status_->error_message());
        }
        return std::nullopt;
    }

private:
    std::mutex mutex_;
    std::condition_variable becameReadable_;
    std::deque<edapb::ConsumerMessage> messages_;
    std::optional<grpc::Status> status_;
};

// gRPC reconnects on its own, with a backoff that grows to minutes by default; cap it,
// so the feed comes back within seconds after the tool restarts.
std::shared_ptr<grpc::Channel>
makeChannel(const std::string& target)
{
    grpc::ChannelArguments channelArguments;
    channelArguments.SetInt(GRPC_ARG_INITIAL_RECONNECT_BACKOFF_MS, 500);
    channelArguments.SetInt(GRPC_ARG_MIN_RECONNECT_BACKOFF_MS, 500);
    channelArguments.SetInt(GRPC_ARG_MAX_RECONNECT_BACKOFF_MS, 2000);
    return grpc::CreateCustomChannel(target, grpc::InsecureChannelCredentials(), channelArguments);
}

std::string
nodePath(const std::string& chamber)
{
    return "Tool/" + chamber;
}

}  // namespace

class EdaClient::Impl
{
public:
    Impl(config::EdaSettings settings,
         asio::any_io_executor ioExecutor,
         ToolFeedListener& listener,
         logging::Logger logger)
        : settings_(std::move(settings))
        , ioExecutor_(std::move(ioExecutor))
        , listener_(listener)
        , logger_(std::move(logger))
        , channel_(makeChannel(settings_.target))
        , sessionManager_(edapb::SessionManager::NewStub(channel_))
        , dataCollection_(edapb::DataCollectionManager::NewStub(channel_))
        , dcpConsumer_(edapb::DcpConsumer::NewStub(channel_))
    {}

    void start()
    {
        if (edaClientThread_.joinable()) {
            return;
        }
        edaClientThread_ = std::thread([this] { run(); });
    }

    void stop()
    {
        {
            std::lock_guard lock(wakeMutex_);
            stopping_ = true;
        }
        wakeCondition_.notify_all();
        cancelStream();  // wakes the protocol thread if it waits for the report stream
        if (edaClientThread_.joinable()) {
            edaClientThread_.join();
        }
    }

private:
    template<class T, void (ToolFeedListener::*Method)(const T&)>
    void deliver(T value)
    {
        asio::post(ioExecutor_, [this, value = std::move(value)] { (listener_.*Method)(value); });
    }

    void deliver(ToolEvent event) { deliver<ToolEvent, &ToolFeedListener::onToolEvent>(std::move(event)); }
    void deliver(ChamberEvent event) { deliver<ChamberEvent, &ToolFeedListener::onChamberEvent>(std::move(event)); }
    void deliver(ToolSnapshot snapshot) { deliver<ToolSnapshot, &ToolFeedListener::onSnapshot>(std::move(snapshot)); }

    void status(FeedStatus feedStatus, std::string detail = {})
    {
        asio::post(ioExecutor_, [this, feedStatus, detail = std::move(detail)] {
            listener_.onStatus(Feed::Eda, feedStatus, detail);
        });
    }

    bool isStopping()
    {
        std::lock_guard lock(wakeMutex_);
        return stopping_;
    }

    bool sleepUnlessStopping(std::chrono::milliseconds duration)
    {
        std::unique_lock lock(wakeMutex_);
        return !wakeCondition_.wait_for(lock, duration, [&] { return stopping_; });
    }

    void run()
    {
        while (!isStopping()) {
            try {
                status(FeedStatus::Connecting, settings_.target);
                connectAndReceive();
            } catch (const FeedError& error) {
                if (isStopping()) {
                    break;
                }
                status(FeedStatus::Down, error.what());
            } catch (const std::exception& e) {
                if (isStopping()) {
                    break;
                }
                status(FeedStatus::Down, fmt::format("unexpected error: {}", e.what()));
            }
            cancelStream();
            if (!sleepUnlessStopping(settings_.retry)) {
                break;
            }
        }
        cancelStream();
    }

    template<class Stub, class Request, class Response>
    void call(Stub* stub,
              grpc::Status (Stub::*method)(grpc::ClientContext*, const Request&, Response*),
              const Request& request,
              Response* response,
              const char* operation)
    {
        grpc::ClientContext context;
        context.set_deadline(std::chrono::system_clock::now() + settings_.callTimeout);
        const grpc::Status grpcStatus = (stub->*method)(&context, request, response);
        if (!grpcStatus.ok()) {
            throw FeedError(std::string(operation) + ": " + grpcStatus.error_message());
        }
    }

    void connectAndReceive()
    {
        edapb::EstablishSessionRequest request;
        request.set_client_id("lab-coupler");
        edapb::EstablishSessionResponse response;
        call(sessionManager_.get(),
             &edapb::SessionManager::Stub::EstablishSession,
             request,
             &response,
             "EstablishSession");
        sessionId_ = response.session_id();
        logger_.info("session {} established", sessionId_);
        startStream();  // subscribe first, so no report after ActivatePlan is missed
        definePlan();
        resync();

        auto lastMessage = SteadyClock::now();
        while (!isStopping()) {
            auto message = reportQueue_->pop(250ms);
            const auto now = SteadyClock::now();
            if (message) {
                lastMessage = now;
                handle(*message);
            } else if (now - lastMessage > settings_.silence) {
                throw FeedError("report stream silent");  // no data and no StreamPing
            }
            if (resyncNeeded_) {
                resync();
            }
        }
    }

    void startStream()
    {
        std::lock_guard lock(streamMutex_);
        reportQueue_ = std::make_shared<MessageQueue>();
        streamContext_ = std::make_unique<grpc::ClientContext>();
        edapb::SessionRequest request;
        request.set_session_id(sessionId_);
        std::shared_ptr<grpc::ClientReader<edapb::ConsumerMessage>> reader(
            dcpConsumer_->Subscribe(streamContext_.get(), request));
        lastSequenceNumber_.reset();
        readerThread_ = std::thread([reader, queue = reportQueue_] {
            edapb::ConsumerMessage message;
            while (reader->Read(&message)) {
                queue->push(message);
            }
            queue->close(reader->Finish());
        });
    }

    void cancelStream()
    {
        std::thread reader;
        {
            std::lock_guard lock(streamMutex_);
            if (streamContext_) {
                streamContext_->TryCancel();
            }
            reader = std::move(readerThread_);
        }
        if (reader.joinable()) {
            reader.join();
        }
        std::lock_guard lock(streamMutex_);
        streamContext_.reset();
    }

    void definePlan()
    {
        edapb::PlanRequest planRequest;
        planRequest.set_session_id(sessionId_);
        planRequest.set_plan_id(PlanId);
        edapb::PlanResponse planResponse;
        call(dataCollection_.get(),
             &edapb::DataCollectionManager::Stub::DeletePlan,
             planRequest,
             &planResponse,
             "DeletePlan");

        edapb::DefinePlanRequest request;
        request.set_session_id(sessionId_);
        edapb::DataCollectionPlan* plan = request.mutable_plan();
        plan->set_id(PlanId);
        plan->set_buffer_interval_s(0);  // report time = event time
        auto addEvent = [&](const std::string& source, const auto& spec) {
            edapb::EventRequest* eventRequest = plan->add_event_requests();
            eventRequest->set_id(source + "." + spec.event);
            eventRequest->set_source(source);
            eventRequest->set_event(spec.event);
            for (const auto& parameter : spec.parameters) {
                eventRequest->add_parameters(parameter);
            }
        };
        for (const auto& chamber : settings_.chambers) {
            for (const auto& spec : ChamberEvents) {
                addEvent(nodePath(chamber), spec);
            }
        }
        for (const auto& spec : JobEvents) {
            addEvent(JobSource, spec);
        }
        if (settings_.idleHint) {
            for (const auto& spec : ToolEvents) {
                addEvent(ToolSource, spec);
            }
        }

        edapb::DefinePlanResponse response;
        call(dataCollection_.get(), &edapb::DataCollectionManager::Stub::DefinePlan, request, &response, "DefinePlan");
        if (!response.accepted()) {
            std::string reasons;
            for (const auto& planError : response.errors()) {
                reasons += " [" + planError.request_id() + ": " + planError.reason() + "]";
            }
            throw FeedError("plan rejected:" + reasons);
        }
        call(dataCollection_.get(),
             &edapb::DataCollectionManager::Stub::ActivatePlan,
             planRequest,
             &planResponse,
             "ActivatePlan");
        if (!planResponse.ok()) {
            throw FeedError("ActivatePlan: " + planResponse.error());
        }
        logger_.info("plan {} defined and activated: {} event request(s)", PlanId, plan->event_requests_size());
    }

    void resync()
    {
        resyncNeeded_ = false;
        status(FeedStatus::Resyncing, "GetParameterValues");
        edapb::GetParameterValuesRequest request;
        request.set_session_id(sessionId_);
        for (const auto& chamber : settings_.chambers) {
            for (const auto& name : ResyncParameters) {
                auto* chamberParameter = request.add_parameters();
                chamberParameter->set_source(nodePath(chamber));
                chamberParameter->set_name(name);
            }
        }
        auto* jobParameter = request.add_parameters();
        jobParameter->set_source(JobSource);
        jobParameter->set_name("JobQueue");
        edapb::GetParameterValuesResponse response;
        call(dataCollection_.get(),
             &edapb::DataCollectionManager::Stub::GetParameterValues,
             request,
             &response,
             "GetParameterValues");

        ToolSnapshot snapshot;
        snapshot.feed = Feed::Eda;
        snapshot.toolTimeMs = toMilliseconds(response.time());
        std::map<std::string, ChamberSnapshot> chambers;
        for (const auto& entry : response.values()) {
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
            } else if (parameterName == "GasOn") {
                chamberSnapshot.gasOn = entry.value().flag();
            }
        }
        for (auto& entry : chambers) {
            snapshot.chambers.push_back(std::move(entry.second));
        }
        deliver(std::move(snapshot));
        status(FeedStatus::Up);
    }

    void handle(const edapb::ConsumerMessage& message)
    {
        switch (message.body_case()) {
            case edapb::ConsumerMessage::kPing:
                return;
            case edapb::ConsumerMessage::kPerformanceWarning:
                logger_.warning("PerformanceWarning: {}", message.performance_warning().reason());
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
        // Nothing is acknowledged, so a gap is the only sign of lost reports.
        if (lastSequenceNumber_ && newData.seq() != *lastSequenceNumber_ + 1) {
            logger_.warning("seq gap: expected {}, got {} -> resync", *lastSequenceNumber_ + 1, newData.seq());
            resyncNeeded_ = true;
        }
        lastSequenceNumber_ = newData.seq();

        for (const auto& eventReport : newData.event_reports()) {
            onEventReport(eventReport, toMilliseconds(newData.report_time()), newData.seq());
        }
    }

    // The three sources differ in their tables and their event types, so each one has its own handler.
    void onEventReport(const edapb::EventReport& report, std::int64_t timeMs, std::uint64_t sequenceNumber)
    {
        if (report.source() == JobSource) {
            onJobReport(report, timeMs, sequenceNumber);
        } else if (report.source() == ToolSource) {
            onIdleHintReport(report, timeMs, sequenceNumber);
        } else {
            onChamberReport(report, timeMs, sequenceNumber);
        }
    }

    void warnUnexpected(const edapb::EventReport& report)
    {
        logger_.warning("unexpected report {}/{}", report.source(), report.event());
    }

    template<class Event>
    static void stamp(Event& event, std::int64_t timeMs, std::uint64_t sequenceNumber)
    {
        event.toolTimeMs = timeMs;
        event.feed = Feed::Eda;
        event.seq = sequenceNumber;
    }

    void onIdleHintReport(const edapb::EventReport& report, std::int64_t timeMs, std::uint64_t sequenceNumber)
    {
        const auto* spec = findSpec(ToolEvents, report);
        if (!spec) {
            warnUnexpected(report);
            return;
        }
        auto values = valuesOf(spec->parameters, report);
        ToolEvent event;
        event.kind = spec->kind;
        event.expectedIdleMs = std::llround(values["ExpectedIdleTimeS"].real() * 1000.0);
        stamp(event, timeMs, sequenceNumber);
        deliver(std::move(event));
    }

    void onJobReport(const edapb::EventReport& report, std::int64_t timeMs, std::uint64_t sequenceNumber)
    {
        const auto* spec = findSpec(JobEvents, report);
        if (!spec) {
            warnUnexpected(report);
            return;
        }
        auto values = valuesOf(spec->parameters, report);
        ToolEvent event;
        event.kind = spec->kind;
        event.jobId = values["JobId"].text();
        event.seqRecipe = values["SeqRecipe"].text();
        event.waferCount = static_cast<std::uint32_t>(values["WaferCount"].uint());
        stamp(event, timeMs, sequenceNumber);
        deliver(std::move(event));
    }

    void onChamberReport(const edapb::EventReport& report, std::int64_t timeMs, std::uint64_t sequenceNumber)
    {
        const auto* spec = findSpec(ChamberEvents, report);
        if (!spec) {
            warnUnexpected(report);
            return;
        }
        auto values = valuesOf(spec->parameters, report);
        ChamberEvent event;
        event.chamber = report.source().substr(report.source().rfind('/') + 1);
        event.kind = spec->kind;
        event.jobId = values["JobId"].text();
        event.recipeId = values["RecipeId"].text();
        event.waferId = values["WaferId"].text();
        event.moduleState = values["EptState"].text();
        event.reason = values.count("FailReason") ? values["FailReason"].text() : values["BlockedReason"].text();
        stamp(event, timeMs, sequenceNumber);
        deliver(std::move(event));
    }

    config::EdaSettings settings_;
    asio::any_io_executor ioExecutor_;
    ToolFeedListener& listener_;
    logging::Logger logger_;

    std::shared_ptr<grpc::Channel> channel_;
    std::unique_ptr<edapb::SessionManager::Stub> sessionManager_;
    std::unique_ptr<edapb::DataCollectionManager::Stub> dataCollection_;
    std::unique_ptr<edapb::DcpConsumer::Stub> dcpConsumer_;

    std::string sessionId_;
    std::optional<std::uint64_t> lastSequenceNumber_;
    bool resyncNeeded_ = false;

    // `stop()` cancels the context from another thread, hence the mutex.
    std::mutex streamMutex_;
    std::unique_ptr<grpc::ClientContext> streamContext_;
    std::thread readerThread_;
    std::shared_ptr<MessageQueue> reportQueue_;

    std::mutex wakeMutex_;
    std::condition_variable wakeCondition_;
    bool stopping_ = false;

    std::thread edaClientThread_;
};

EdaClient::EdaClient(config::EdaSettings settings,
                     asio::any_io_executor ioExecutor,
                     ToolFeedListener& listener,
                     logging::Logger logger)
    : impl_(std::make_unique<Impl>(std::move(settings), std::move(ioExecutor), listener, std::move(logger)))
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

}  // namespace coupler::tool
