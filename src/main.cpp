// Coupler entry point.
//
// Stage "observe": attaches to both simulators and only reads. The abatement unit is polled over
// Modbus TCP; the tool is observed through its EDA feed. All logic runs on one io_context thread
// (architecture §7); the EDA feed has its own thread and posts into the loop. The control stage
// is wired in here later.

#include <asio.hpp>
#include <cstdlib>
#include <memory>
#include <string>

#include "abatement_poller.h"
#include "eda_client.h"
#include "loader.h"
#include "logging/backend.h"
#include "logging/logger.h"
#include "tool_feed.h"

namespace {

logging::Level
toLevel(config::LogLevel level)
{
    switch (level) {
        case config::LogLevel::Error:
            return logging::Level::Error;
        case config::LogLevel::Warning:
            return logging::Level::Warning;
        case config::LogLevel::Info:
            return logging::Level::Info;
        case config::LogLevel::Debug:
            return logging::Level::Debug;
    }
    return logging::Level::Info;
}

/// Placeholder consumer of the tool feed: writes what it receives to the log (the observe stage).
/// The state store and the recorder replace it later.
class ToolEventLogger final : public ToolFeedListener
{
public:
    explicit ToolEventLogger(logging::Logger log)
        : log_(std::move(log))
    {}

    void onToolEvent(const ToolEvent& event) override { log_.info("{}", describe(event)); }
    void onChamberEvent(const ChamberEvent& event) override { log_.info("{}", describe(event)); }
    void onSnapshot(const ToolSnapshot& snapshot) override { log_.info("{}", describe(snapshot)); }
    void onStatus(Feed feed, FeedStatus status, const std::string& detail) override
    {
        const auto level = status == FeedStatus::Down ? logging::Level::Warning : logging::Level::Info;
        log_.log(level, "[{}] feed {}{}{}", name(feed), name(status), detail.empty() ? "" : ": ", detail);
    }

private:
    logging::Logger log_;
};

}  // namespace

int
main(int argc, char** argv)
{
    if (argc > 2 || (argc == 2 && argv[1][0] == '-')) {
        fmt::print(stderr, "usage: {} [config.yaml]   (default: config/coupler.yaml)\n", argv[0]);
        return 2;
    }
    // gRPC reads these once, when its first object is created, so they must be set before anything
    // else runs. Our own log carries the feed's state; gRPC's internal lines are noise at this level.
    // overwrite = 0: a value set in the environment (for debugging) wins.
    ::setenv("GRPC_VERBOSITY", "ERROR", 0);

    const std::string configPath = argc == 2 ? argv[1] : "config/coupler.yaml";
    auto loaded = config::loadCouplerSettings(configPath);
    if (!loaded.settings) {
        fmt::print(stderr, "{}: invalid configuration:\n", configPath);
        for (const auto& error : loaded.errors) {
            fmt::print(stderr, "  {}\n", error);
        }
        return 2;
    }
    const config::CouplerSettings& settings = *loaded.settings;

    std::unique_ptr<logging::Backend> backend;
    if (settings.log.file.empty()) {
        backend = std::make_unique<logging::ConsoleBackend>();
    } else {
        backend = std::make_unique<logging::FileBackend>(settings.log.file);
    }
    logging::LogService logService(std::move(backend), logging::Component::Coupler, toLevel(settings.log.level));
    logging::Logger log(logService, "main");
    log.info("configuration: {}", configPath);

    asio::io_context io;
    asio::signal_set signals(io, SIGINT, SIGTERM);
    signals.async_wait([&](const asio::error_code&, int signal) {
        log.info("signal {} received, shutting down", signal);
        io.stop();
    });

    // The listener and the feed are declared after the io_context, so they are destroyed before it:
    // the feed's thread is joined while the loop still exists.
    ToolEventLogger toolEvents{logging::Logger(logService, "tool")};
    std::unique_ptr<EdaClient> eda;
    if (settings.eda) {
        log.info("EDA feed: {}", settings.eda->target);
        eda = std::make_unique<EdaClient>(
            *settings.eda, io.get_executor(), toolEvents, logging::Logger(logService, "eda"));
        eda->start();
    }

    std::unique_ptr<abatement::Poller> poller;
    if (settings.abatement) {
        log.info("abatement unit: Modbus {}:{} unit {}, poll {} ms",
                 settings.abatement->host,
                 settings.abatement->port,
                 static_cast<int>(settings.abatement->unit),
                 settings.abatement->pollPeriod.count());
        poller = std::make_unique<abatement::Poller>(
            io.get_executor(), *settings.abatement, logging::Logger(logService, "poller"));
        asio::co_spawn(io, poller->run(), [&](std::exception_ptr error) {
            if (error) {
                try {
                    std::rethrow_exception(error);
                } catch (const std::exception& e) {
                    log.error("poller stopped: {}", e.what());
                }
                io.stop();
            }
        });
    }

    io.run();
    if (eda) {
        eda->stop();  // joins the feed's threads
    }
    io.restart();
    io.poll();  // let events that were already posted reach the listener before it goes away
    log.info("coupler stopped");
    return 0;
}
